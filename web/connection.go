// SPDX-License-Identifier: GPL-2.0-only
// A connection is a WebSocket between a browser and a session.
//
// The browser begins with "hello". Then binary messages are output and key presses, and text
// messages are JSON. Both sides count the bytes of each direction since the start of the session.
// So after a reconnection, both know what got lost and send it again.
//
// A network can also fail silently. So we ping the browser, and it expects to hear from us
// regularly. Whoever hears nothing for too long gives up on the connection.

package main

import (
	"context"
	"encoding/json"
	"errors"
	"log"
	"sync/atomic"
	"time"

	"github.com/coder/websocket"
)

const (
	maxMessage   = 64 << 10
	helloTimeout = 10 * time.Second
	// The browser keeps its input until we tell it that the program has taken it
	reportTakenEvery = 16 << 10
)

type fromBrowser struct {
	Type string // "hello", "resize", "shown", "performance", "timing" or "leave"

	Session       string // hello: the token of the session to continue, or empty for a new one
	Bytes         int64  // hello: all output that arrived. shown: all output that was shown
	Rows, Columns uint16 // hello, resize
	Wanted        bool   // performance: whether to send how the VM performs

	browserTiming // timing: the answer to "measure"
}

type toBrowser struct {
	Type string `json:"type"` // "started", "alive", "measure", "performance" or "ended"

	Session    string  `json:"session,omitempty"`     // started
	Seconds    float64 `json:"seconds,omitempty"`     // started: how long the VM may still run
	HeartbeatS float64 `json:"heartbeat_s,omitempty"` // started: time between two "alive"
	GraceS     float64 `json:"grace_s,omitempty"`     // started: for how long one can reconnect
	Arrived    int64   `json:"arrived"`               // started: input that we have
	Taken      int64   `json:"taken"`                 // started, alive: input the program has taken
	Output     []byte  `json:"output,omitempty"`      // started, by quickstart.go: the first screen
	Sample     *event  `json:"sample,omitempty"`      // performance
	Message    string  `json:"message,omitempty"`     // ended: why
}

func (m fromBrowser) size() terminalSize {
	if m.Rows == 0 || m.Columns == 0 {
		return terminalSize{24, 80} // what programs expect if they do not know
	}
	return terminalSize{m.Rows, m.Columns}
}

type connection struct {
	socket    *websocket.Conn
	session   *session
	heartbeat time.Duration
	sent      atomic.Int64  // all output that was sent, in this connection or before
	gone      chan struct{} // closed when it is over
}

// write has its own time limit. If it, or a read, ended with the session, that would cut the
// connection, and the visitor would not learn why the session has ended.
func write(socket *websocket.Conn, kind websocket.MessageType, data []byte) error {
	ctx, cancel := context.WithTimeout(context.Background(), sendTimeout)
	defer cancel()
	return socket.Write(ctx, kind, data)
}

func send(socket *websocket.Conn, message toBrowser) error {
	text, err := json.Marshal(message)
	if err != nil {
		return err
	}
	return write(socket, websocket.MessageText, text)
}

func sayGoodbye(socket *websocket.Conn, message string) {
	if send(socket, toBrowser{Type: "ended", Message: message}) == nil {
		socket.Close(websocket.StatusNormalClosure, "")
	}
}

func readHello(socket *websocket.Conn) (fromBrowser, error) {
	var hello fromBrowser
	ctx, cancel := context.WithTimeout(context.Background(), helloTimeout)
	defer cancel()
	kind, data, err := socket.Read(ctx)
	if err != nil {
		return hello, err
	}
	isJSON := kind == websocket.MessageText && json.Unmarshal(data, &hello) == nil
	if !isJSON || hello.Type != "hello" {
		return hello, endedByAbuse
	}
	return hello, nil
}

