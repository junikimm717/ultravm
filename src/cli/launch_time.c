// SPDX-License-Identifier: GPL-2.0-only
// Measuring and showing the time that a VM took to start.
#include "launch_time.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static struct timespec beginning;
static bool is_running;

static const struct {
	double below; // milliseconds
	const char *emoji;
} scale[] = {
    {15, "⚡"}, {30, "🚀"}, {100, "🐇"}, {500, "🚲"}, {2000, "🐢"},
};

static const char *emoji_for(double milliseconds)
{
	for (size_t i = 0; i < sizeof(scale) / sizeof(*scale); i++) {
		if (milliseconds < scale[i].below)
			return scale[i].emoji;
	}
	return "🐌";
}

void show_launch_time(const char *what, double milliseconds)
{
	if (!isatty(STDERR_FILENO))
		return;
	// The \r is for a terminal that the command in the VM has taken over
	fprintf(stderr, "%s %s ready in %.*f ms\r\n", emoji_for(milliseconds), what,
		milliseconds < 100, milliseconds);
}

void launch_begins(void)
{
	clock_gettime(CLOCK_MONOTONIC, &beginning);
	is_running = true;
}

void launch_is_done(void)
{
	if (!is_running)
		return;
	is_running = false;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	double milliseconds =
	    (now.tv_sec - beginning.tv_sec) * 1e3 + (now.tv_nsec - beginning.tv_nsec) / 1e6;
	show_launch_time("VM", milliseconds);
}
