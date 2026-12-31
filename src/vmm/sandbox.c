// SPDX-License-Identifier: GPL-2.0-only
// Takes everything away from this process that it does not need to run the VM.
#define _GNU_SOURCE
#include "sandbox.h"
#include "fork_control.h"
#include "layers.h"
#include "profiler.h"
#include "sandbox_test.h"
#include "seccomp.h"
#include "snapshot.h"
#include "trace.h"
#include "util.h"
#include "virtio.h"
#include "virtio_console.h"
#include "vm.h"
#include "working_set.h"

#include <errno.h>
#include <linux/capability.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_landlock_create_ruleset
#define SYS_landlock_create_ruleset 444
#define SYS_landlock_restrict_self 446
#endif

// Standard streams, KVM, channel, profiler, snapshot and pagemap, then those of -l, devices
#define MAX_KEPT_FDS (11 + MAX_HELD_FDS + 2 * MAX_DEVICES)

struct fd_list {
	int fds[MAX_KEPT_FDS];
	int count;
};

static void keep_fd(struct fd_list *list, int fd)
{
	if (fd >= 0)
		list->fds[list->count++] = fd;
}

static int compare_ints(const void *a, const void *b)
{
	return *(const int *)a - *(const int *)b;
}

// This includes whatever our parent process has leaked into us.
static void close_other_fds(void)
{
	struct fd_list keep = {.fds = {STDIN_FILENO, STDOUT_FILENO, STDERR_FILENO}, .count = 3};
	keep_fd(&keep, vm.kvm_fd);
	for (int i = 0; i < MAX_HELD_FDS; i++)
		keep_fd(&keep, vm.held_fds[i] ? vm.held_fds[i] : -1);
	for (int i = 0; i < devices.count; i++) {
		keep_fd(&keep, devices.list[i].fd);
		if (virtio_has_thread(&devices.list[i]))
			keep_fd(&keep, devices.list[i].wake_fd);
	}
	keep_fd(&keep, byte_channel.listen_fd);
	keep_fd(&keep, profiler.output ? fileno(profiler.output) : -1);
	keep_fd(&keep, snapshot.fd);
	keep_fd(&keep, fork_control.listen_fd);
	keep_fd(&keep, fork_control.wake_fd);
	keep_fd(&keep, layers.loose_fd);
	keep_fd(&keep, training.pagemap_fd);
	qsort(keep.fds, keep.count, sizeof(keep.fds[0]), compare_ints);
	for (int i = 0; i < keep.count; i++) {
		unsigned first = keep.fds[i] + 1;
		unsigned last = i + 1 < keep.count ? (unsigned)keep.fds[i + 1] - 1 : ~0u;
		if (first <= last)
			CHECK(syscall(SYS_close_range, first, last, 0));
	}
}

// Landlock is a feature of Linux with which a process can restrict itself. We deny every access
// right that the host's kernel knows about, and make no exceptions. Newer versions know more
// rights, so try them first.
static bool deny_all_with_landlock(void)
{
	static const struct {
		uint8_t file_rights, network_rights, scopes; // how many of each exist
	} versions[] = {
	    {17, 4, 2}, {17, 2, 2}, {16, 2, 2}, {16, 2, 0},
	    {15, 2, 0}, {15, 0, 0}, {14, 0, 0}, {13, 0, 0},
	};
	for (unsigned i = 0; i < ARRAY_SIZE(versions); i++) {
		uint64_t attributes[3] = {
		    (1ull << versions[i].file_rights) - 1,
		    (1ull << versions[i].network_rights) - 1,
		    (1ull << versions[i].scopes) - 1,
		};
		long fd = syscall(SYS_landlock_create_ruleset, attributes, sizeof(attributes), 0ul);
		if (fd < 0 && (errno == EINVAL || errno == E2BIG))
			continue;
		if (fd < 0)
			return false;
		CHECK(syscall(SYS_landlock_restrict_self, fd, 0ul));
		close(fd);
		return true;
	}
	return false;
}

static void enter_empty_namespaces(void)
{
	if (unshare(CLONE_NEWUSER | CLONE_NEWNET | CLONE_NEWNS | CLONE_NEWIPC | CLONE_NEWUTS |
		    CLONE_NEWCGROUP))
		die_errno("sandbox: cannot create namespaces; if this host forbids user "
			  "namespaces to ordinary users, consider -S no-userns");
	// Replace the root directory with an empty one that cannot be written to
	if (mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL))
		die_errno("sandbox: no rights in our own namespace. Ubuntu forbids this until "
			  "fastvm has an AppArmor profile: see \"Ubuntu\" in docs/security.md");
	CHECK(mount("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV | MS_NOEXEC | MS_RDONLY,
		    "nr_blocks=1,nr_inodes=1"));
	CHECK(chdir("/tmp"));
	CHECK(syscall(SYS_pivot_root, ".", "."));
	CHECK(umount2(".", MNT_DETACH));
	CHECK(chdir("/"));
}

// All that this VM can write to files is what it is saved to. It must not fill up the disk.
static void limit_files(void)
{
	const uint64_t size = layers_biggest_file();
	const struct rlimit limit = {size, size};
	signal(SIGXFSZ, SIG_IGN); // writing then fails with an error instead
	CHECK(setrlimit(RLIMIT_FSIZE, &limit));
}

static void drop_privileges(void)
{
	struct __user_cap_header_struct header = {_LINUX_CAPABILITY_VERSION_3, 0};
	struct __user_cap_data_struct none[2] = {0};
	CHECK(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
	CHECK(prctl(PR_SET_DUMPABLE, 0, 0, 0, 0));
	CHECK(syscall(SYS_capset, &header, none));
}

void sandbox_enter(enum sandbox_mode mode)
{
	if (mode == SANDBOX_OFF)
		return;
	close_other_fds();
	struct rlimit no_core_dump = {0, 0}; // it would contain the guest's memory
	CHECK(setrlimit(RLIMIT_CORE, &no_core_dump));
	if (fork_control.listen_fd >= 0)
		limit_files();
	if (mode == SANDBOX_ON)
		enter_empty_namespaces();
	drop_privileges();
	if (!deny_all_with_landlock()) {
		if (mode == SANDBOX_NO_USER_NAMESPACE)
			die("sandbox: -S no-userns needs Landlock, which this host does not have");
		if (verbose)
			fprintf(stderr, "fastvm: this host has no Landlock, relying on "
					"namespaces\n");
	}
	trace_mark("sandbox: process", 0);
}

void sandbox_filter_syscalls(enum sandbox_mode mode)
{
	if (mode == SANDBOX_OFF || sandbox_test_wants_no_filter())
		return;
	struct syscall_filter filter;
	build_syscall_filter(&filter);
	struct sock_fprog program = {filter.length, filter.instructions};
	// Applies to all threads. If one of them cannot be covered, this returns its ID.
	long result =
	    syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program);
	if (result)
		die_errno("sandbox: cannot install the system call filter");
	trace_mark("sandbox: syscalls", filter.length);
}
