// SPDX-License-Identifier: GPL-2.0-only
// The user's terminal, while a command in a VM has it (-T).
#define _GNU_SOURCE
#include "terminal.h"

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <termios.h>
#include <unistd.h>

#include "fvm.h"

static struct termios original_settings;

static void restore_terminal(void)
{
	tcsetattr(STDIN_FILENO, TCSANOW, &original_settings);
}

int take_over_terminal(void)
{
	if (tcgetattr(STDIN_FILENO, &original_settings))
		die("-T needs a terminal, but the standard input is something else");
	struct termios settings = original_settings;
	cfmakeraw(&settings);
	atexit(restore_terminal);
	tcsetattr(STDIN_FILENO, TCSANOW, &settings);

	sigset_t signals;
	sigemptyset(&signals);
	sigaddset(&signals, SIGWINCH);
	sigprocmask(SIG_BLOCK, &signals, NULL);
	int size_changes = signalfd(-1, &signals, SFD_CLOEXEC);
	if (size_changes < 0)
		die("cannot watch the size of the terminal: %s", strerror(errno));
	return size_changes;
}

struct terminal_size terminal_size(void)
{
	struct winsize size = {0};
	ioctl(STDIN_FILENO, TIOCGWINSZ, &size);
	return (struct terminal_size){.rows = size.ws_row, .columns = size.ws_col};
}

void acknowledge_size_change(int size_changes)
{
	struct signalfd_siginfo information;
	if (read(size_changes, &information, sizeof(information)) < 0)
		die("cannot watch the size of the terminal: %s", strerror(errno));
}
