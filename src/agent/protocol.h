// SPDX-License-Identifier: GPL-2.0-only
// The messages between fvm on the host and fvm-agent in the VM. Both sides include this file.
//
// Everything is sent as frames: the type (1 byte), the length of the payload (4 bytes, little
// endian), and the payload.
//
// To run a command, the host sends its arguments, environment and directory one frame each, then
// FRAME_START. The agent answers with FRAME_STARTED. While the command runs, the host sends input
// and the agent sends output. The agent ends with FRAME_EXIT, after which the host may start
// another command. Only one runs at a time. If the host disconnects, the agent kills the command.
//
// The agent is built without a C library, so this file must not include anything.
#pragma once

// From the host.
#define FRAME_ARGUMENT 'A'
#define FRAME_VARIABLE 'V' // of the environment: NAME=VALUE
#define FRAME_DIRECTORY 'D'
// Before FRAME_START: give the command a terminal of this size, instead of pipes. Later: the size
// has changed. The payload is the number of rows and that of columns, 2 bytes each, little endian.
#define FRAME_TERMINAL 'T'
#define TERMINAL_SIZE_BYTES 4
#define FRAME_START 'X'
// The next one may only be sent after FRAME_TAKEN. So the agent never has to stop listening, and
// notices at once when the host disconnects or wants the command killed.
#define FRAME_STDIN 'I'
#define FRAME_STDIN_END 'i'
#define FRAME_KILL 'K' // kill the command, but still report how it ended

// From the agent.
#define FRAME_STARTED 'S' // without payload
#define FRAME_TAKEN 't'   // without payload: the command has taken the input, or does not want it
#define FRAME_STDOUT 'O'
#define FRAME_STDERR 'E'
#define FRAME_EXIT 'Q' // the exit status in 4 bytes, little endian; 128 + N after signal N

#define FRAME_HEADER_SIZE 5
#define FRAME_MAX_PAYLOAD 65536
#define FRAME_MAX_SIZE (FRAME_HEADER_SIZE + FRAME_MAX_PAYLOAD)

// Direct connections (fastvm -V) work besides all this, as many as needed at the same time. The
// host starts with what it wants, in one byte.
#define DIRECT_PORT 1024 // of the VM's vsock, on which the agent listens. fastvm knows it as well
// Followed by a port, 2 bytes, little endian. The agent connects to it inside the VM, and answers
// with 0, or else an error number in one byte. After the 0, the connection is that to the port.
#define DIRECT_FORWARD 'F'
// The agent answers with all ports that somebody listens on, 2 bytes each, little endian, and 0 at
// the end. The connection then stays, so that the host notices when the VM is gone.
#define DIRECT_LIST 'L'
// From here on, the connection works as described above. So several commands can run at once.
#define DIRECT_COMMANDS 'C'
// The next two let programs in the VM reach servers outside, as far as the host allows it. The VM
// has no network for that, and still opens no connections: it uses those that the host has opened.
//
// Followed by the number of ports (1 byte), and the ports, 2 bytes each, little endian. From then
// on the agent accepts connections of programs to any address, on these ports. It answers with 0,
// or else an error number in one byte. After that it asks for every name that a program looks up:
// its length (1 byte), and the name. The host answers with 1 if the VM may use it, or else 0.
#define DIRECT_NAMES 'N'
// Waits until a program wants to connect. Then the agent sends the port (2 bytes, little endian),
// the length of the name (1 byte), and the name, or an address if the program has not looked up
// any. The host answers with 0, or else an error number in one byte. After the 0, the connection is
// that to the server.
#define DIRECT_OUTSIDE 'O'
#define OUTSIDE_MAX_PORTS 16
#define NAME_MAX_BYTES 253

// Limits for one command. The host checks them, because the agent ignores what goes beyond.
#define COMMAND_MAX_ARGUMENTS 4096
#define COMMAND_MAX_VARIABLES 256
#define COMMAND_MAX_SIZE (8 * FRAME_MAX_SIZE) // all frames up to and including FRAME_START