// serveConnection returns when the connection is over.
func (h *handler) serveConnection(socket *websocket.Conn, client string) {
	socket.SetReadLimit(maxMessage)
	hello, err := readHello(socket)
	if err != nil {
		return
	}
	s, refusal := h.findOrStartSession(hello, client)
	if refusal != "" {
		sayGoodbye(socket, refusal)
		return
	}
	c := &connection{
		socket: socket, session: s, heartbeat: h.options.heartbeat, gone: make(chan struct{}),
	}
	if !s.attach(c, hello.Bytes) {
		sayGoodbye(socket, endedByAbuse.message)
		return
	}
	defer s.detach(c)
	if hello.Rows > 0 {
		resize(s.terminal, hello.size()) // fails if the VM has just ended, which does not matter
	}
	hasSaidAll := make(chan struct{})
	go func() { c.sendAll(); close(hasSaidAll) }()
	go c.pingBrowser()
	if err := c.receiveAll(h.telemetry); err != nil {
		s.stop(err)
		<-hasSaidAll // why the session has ended
	}
	close(c.gone)
}

func (h *handler) findOrStartSession(hello fromBrowser, client string) (*session, string) {
	if hello.Session != "" {
		if known, ok := h.sessions.Load(hello.Session); ok {
			return known.(*session), ""
		}
		return nil, unknownSession.message
	}
	leave, refusal := h.guests.admit(client)
	if refusal != "" {
		return nil, refusal
	}
	s, err := h.startSession(hello.size(), leave)
	if err != nil {
		leave()
		log.Printf("cannot start a VM: %v", err)
		return nil, endedByFailure.message
	}
	log.Printf("#%d: started for %s", s.number, client)
	return s, ""
}

// attach makes this the connection of the session. An older one may only seem to be alive, so it
// has to go. Returns false if the browser cannot have received that much output.
func (s *session) attach(c *connection, received int64) bool {
	var previous *connection
	fits := false
	s.update(func() {
		fits = received >= s.shown && received <= s.shown+int64(len(s.output))
		if !fits {
			return
		}
		c.sent.Store(received)
		previous, s.connection = s.connection, c
		s.wasConnected = true
		s.metrics.latency.connected()
	})
	if previous != nil {
		previous.socket.CloseNow()
	}
	return fits
}

func (s *session) detach(c *connection) {
	c.socket.CloseNow()
	s.update(func() {
		if s.connection == c {
			s.connection, s.lostAt = nil, time.Now()
			s.metrics.watched.Store(false)
			s.metrics.latency.disconnected()
		}
	})
}

// ---- to the browser

func (c *connection) sendAll() {
	defer c.socket.CloseNow()
	ticker := time.NewTicker(c.heartbeat)
	defer ticker.Stop()
	reported, err := c.sendStarted()
	for err == nil {
		output, taken, ended, changed := c.next()
		hasMore := len(output) > 0
		if !hasMore && ended != nil {
			sayGoodbye(c.socket, ended.message)
			return
		}
		if hasMore || taken-reported >= reportTakenEvery {
			changed = alreadyClosed // do not wait below, but let everything there have its turn
		}
		select {
		case <-ticker.C:
			reported, err = c.sendAlive()
			continue
		case sample := <-c.session.metrics.forVisitor:
			err = send(c.socket, toBrowser{Type: "performance", Sample: &sample})
			continue
		case <-c.session.metrics.measure:
			if c.session.metrics.latency.ask() {
				err = send(c.socket, toBrowser{Type: "measure"})
			}
			continue
		case <-c.gone:
			return
		case <-changed:
		}
		if hasMore {
			c.sent.Add(int64(len(output))) // before, because the answer can be fast
			err = write(c.socket, websocket.MessageBinary, output)
		} else if taken-reported >= reportTakenEvery {
			reported, err = c.sendAlive()
		}
	}
}

var alreadyClosed = func() chan struct{} {
	closed := make(chan struct{})
	close(closed)
	return closed
}()

// next returns what there is to send, and what to wait for if there is nothing.
func (c *connection) next() (output []byte, taken int64, ended *ending, changed chan struct{}) {
	s := c.session
	s.mutex.Lock()
	defer s.mutex.Unlock()
	rest := s.output[c.sent.Load()-s.shown:]
	output = append(output, rest[:min(len(rest), 32<<10)]...)
	return output, s.taken, s.ended, s.changed
}

