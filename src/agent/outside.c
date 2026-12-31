// SPDX-License-Identifier: GPL-2.0-only
// Lets programs in the VM reach those servers outside that the host allows, without a network.
//
// We have a network namespace of our own, behind a network interface of the VM, and pretend to be
// the whole internet there. Names lead to addresses that we make up. When a program connects to
// one, we tell the host the name, and it opens the real connection if that is allowed. All
// decisions are the host's: a program that takes over this part of the VM gains nothing by it.
#include "outside.h"
#include "nolibc.h"

#include <linux/in.h>
#include <linux/sched.h>

#include "name_server.h"
#include "netlink.h"
#include "protocol.h"
#include "relay.h"

#define AF_INET 2
#define SOCK_STREAM 1
#define SOCK_DGRAM 2
#define SOCK_CLOEXEC 02000000
#define SOCK_NONBLOCK 04000
#define SOL_SOCKET 1
#define SO_LINGER 13
#define SHUT_RDWR 2
#define SO_RCVBUFFORCE 33
#define WAITING_CLIENTS 256
#define LISTENER_COUNT 64
#define LOCK_PAUSE_MS 1

#define INTERFACE "fvm0"
#define INDEX_HERE 1000 // of the interface, on the side of the programs
#define INDEX_THERE 2
#define ADDRESS_HERE 0xc6120001u  // 198.18.0.1. This range is for tests, and never on the internet
#define ADDRESS_THERE 0xc6120002u // 198.18.0.2
#define LINK_PREFIX_LENGTH 30
#define NAME_SERVER_ADDRESS 0xa9fe0101u // 169.254.1.1, which is in /etc/resolv.conf
#define NAME_SERVER_PORT 53
// Programs repeat a lost question only after 5 seconds, so there has to be room for many
#define NAME_SERVER_BUFFER (8 << 20)

// In our namespace. Created in advance, because processes that exist already could not get them. A
// listener keeps its port forever, so there are some to spare for a VM that is copied while it
// runs, if its copies may use other ports.
static int name_socket = -1;
static int listeners[LISTENER_COUNT];

// Shared by all processes that serve the host. In a copy of a running VM, the one that serves the
// host of the original is still there when the next one begins.
static struct {
	int lock;
	int server;                           // the process that serves names now, or 0
	unsigned short ports[LISTENER_COUNT]; // 0: not used yet
	int is_listening[LISTENER_COUNT];
} *shared;

static void lock_shared(void)
{
	while (__atomic_exchange_n(&shared->lock, 1, __ATOMIC_ACQUIRE))
		msleep(LOCK_PAUSE_MS);
}

static void unlock_shared(void)
{
	__atomic_store_n(&shared->lock, 0, __ATOMIC_RELEASE);
}

static int bind_to(int fd, unsigned int address, unsigned short port)
{
	struct sockaddr_in name = {.sin_family = AF_INET, .sin_port = __builtin_bswap16(port)};
	name.sin_addr.s_addr = __builtin_bswap32(address);
	return syscall(__NR_bind, fd, &name, sizeof(name));
}

