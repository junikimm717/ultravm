// SPDX-License-Identifier: GPL-2.0-only
// A session is one visitor's VM with its terminal. It is independent of the connection to the
// browser, which can break at any time: connection.go attaches a new one, and it continues exactly
// where the last one stopped. For that, output is kept until the browser says it has shown it.

package main

import (
	"context"
	"crypto/rand"
	"errors"
	"log"
	"os"
	"os/exec"
	"strconv"
	"sync"
	"sync/atomic"
	"time"
)

const (
	// Output that the browser has not shown yet. More is only read once it has caught up. Otherwise
	// a program that never stops printing fills up its memory, and Ctrl-C seems to do nothing.
	maxUnshown = 256 << 10
	// Input that the program has not taken yet. The page stops at half of this.
	maxUntaken = 512 << 10
	// After a quick start, the browser has to connect within this time
	firstConnectionLimit = 15 * time.Second
	checkInterval        = 250 * time.Millisecond // of the limits below
)

// An ending says why a session is over: in a word for the telemetry, and to the visitor.
type ending struct {
	reason, message string
}

func (e ending) Error() string { return e.reason }

var (
	endedByVisitor = ending{"left", "You have closed this computer."}
	endedByLoss    = ending{"lost", "The connection was gone for too long, so this computer was " +
		"switched off."}
	endedByTime   = ending{"time", "The time for this computer is up."}
	endedByCrash  = ending{"crash", "This computer has crashed or was switched off."}
	endedByAbuse  = ending{"abuse", "The page sent something unexpected."}
	endedByIdling = ending{"idle",
		"Nobody typed anything for a while, so this computer was switched off."}
	endedByRestart = ending{"restart",
		"This service is restarting. Please try again in a minute."}
	endedByFailure = ending{"failure",
		"This computer could not be started. Please try again later."}
	endedByLoggingOut = ending{"logout",
		"You have logged out, and this computer was thrown away."}
	// Not of a session, but the answer to somebody who wants to continue one that we do not know
	unknownSession = ending{"unknown",
		"This computer is gone: the connection was lost for too long, or the service restarted."}
)

type session struct {
	token    string // whoever knows it can continue the session
	number   int64
	limits   limits
	begin    time.Time
	terminal *os.File
	metrics  *vmMetrics
	unshown  atomic.Int64 // like len(output), for the telemetry
	stop     context.CancelCauseFunc

	mutex        sync.Mutex
	changed      chan struct{} // closed and replaced whenever something below changes
	output       []byte        // what the browser has not shown yet
	shown        int64         // how much output came before that
	input        [][]byte      // what the program has not taken yet
	untaken      int           // the length of all of that
	taken        int64         // how much input came before that
	lastInput    time.Time
	connection   *connection // nil while there is none
	lostAt       time.Time   // since when
	wasConnected bool
	ended        *ending
}

func (i installation) shellCommand(ctx context.Context, o options) *exec.Cmd {
	arguments := []string{
		// Visitors must not slow down the server
		"-n", "10", i.fvm(), "run", "-T",
		"-t", strconv.Itoa(int(o.limits.duration.Seconds())),
		"-q", strconv.Itoa(o.diskMiB),
		"-n", o.network,
		"-w", "/root", o.image, "--", "bash", "-l",
	}
	command := exec.CommandContext(ctx, "nice", arguments...)
	command.Env = append(os.Environ(), "TERM=xterm-256color")
	return command
}