func (s *session) inputTaken() int64 {
	s.mutex.Lock()
	defer s.mutex.Unlock()
	return s.taken
}

func (s *session) describeStart(heartbeat time.Duration) toBrowser {
	s.mutex.Lock()
	defer s.mutex.Unlock()
	return toBrowser{
		Type: "started", Session: s.token, Arrived: s.taken + int64(s.untaken), Taken: s.taken,
		Seconds:    max(time.Until(s.begin.Add(s.limits.duration)).Seconds(), 1),
		HeartbeatS: heartbeat.Seconds(), GraceS: s.limits.grace.Seconds(),
	}
}

func (c *connection) sendStarted() (taken int64, err error) {
	started := c.session.describeStart(c.heartbeat)
	return started.Taken, send(c.socket, started)
}

func (c *connection) sendAlive() (taken int64, err error) {
	taken = c.session.inputTaken()
	return taken, send(c.socket, toBrowser{Type: "alive", Taken: taken})
}

// pingBrowser cuts the connection if the browser does not answer.
func (c *connection) pingBrowser() {
	ticker := time.NewTicker(c.heartbeat)
	defer ticker.Stop()
	for {
		select {
		case <-ticker.C:
		case <-c.gone:
			return
		}
		ctx, cancel := context.WithTimeout(context.Background(), c.heartbeat)
		err := c.socket.Ping(ctx)
		cancel()
		if err != nil {
			c.socket.CloseNow()
			return
		}
	}
}

// ---- from the browser

// receiveAll returns nil if the connection broke, and otherwise why the session has to end.
func (c *connection) receiveAll(t *telemetry) error {
	for {
		kind, data, err := c.socket.Read(context.Background()) // see write()
		if errors.Is(err, websocket.ErrMessageTooBig) {
			return endedByAbuse
		}
		if err != nil || c.isReplaced() {
			return nil
		}
		if kind == websocket.MessageBinary {
			err = c.receiveInput(data)
		} else {
			err = c.receiveMessage(data, t)
		}
		if err != nil {
			return err
		}
	}
}

// isReplaced returns whether the browser has made a new connection. What still arrives through this
// one no longer counts, and the browser sends it again.
func (c *connection) isReplaced() bool {
	c.session.mutex.Lock()
	defer c.session.mutex.Unlock()
	return c.session.connection != c
}

func (c *connection) receiveInput(data []byte) (err error) {
	s := c.session
	s.metrics.inBytes.Add(int64(len(data)))
	s.update(func() {
		if s.connection != c || len(data) == 0 {
			return // see isReplaced()
		}
		if s.untaken+len(data) > maxUntaken {
			err = endedByAbuse
			return
		}
		s.lastInput = time.Now()
		s.metrics.latency.typed(data)
		s.input = append(s.input, data)
		s.untaken += len(data)
	})
	return err
}

func (c *connection) receiveMessage(text []byte, t *telemetry) (err error) {
	s := c.session
	var message fromBrowser
	if json.Unmarshal(text, &message) != nil {
		return endedByAbuse
	}
	switch message.Type {
	case "resize":
		resize(s.terminal, message.size()) // see serveConnection()
	case "performance":
		t.setWatched(s.metrics, message.Wanted)
	case "timing":
		s.metrics.latency.answered(message.browserTiming)
	case "leave":
		return endedByVisitor
	case "shown":
		s.update(func() {
			if s.connection != c {
				return // see isReplaced()
			}
			if message.Bytes > c.sent.Load() || message.Bytes < 0 {
				err = endedByAbuse
			} else if progress := message.Bytes - s.shown; progress > 0 {
				s.output = append([]byte(nil), s.output[progress:]...)
				s.shown = message.Bytes
			}
		})
	default:
		return endedByAbuse
	}
	return err
}
