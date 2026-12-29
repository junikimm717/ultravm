// SPDX-License-Identifier: GPL-2.0-only
// This file runs a program in a pseudo-terminal, which is what fvm -T expects.

package main

import (
	"fmt"
	"os"
	"os/exec"
	"syscall"
	"unsafe"
)

type terminalSize struct {
	Rows, Columns uint16
}

func control(file *os.File, request uintptr, argument unsafe.Pointer) error {
	connection, err := file.SyscallConn()
	if err != nil {
		return err
	}
	var result syscall.Errno
	err = connection.Control(func(fd uintptr) {
		_, _, result = syscall.Syscall(syscall.SYS_IOCTL, fd, request, uintptr(argument))
	})
	if err != nil {
		return err
	}
	if result != 0 {
		return result
	}
	return nil
}

func resize(terminal *os.File, size terminalSize) error {
	window := [4]uint16{size.Rows, size.Columns}
	return control(terminal, syscall.TIOCSWINSZ, unsafe.Pointer(&window))
}

// startInTerminal returns our side of the terminal. Closing it hangs up on the program.
func startInTerminal(command *exec.Cmd, size terminalSize) (*os.File, error) {
	ours, err := os.OpenFile("/dev/ptmx", os.O_RDWR|syscall.O_NOCTTY, 0)
	if err != nil {
		return nil, err
	}
	var number, locked uint32
	err = control(ours, syscall.TIOCGPTN, unsafe.Pointer(&number))
	if err == nil {
		err = control(ours, syscall.TIOCSPTLCK, unsafe.Pointer(&locked))
	}
	if err == nil {
		err = resize(ours, size)
	}
	if err != nil {
		ours.Close()
		return nil, err
	}
	theirs, err := os.OpenFile(fmt.Sprintf("/dev/pts/%d", number), os.O_RDWR|syscall.O_NOCTTY, 0)
	if err != nil {
		ours.Close()
		return nil, err
	}
	defer theirs.Close()
	command.Stdin, command.Stdout, command.Stderr = theirs, theirs, theirs
	command.SysProcAttr = &syscall.SysProcAttr{Setsid: true, Setctty: true}
	if err := command.Start(); err != nil {
		ours.Close()
		return nil, err
	}
	return ours, nil
}
