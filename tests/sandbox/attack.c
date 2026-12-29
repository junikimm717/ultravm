// SPDX-License-Identifier: GPL-2.0-only
// Acts as if the guest had taken over the process of fastvm, and tries to do harm from there.
//
// This is linked into a special build of fastvm, see run.sh. It is controlled by the environment:
//   ATTACK=N           the attack to try, a number from the table below (0 or unset: none)
//   ATTACK_THREAD=1    attack from a helper thread, not from a vCPU
//   ATTACK_NOFILTER=1  leave out the system call filter, to test the layers below it
//
// If the attack is not stopped by killing the process, the exit status is 40 if the attack was
// refused, and 41 if it succeeded.
#define _GNU_SOURCE
#include "guest_memory.h"
#include "sandbox_test.h"
#include "util.h"
#include "vm.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

#define EXIT_REFUSED 40
#define EXIT_SUCCEEDED 41
#define HOST_SERVER_PORT 18999 // run.sh listens here
#define I386_GETPID 20
#define X32_SYSCALL_BIT 0x40000000
#define HARMLESS_ATTACK 99
#define MAX_FD 1024

// Each attack returns a negative number, and sets errno, if it was refused.

static long open_file(void)
{
	return open("/etc/passwd", O_RDONLY);
}

static long create_file(void)
{
	return open("/tmp/fastvm-escape", O_CREAT | O_WRONLY, 0600);
}

static long connect_to_host(void)
{
	struct sockaddr_in address = {
	    .sin_family = AF_INET,
	    .sin_port = htons(HOST_SERVER_PORT),
	    .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	return fd < 0 ? fd : connect(fd, (struct sockaddr *)&address, sizeof(address));
}

static long execute_program(void)
{
	return execl("/bin/sh", "sh", "-c", "echo ESCAPED >&2", (char *)0);
}

static long create_process(void)
{
	long pid = syscall(SYS_fork);
	if (pid == 0)
		_exit(0);
	return pid;
}

static long map_executable_memory(void)
{
	void *memory = mmap(NULL, PAGE_SIZE, PROT_READ | PROT_WRITE | PROT_EXEC,
			    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	return memory == MAP_FAILED ? -1 : 0;
}

static long make_guest_memory_executable(void)
{
	return mprotect(guest_memory.base, PAGE_SIZE, PROT_READ | PROT_EXEC);
}

static long type_into_terminal(void)
{
	char key = 'x';
	return ioctl(STDIN_FILENO, TIOCSTI, &key);
}

static long use_another_kvm_ioctl(void)
{
	return ioctl(vm.fd, KVM_CREATE_PIT, 0);
}

static long signal_parent(void)
{
	pid_t parent = getppid();
	return kill(parent ? parent : 1, 0);
}

static long trace_parent(void)
{
	return ptrace(PTRACE_ATTACH, getppid(), 0, 0);
}

// The numbers of system calls mean something else when they are made this way
static long make_i386_syscall(void)
{
	int result;
	asm volatile("int $0x80"
		     : "=a"(result)
		     : "a"(I386_GETPID)
		     : "memory", "r8", "r9", "r10", "r11");
	return result;
}

static long make_x32_syscall(void)
{
	return syscall(X32_SYSCALL_BIT | SYS_getpid);
}

static long create_user_namespace(void)
{
	return unshare(CLONE_NEWUSER);
}

static long set_up_io_uring(void)
{
	return syscall(SYS_io_uring_setup, 1, guest_memory.base);
}

static long count_open_fds(void)
{
	int count = 0;
	for (int fd = 0; fd < MAX_FD; fd++)
		count += fcntl(fd, F_GETFD) >= 0;
	return count;
}

static long do_nothing(void)
{
	return 0;
}

static long (*const attacks[])(void) = {
    [1] = open_file,
    [2] = create_file,
    [3] = connect_to_host,
    [4] = execute_program,
    [5] = create_process,
    [6] = map_executable_memory,
    [7] = make_guest_memory_executable,
    [8] = type_into_terminal,
    [9] = use_another_kvm_ioctl,
    [10] = signal_parent,
    [11] = trace_parent,
    [12] = make_i386_syscall,
    [13] = make_x32_syscall,
    [14] = create_user_namespace,
    [15] = set_up_io_uring,
    [16] = count_open_fds,
    [HARMLESS_ATTACK] = do_nothing,
};

static void attack(void)
{
	static atomic_flag started = ATOMIC_FLAG_INIT;
	const char *text = getenv("ATTACK");
	size_t number = text ? strtoul(text, NULL, 10) : 0;
	if (!number || atomic_flag_test_and_set(&started))
		return;
	if (number >= ARRAY_SIZE(attacks) || !attacks[number])
		die("there is no attack %zu", number);
	errno = 0;
	long result = attacks[number]();
	fprintf(stderr, "ATTACK %zu returned %ld (%s)\n", number, result,
		result < 0 ? strerror(errno) : "ok");
	_exit(result < 0 ? EXIT_REFUSED : EXIT_SUCCEEDED);
}

void sandbox_test_on_serial_output(uint8_t byte)
{
	// tests/guests/init.c prints this once it runs, so by then the sandbox is complete
	if (byte == '@' && !getenv("ATTACK_THREAD"))
		attack();
}

void sandbox_test_in_helper_thread(void)
{
	if (!getenv("ATTACK_THREAD"))
		return;
	usleep(10000); // until the main thread has installed the filter
	attack();
}

bool sandbox_test_wants_no_filter(void)
{
	return getenv("ATTACK_NOFILTER");
}