// startSession starts a VM. The function is called as soon as that has ended.
func (h *handler) startSession(size terminalSize, whenEnded func()) (*session, error) {
	ctx, stop := context.WithCancelCause(h.ctx)
	command := h.installation.shellCommand(ctx, h.options)
	now := time.Now()
	terminal, err := startInTerminal(command, size)
	if err != nil {
		stop(nil)
		return nil, err
	}
	s := &session{
		token: rand.Text(), number: h.sessionCount.Add(1), limits: h.options.limits, begin: now,
		terminal: terminal, stop: stop, changed: make(chan struct{}), lastInput: now, lostAt: now,
	}
	s.metrics = &vmMetrics{
		number: s.number, pid: command.Process.Pid, started: now, unshown: &s.unshown,
		forVisitor: make(chan event, 1), measure: make(chan struct{}, 1),
	}
	h.telemetry.add(s.metrics)
	h.sessions.Store(s.token, s)
	go s.passOnInput(ctx)
	go s.watchLimits(ctx)
	go func() {
		s.readOutput(ctx, h.telemetry)
		reason := explainEnd(ctx, command.Wait())
		stop(nil)
		terminal.Close()
		whenEnded()
		h.telemetry.remove(s.metrics, reason.reason)
		log.Printf("#%d: ended after %s: %s", s.number,
			time.Since(now).Round(time.Second), reason.reason)
		s.update(func() { s.ended = &reason })
		// Somebody who reconnects later can still learn why
		time.AfterFunc(s.limits.grace, func() { h.sessions.Delete(s.token) })
	}()
	return s, nil
}

func explainEnd(ctx context.Context, err error) ending {
	if cause := context.Cause(ctx); cause != nil {
		var reason ending
		if errors.As(cause, &reason) {
			return reason
		}
		return endedByRestart // the server's own context has ended
	}
	// The exit statuses are those of fvm. A visitor can also type "exit 124", which is harmless.
	var exit *exec.ExitError
	if errors.As(err, &exit) {
		switch exit.ExitCode() {
		case 124:
			return endedByTime
		case 125:
			return endedByCrash
		}
	}
	return endedByLoggingOut
}

// update changes the session, and wakes up everybody who waits for a change.
func (s *session) update(change func()) {
	s.mutex.Lock()
	defer s.mutex.Unlock()
	change()
	s.unshown.Store(int64(len(s.output)))
	close(s.changed)
	s.changed = make(chan struct{})
}

func (s *session) readOutput(ctx context.Context, t *telemetry) {
	buffer := make([]byte, 32<<10)
	for {
		s.mutex.Lock()
		isFull, changed := len(s.output) >= maxUnshown, s.changed
		s.mutex.Unlock()
		if isFull {
			select {
			case <-changed:
				continue
			case <-ctx.Done():
				return
			}
		}
		count, err := s.terminal.Read(buffer)
		if count > 0 {
			t.countOutput(s.metrics, count)
			s.update(func() { s.output = append(s.output, buffer[:count]...) })
		}
		if err != nil {
			return // the program has ended
		}
	}
}

func (s *session) passOnInput(ctx context.Context) {
	for {
		s.mutex.Lock()
		var next []byte
		if len(s.input) > 0 {
			next = s.input[0]
		}
		changed := s.changed
		s.mutex.Unlock()
		if next == nil {
			select {
			case <-changed:
				continue
			case <-ctx.Done():
				return
			}
		}
		// Blocks while the program does not read. Nothing else has to wait for that.
		if _, err := s.terminal.Write(next); err != nil {
			return // the program has ended
		}
		s.update(func() {
			s.input = s.input[1:]
			s.untaken -= len(next)
			s.taken += int64(len(next))
		})
	}
}

func (s *session) watchLimits(ctx context.Context) {
	ticker := time.NewTicker(checkInterval)
	defer ticker.Stop()
	for {
		select {
		case <-ticker.C:
		case <-ctx.Done():
			return
		}
		s.mutex.Lock()
		isIdle := time.Since(s.lastInput) > s.limits.idle
		grace := s.limits.grace
		if !s.wasConnected {
			grace = min(grace, firstConnectionLimit) // nobody may have got our answer
		}
		isLost := s.connection == nil && time.Since(s.lostAt) > grace
		s.mutex.Unlock()
		if isIdle {
			s.stop(endedByIdling)
		} else if isLost {
			s.stop(endedByLoss)
		}
	}
}
