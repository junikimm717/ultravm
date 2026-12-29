// SPDX-License-Identifier: GPL-2.0-only
// Starts fvm in a way that it ends with us, however we end.

package main

import (
	"context"
	"io"
	"os"
	"os/exec"
	"runtime"
	"strconv"
	"syscall"
	"time"
)

type terminalSize struct {
	Rows, Columns uint16
}

// launch carries functions to a thread that exists as long as this program. Linux kills a process
// with Pdeathsig when the thread that started it ends, and Go ends other threads now and then.
var launch = func() chan func() {
	functions := make(chan func())
	go func() {
		runtime.LockOSThread()
		for function := range functions {
			function()
		}
	}()
	return functions
}()

func start(command *exec.Cmd) error {
	result := make(chan error)
	launch <- func() { result <- command.Start() }
	return <-result
}

// logTail keeps the end of what a program writes to stderr, for our log.
type logTail struct {
	text []byte
}

func (l *logTail) Write(data []byte) (int, error) {
	l.text = append(l.text, data...)
	l.text = l.text[max(0, len(l.text)-500):]
	return len(data), nil
}

func (i installation) shellCommand(ctx context.Context, o options) *exec.Cmd {
	arguments := []string{
		// Visitors must not slow down the server
		"-n", "10", i.fvm(), "run",
		"-t", strconv.Itoa(int(o.limits.duration.Seconds())),
		"-q", strconv.Itoa(o.diskMiB),
		"-W", "1", // for a place, if "fvm limits" are set: visitors do not want to wait
		"-n", o.network,
		"-e", "TERM=xterm-256color",
		"-w", "/root", o.image, "--", agentInVM, "multiplex", "bash", "-l",
	}
	command := exec.CommandContext(ctx, "nice", arguments...)
	command.SysProcAttr = &syscall.SysProcAttr{Setsid: true, Pdeathsig: syscall.SIGKILL}
	command.WaitDelay = time.Second
	return command
}

// Every image has this. It is the one that belongs to the fvm which runs the VM.
const agentInVM = "/fastvm/agent"

// startGuest starts a VM with a shell in a terminal.
func startGuest(command *exec.Cmd, size terminalSize) (*guest, *guestCommand, error) {
	in, err := command.StdinPipe()
	if err != nil {
		return nil, nil, err
	}
	// Not StdoutPipe(), because Wait() closes that before everything has been read
	out, theirs, err := os.Pipe()
	if err != nil {
		return nil, nil, err
	}
	command.Stdout = theirs
	err = start(command)
	theirs.Close()
	if err != nil {
		out.Close()
		return nil, nil, err
	}
	g, terminal := newGuest(in, size)
	go func() {
		defer out.Close()
		g.receive(io.Reader(out))
	}()
	return g, terminal, nil
}
