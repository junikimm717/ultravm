// SPDX-License-Identifier: GPL-2.0-only
// The terminal that fastvm was started from: keyboard input for the guest's serial port.
#define _GNU_SOURCE
#include "terminal.h"
#include "sandbox_test.h"
#include "uart.h"
#include "vm.h"

#include <unistd.h>

#define CTRL_A 1

struct terminal terminal;

void terminal_make_raw(void)
{
	if (!isatty(STDIN_FILENO))
		return;
	tcgetattr(STDIN_FILENO, &terminal.saved);
	terminal.is_raw = true;
	struct termios raw = terminal.saved;
	cfmakeraw(&raw);
	raw.c_oflag |= OPOST;
	tcsetattr(STDIN_FILENO, TCSANOW, &raw);
}

void terminal_restore(void)
{
	if (terminal.is_raw)
		tcsetattr(STDIN_FILENO, TCSANOW, &terminal.saved);
}

// Ctrl-A x ends the VM. Ctrl-A followed by anything else sends that to the guest.
static void handle_key(uint8_t key)
{
	static bool after_ctrl_a;
	if (after_ctrl_a) {
		after_ctrl_a = false;
		if (key == 'x')
			vm_exit(0);
	} else if (key == CTRL_A && terminal.is_raw) {
		after_ctrl_a = true;
		return;
	}
	while (!uart_receive(key))
		usleep(1000);
}

void *terminal_input_thread(void *unused)
{
	(void)unused;
	sandbox_test_in_helper_thread();
	uint8_t input[256];
	ssize_t length;
	while ((length = read(STDIN_FILENO, input, sizeof(input))) > 0)
		for (ssize_t i = 0; i < length; i++)
			handle_key(input[i]);
	for (;;) // ending a thread needs system calls that the sandbox denies
		pause();
	return NULL;
}
