// SPDX-License-Identifier: GPL-2.0-only
// Checks that threads do nothing until they are released, which happens once the sandbox is
// complete. Otherwise the vCPUs of a clone would run guest code without the system call filter.
#include "snapshot.h"
#include "threads.h"

#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

#define THREADS 8
#define LONG_ENOUGH_US 50000

static atomic_int running;

static void *report_running(void *unused)
{
	(void)unused;
	running++;
	return NULL;
}

int main(void)
{
	snapshot_allocate_header(); // threads look there for memory to load, and find none
	for (int i = 0; i < THREADS; i++)
		threads_add(report_running, NULL, NULL);
	threads_start_all();
	threads_load_memory();
	usleep(LONG_ENOUGH_US);
	int too_early = running;
	threads_release();
	usleep(LONG_ENOUGH_US);

	printf("  %d of %d threads ran too early, %d after they were released\n", too_early,
	       THREADS, running);
	return too_early || running != THREADS;
}
