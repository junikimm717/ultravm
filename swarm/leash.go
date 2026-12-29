// SPDX-License-Identifier: GPL-2.0-only
// A second process that ends a worker which should have ended its jobs, but does not do it, such as
// because it hangs. Its VMs end with it.

package main

import (
	"encoding/binary"
	"errors"
	"os"
	"os/exec"
	"strconv"
	"syscall"
	"time"
)

const (
	// How long after the end of the lease. Less than cluster.reserve().
	leashLength   = 500 * time.Millisecond
	leashInterval = 50 * time.Millisecond
)

// leash is a file with the time by which no job may be running any more, or 0 if there is none.
type leash struct{ file *os.File }

func (l leash) set(end time.Duration) error {
	_, err := l.file.WriteAt(binary.LittleEndian.AppendUint64(nil, uint64(end)), 0)
	return err
}

func (l leash) get() (time.Duration, error) {
	data := make([]byte, 8)
	_, err := l.file.ReadAt(data, 0)
	return time.Duration(binary.LittleEndian.Uint64(data)), err
}

// startLeash calls ended if the second process does, because the worker must not go on without it.
func startLeash(path string, ended func()) (leash, error) {
	file, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return leash{}, err
	}
	l := leash{file}
	if err := l.set(0); err != nil {
		return l, err
	}
	program, err := os.Executable()
	if err != nil {
		return l, err
	}
	command := exec.Command(program, "leash", path, strconv.Itoa(os.Getpid()))
	command.Stderr = os.Stderr
	if err := startBound(command); err != nil {
		return l, err
	}
	go func() {
		command.Wait()
		ended()
	}()
	return l, nil
}

// leashCommand is the second process. It ends with the worker.
func leashCommand(arguments []string) (int, error) {
	if len(arguments) != 2 {
		return ultravmFailed, errors.New("this command is only for ultravm itself")
	}
	worker, err := strconv.Atoi(arguments[1])
	if err != nil || worker != os.Getppid() {
		return ultravmFailed, errors.New("leash can only be used by its worker")
	}
	file, err := os.Open(arguments[0])
	if err != nil {
		return ultravmFailed, err
	}
	for ; ; time.Sleep(leashInterval) {
		end, err := leash{file}.get()
		if err != nil {
			return ultravmFailed, err
		}
		if end != 0 && timeSinceBoot() > end+leashLength {
			// Our parent, so nobody else can have this number
			syscall.Kill(worker, syscall.SIGKILL)
			return ultravmFailed, errors.New("the worker did not end its jobs in time")
		}
	}
}
