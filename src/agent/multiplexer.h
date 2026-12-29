// SPDX-License-Identifier: GPL-2.0-only
// Several commands at the same time over one connection: "fvm-agent multiplex COMMAND...", run
// through fvm, starts the command in a terminal. Meanwhile, the other side can start more of them.
// web/guest.go is that other side.
//
// Both directions consist of frames: the type (1 byte), the number of the stream (1 byte), the
// length of the payload (4 bytes, little endian), and the payload. A stream is one command. Stream
// 0 is the terminal, and when that command ends, so does everything.
//
// No stream can hold up the others: for each one and in each direction, only MUX_WINDOW bytes may
// be under way. The receiver says when it has passed some on, and only then more may follow.
#pragma once

#define MUX_HEADER_SIZE 6
#define MUX_MAX_PAYLOAD 32768
#define MUX_STREAMS 8
#define MUX_WINDOW 65536

// To the VM
#define MUX_ARGUMENT 'A' // of the next command in this stream
#define MUX_START 'X'
#define MUX_INPUT 'I'
#define MUX_INPUT_END 'i'
#define MUX_SIZE 'T' // of the terminal: rows and columns, 2 bytes each, little endian
#define MUX_KILL 'K'

// From the VM
#define MUX_OUTPUT 'O'
#define MUX_ERRORS 'E'
#define MUX_EXIT 'Q' // the exit status, 4 bytes. After that, the stream is free again

// Both ways
#define MUX_PASSED_ON 'W' // this many bytes (4 bytes, little endian) may follow

// Other commands find the process number of the terminal's command in this variable.
#define MUX_TERMINAL_VARIABLE "FVM_TERMINAL_PID"

// Returns the exit status of the command, which it runs in a terminal.
int multiplex(char **arguments);