static int open_sockets(void)
{
	const int buffer = NAME_SERVER_BUFFER;
	name_socket = syscall(__NR_socket, AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	for (int i = 0; i < LISTENER_COUNT; i++) {
		listeners[i] =
		    syscall(__NR_socket, AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
		if (listeners[i] < 0)
			return -1;
	}
	if (syscall(__NR_setsockopt, name_socket, SOL_SOCKET, SO_RCVBUFFORCE, &buffer,
		    sizeof(buffer)))
		return -1;
	return bind_to(name_socket, NAME_SERVER_ADDRESS, NAME_SERVER_PORT);
}

static int set_up_namespace(int programs)
{
	return add_interface_pair(INTERFACE, INDEX_THERE, INDEX_HERE, programs) ||
	       switch_interface(1, 1) || switch_interface(INDEX_THERE, 1) ||
	       add_address(INDEX_THERE, ADDRESS_THERE, LINK_PREFIX_LENGTH) ||
	       own_all_addresses_but(INDEX_THERE, ADDRESS_HERE & ~3u, LINK_PREFIX_LENGTH) ||
	       open_sockets();
}

void prepare_outside(void)
{
	int programs = open("/proc/self/ns/net", O_RDONLY, 0);
	shared =
	    mmap(0, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (programs < 0 || shared == MAP_FAILED || syscall(__NR_unshare, CLONE_NEWNET))
		return;
	if (set_up_namespace(programs) || prepare_names())
		name_socket = -1; // so that serve_names() reports it
	syscall(__NR_setns, programs, CLONE_NEWNET);
	if (switch_interface(INDEX_HERE, 1) ||
	    add_address(INDEX_HERE, ADDRESS_HERE, LINK_PREFIX_LENGTH))
		name_socket = -1;
	close(programs);
}

// Two routes for half of all addresses each: they win against a default route, if there is one.
static int let_programs_in(int has_old_routes)
{
	if (has_old_routes)
		switch_interface(INDEX_HERE, 0);
	return switch_interface(INDEX_HERE, 1) || add_route(INDEX_HERE, 0, 1, ADDRESS_THERE) ||
	       add_route(INDEX_HERE, 0x80000000u, 1, ADDRESS_THERE);
}

static void stop_listening(void)
{
	for (int i = 0; i < LISTENER_COUNT; i++) {
		if (shared->is_listening[i])
			syscall(__NR_shutdown, listeners[i], SHUT_RDWR);
		shared->is_listening[i] = 0;
	}
}

static int listen_on(unsigned short port)
{
	int i = 0;
	while (i < LISTENER_COUNT && shared->ports[i] && shared->ports[i] != port)
		i++;
	if (i == LISTENER_COUNT) {
		errno = EMFILE;
		return -1;
	}
	if ((!shared->ports[i] && bind_to(listeners[i], 0, port)) ||
	    syscall(__NR_listen, listeners[i], WAITING_CLIENTS))
		return -1;
	shared->ports[i] = port;
	shared->is_listening[i] = 1;
	return 0;
}

static int listen_on_ports(int host)
{
	unsigned char count, bytes[2 * OUTSIDE_MAX_PORTS];
	if (!read_exactly(host, &count, 1) || count > OUTSIDE_MAX_PORTS ||
	    !read_exactly(host, bytes, 2 * count))
		return -1;
	stop_listening();
	for (int i = 0; i < count; i++) {
		if (listen_on(bytes[2 * i] | bytes[2 * i + 1] << 8))
			return -1;
	}
	return 0;
}

// Programs then learn at once that they cannot connect, and any other network works again.
static void end_service(void)
{
	lock_shared();
	if (shared->server == getpid()) {
		stop_listening();
		switch_interface(INDEX_HERE, 0);
		shared->server = 0;
	}
	unlock_shared();
}

void serve_names(int host)
{
	unsigned char answer = 0;
	if (name_socket < 0) {
		answer = ENOSYS;
	} else {
		lock_shared();
		int is_copy = shared->server;
		shared->server = getpid();
		if (listen_on_ports(host) || let_programs_in(is_copy))
			answer = errno ? errno : EINVAL;
		unlock_shared();
	}
	if (write_all(host, &answer, 1) && !answer)
		answer_queries(name_socket, host);
	if (answer != ENOSYS)
		end_service();
}

// ---- connections

// Several processes wait at the same time, and one gets the client. Returns -1 if the host leaves.
static int accept_program(int host)
{
	struct pollfd waiting[LISTENER_COUNT + 1];
	for (int i = 0; i < LISTENER_COUNT;
	     i++) // poll() returns at once for one that is not in use
		waiting[i] =
		    (struct pollfd){shared->is_listening[i] ? listeners[i] : -1, POLLIN, 0};
	waiting[LISTENER_COUNT] = (struct pollfd){host, POLLIN, 0};
	for (;;) {
		poll(waiting, LISTENER_COUNT + 1, -1);
		if (waiting[LISTENER_COUNT].revents)
			return -1;
		for (int i = 0; i < LISTENER_COUNT; i++) {
			int program = -1;
			if (waiting[i].revents & POLLIN)
				program = syscall(__NR_accept4, listeners[i], 0, 0, 0);
			if (program >= 0)
				return program;
			if (waiting[i].revents & ~POLLIN)
				waiting[i].fd = -1; // this one is closed now
		}
	}
}

static int send_destination(int host, int program)
{
	struct sockaddr_in destination;
	unsigned int size = sizeof(destination);
	unsigned char message[3 + NAME_MAX_BYTES + 1];
	if (syscall(__NR_getsockname, program, &destination, &size))
		return 0;
	unsigned int port = __builtin_bswap16(destination.sin_port);
	char *name = (char *)message + 3;
	find_name(__builtin_bswap32(destination.sin_addr.s_addr), name);
	message[0] = port;
	message[1] = port >> 8;
	message[2] = strlen(name);
	return write_all(host, message, 3 + message[2]);
}

void serve_outside_connection(int host)
{
	unsigned char answer;
	int program = name_socket < 0 ? -1 : accept_program(host);
	if (program < 0)
		return;
	if (send_destination(host, program) && read_exactly(host, &answer, 1) && !answer) {
		relay(host, program);
		return;
	}
	// The program is connected already. Break that off, or it would look like an empty answer.
	const int abort[] = {1, 0};
	syscall(__NR_setsockopt, program, SOL_SOCKET, SO_LINGER, abort, sizeof(abort));
	close(program);
}
