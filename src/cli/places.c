// SPDX-License-Identifier: GPL-2.0-only
// Keeps count of the VMs that run, and makes others wait.
//
// There is no program that manages this, and nothing to clean up after a crash: the only record is
// which parts of an empty file are locked. A VM with 1024 MiB locks 1024 bytes of it, wherever
// nobody else does. Linux keeps the lock for as long as any process has the file open that it was
// made with, and that is the VM. (These are "open file description locks", see fcntl(2).)
//
// A second kind of lock on the same file, flock(), is the waiting line. Whoever has it is first in
// line, and the only one who may take a place. Linux hands it on in the order in which processes
// asked for it. So a big VM may hold up smaller ones, but does not wait forever.
#define _GNU_SOURCE
#include "places.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#include "fvm.h"
#include "home.h"
#include "limits.h"

#define CHECK_INTERVAL 5000 // microseconds; only the first in line checks
#define QUIET_WAIT 1.0      // seconds, after which we say that we are waiting

// Leaves the low numbers to those that the VM expects certain files at.
#define FIRST_PLACE_FD 10

struct usage {
	long vms, memory_mib;
	off_t end; // nothing is locked from here on
};

static int open_places(void)
{
	char path[PATH_MAX];
	settings_file(path, sizeof(path), "places");
	// Only for reading: the VM gets this, and must not be able to use it for anything
	int low = open(path, O_RDONLY | O_CREAT | O_CLOEXEC, 0600);
	int fd = low < 0 ? -1 : fcntl(low, F_DUPFD_CLOEXEC, FIRST_PLACE_FD);
	if (fd < 0)
		die("cannot open %s: %s", path, strerror(errno));
	close(low);
	return fd;
}

// Adds up the locks from `start` to `end`, where 0 stands for the end of the file. Linux tells us
// about any one of them, not about the first, so there may be more on both sides of it.
static void add_locks(int places, off_t start, off_t end, struct usage *usage)
{
	do {
		struct flock lock = {
		    .l_type = F_WRLCK, // that is: what would be in the way of this?
		    .l_whence = SEEK_SET,
		    .l_start = start,
		    .l_len = end ? end - start : 0,
		};
		if (fcntl(places, F_OFD_GETLK, &lock))
			die("cannot count the running VMs: %s", strerror(errno));
		if (lock.l_type == F_UNLCK)
			return;
		usage->vms++;
		usage->memory_mib += lock.l_len;
		if (lock.l_start > start)
			add_locks(places, start, lock.l_start, usage);
		start = lock.l_start + lock.l_len;
		if (start > usage->end)
			usage->end = start;
	} while (!end || start < end);
}

static struct usage count_places(int places)
{
	struct usage usage = {0};
	add_locks(places, 0, 0, &usage);
	return usage;
}

// Only for the first in line. Reads the limits every time, because they may change while we wait.
static bool try_to_take(int place, long memory_mib)
{
	struct limits limits;
	load_limits(&limits);
	struct usage usage = count_places(place);
	if (limits.vms && usage.vms >= limits.vms)
		return false;
	if (limits.memory_mib && usage.memory_mib + memory_mib > limits.memory_mib)
		return false;
	struct flock lock = {
	    .l_type = F_RDLCK,
	    .l_whence = SEEK_SET,
	    .l_start = usage.end,
	    .l_len = memory_mib,
	};
	if (fcntl(place, F_OFD_SETLK, &lock))
		die("cannot take a place for the VM: %s", strerror(errno));
	return true;
}

static void sleep_for(double seconds)
{
	struct timespec time = {.tv_sec = seconds};
	time.tv_nsec = (seconds - time.tv_sec) * 1e9;
	nanosleep(&time, NULL);
}

// Runs in a thread of its own. A signal could interrupt the waiting instead, but then we would lose
// our position in the line.
static void *watch_the_clock(void *argument)
{
	double patience = *(double *)argument;
	if (!patience || patience > QUIET_WAIT) {
		sleep_for(QUIET_WAIT);
		fprintf(stderr,
			"fvm: waiting for other VMs to end (to see the limits: fvm limits)\n");
		if (!patience)
			return NULL;
		patience -= QUIET_WAIT;
	}
	sleep_for(patience);
	fprintf(stderr, "fvm: no place for another VM became free in time\n");
	_exit(EXIT_NO_PLACE);
}

// Only for the first in line. Returns how many of the places it could take.
static int take_free_places(const int *places, int count, long memory_mib)
{
	struct limits limits;
	load_limits(&limits);
	if (limits.memory_mib && count * memory_mib > limits.memory_mib)
		die("%d VM(s) may use up to %ld MiB (memory and disk writes), but the limit for "
		    "all VMs is %ld (to change it: fvm limits memory=MIB; to need less: -q)",
		    count, count * memory_mib, limits.memory_mib);
	if (limits.vms && count > limits.vms)
		die("these are %d VMs, but the limit is %ld (to change it: fvm limits vms=N)",
		    count, limits.vms);
	int taken = 0;
	while (taken < count && try_to_take(places[taken], memory_mib))
		taken++;
	return taken;
}

static void wait_in_line(int line, bool is_first, const int *places, int count, long memory_mib,
			 double patience)
{
	pthread_t clock;
	if (pthread_create(&clock, NULL, watch_the_clock, &patience))
		die("cannot create a thread");
	while (!is_first) {
		is_first = !flock(line, LOCK_EX);
		if (!is_first && errno != EINTR)
			die("cannot wait in line: %s", strerror(errno));
	}
	int taken = 0;
	while ((taken += take_free_places(places + taken, count - taken, memory_mib)) < count)
		usleep(CHECK_INTERVAL);
	pthread_cancel(clock);
	pthread_join(clock, NULL);
}

void take_places(int *places, int count, long memory_mib, double patience)
{
	struct limits limits;
	bool has_limits = load_limits(&limits);
	for (int i = 0; i < count; i++)
		places[i] = has_limits ? open_places() : -1;
	if (!has_limits)
		return;
	// A file of its own, because the VMs keep the others, and with them would also stay first
	int line = open_places();
	bool is_first = !flock(line, LOCK_EX | LOCK_NB);
	int taken = is_first ? take_free_places(places, count, memory_mib) : 0;
	if (taken < count)
		wait_in_line(line, is_first, places + taken, count - taken, memory_mib, patience);
	close(line);
}

static void show_line(const char *name, long used, long limit, const char *unit)
{
	if (limit)
		printf("%s%ld of %ld%s\n", name, used, limit, unit);
	else
		printf("%s%ld%s, no limit\n", name, used, unit);
}

void show_places(void)
{
	struct limits limits;
	if (!load_limits(&limits)) {
		puts("There are no limits, so VMs are not counted. To set some: fvm limits --help");
		return;
	}
	int places = open_places();
	struct usage usage = count_places(places);
	close(places);
	show_line("VMs     ", usage.vms, limits.vms, "");
	show_line("memory  ", usage.memory_mib, limits.memory_mib, " MiB");
}
