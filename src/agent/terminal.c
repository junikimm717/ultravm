// SPDX-License-Identifier: GPL-2.0-only
// Terminals for commands that a person uses, such as shells and editors.
#include "nolibc.h"

#include <linux/ioctl.h>

#include "protocol.h"
#include "terminal.h"

// From asm-generic/ioctls.h and termios.h, which cannot be included together with nolibc
#define SET_LOCK _IOW('T', 0x31, int)
#define OPEN_OTHER_SIDE _IO('T', 0x41)
#define SET_CONTROLLING_TERMINAL 0x540E
#define SET_WINDOW_SIZE 0x5414

struct window_size {
	unsigned short rows, columns, unused[2];
};

struct terminal open_terminal(void)
{
	struct terminal terminal = {-1, -1};
	int unlocked = 0;
	terminal.ours = open("/dev/ptmx", O_RDWR | O_NOCTTY, 0);
	if (terminal.ours < 0)
		return terminal;
	ioctl(terminal.ours, SET_LOCK, &unlocked);
	terminal.theirs = ioctl(terminal.ours, OPEN_OTHER_SIDE, O_RDWR | O_NOCTTY);
	return terminal;
}

void set_terminal_size(int terminal, const unsigned char *payload, unsigned int length)
{
	struct window_size size = {0};
	if (length != TERMINAL_SIZE_BYTES)
		return;
	memcpy(&size.rows, payload, 2);
	memcpy(&size.columns, payload + 2, 2);
	ioctl(terminal, SET_WINDOW_SIZE, &size);
}

void adopt_terminal(int terminal)
{
	ioctl(terminal, SET_CONTROLLING_TERMINAL, 0);
}
