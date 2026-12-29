// SPDX-License-Identifier: GPL-2.0-only
// Serves direct connections from the host, each in a process of its own.
#include "direct.h"
#include "nolibc.h"

#include <linux/in.h>
#include <linux/in6.h>
#include <linux/prctl.h>

#include "conversation.h"
#include "process.h"
#include "protocol.h"

#define AF_INET 2
#define AF_INET6 10
#define AF_VSOCK 40
#define SOCK_STREAM 1
#define SHUT_WR 1
#define PORT_COUNT 65536
#define STATE_LISTENING 0x0a
#define ANY_ADDRESS 0xffffffffu

// The header with this needs a C library.
struct vsock_address {
	unsigned short family, reserved;
	unsigned int port, address;
	unsigned char zero[4];
};

static unsigned short swap_bytes(unsigned short number)
{
	return number << 8 | number >> 8;
}

static int write_all(int fd, const void *data, unsigned int length)
{
	const unsigned char *next = data;
	while (length) {
		ssize_t written = write(fd, next, length);
		if (written <= 0)
			return 0;
		next += written;
		length -= written;
	}
	return 1;
}

static int read_exactly(int fd, void *data, unsigned int length)
{
	unsigned char *next = data;
	while (length) {
		ssize_t count = read(fd, next, length);
		if (count <= 0)
			return 0;
		next += count;
		length -= count;
	}
	return 1;
}

// ---- forwarding

static int connect_to(int family, const void *address, unsigned int size)
{
	int fd = syscall(__NR_socket, family, SOCK_STREAM, 0);
	if (fd < 0)
		return -1;
	if (syscall(__NR_connect, fd, address, size) == 0)
		return fd;
	int reason = errno;
	close(fd);
	errno = reason;
	return -1;
}

// Many servers only listen on one of the two addresses of "localhost".
static int connect_to_port(unsigned short port)
{
	struct sockaddr_in version4 = {.sin_family = AF_INET, .sin_port = swap_bytes(port)};
	struct sockaddr_in6 version6 = {.sin6_family = AF_INET6, .sin6_port = swap_bytes(port)};
	version4.sin_addr.s_addr = 0x0100007f; // 127.0.0.1
	version6.sin6_addr.in6_u.u6_addr8[15] = 1;
	int fd = connect_to(AF_INET, &version4, sizeof(version4));
	int reason = errno;
	if (fd < 0)
		fd = connect_to(AF_INET6, &version6, sizeof(version6));
	if (fd < 0)
		errno = reason;
	return fd;
}

// Waits for data and moves it. Returns 0 once nothing will follow, which the other side is told, or
// if nobody would take it.
static int pass_on(int from, int to)
{
	static unsigned char buffer[65536];
	struct pollfd waiting[] = {{from, POLLIN, 0}, {to, 0, 0}};
	poll(waiting, 2, -1);
	ssize_t length = waiting[1].revents ? 0 : read(from, buffer, sizeof(buffer));
	if (length > 0 && write_all(to, buffer, length))
		return 1;
	syscall(__NR_shutdown, to, SHUT_WR);
	return 0;
}

// One process for each direction: then neither has to wait because the other one cannot write.
static void relay(int host, int server)
{
	int pid = fork();
	int from = pid ? host : server, to = pid ? server : host;
	while (pid >= 0 && pass_on(from, to))
		;
	if (pid > 0)
		waitpid(pid, 0, 0); // orphans would remain as zombies until the next command
}

static void forward(int host)
{
	unsigned char bytes[2];
	if (!read_exactly(host, bytes, sizeof(bytes)))
		return;
	int server = connect_to_port(bytes[0] | bytes[1] << 8);
	unsigned char answer = server < 0 ? errno : 0;
	if (write_all(host, &answer, 1) && server >= 0)
		relay(host, server);
}

// ---- listing ports

static unsigned int parse_hexadecimal(const char **text)
{
	unsigned int number = 0;
	for (;; (*text)++) {
		char digit = **text;
		if (digit >= '0' && digit <= '9')
			number = number * 16 + digit - '0';
		else if (digit >= 'A' && digit <= 'F')
			number = number * 16 + digit - 'A' + 10;
		else
			return number;
	}
}

// A line looks like "  0: 0100007F:1F90 00000000:0000 0A ...": address and port of both sides, and
// the state.
static void note_line(const char *line, unsigned char *is_listening)
{
	const char *next = strchr(line, ':');
	next = next ? strchr(next + 1, ':') : 0;
	if (!next)
		return;
	next++;
	unsigned int port = parse_hexadecimal(&next) % PORT_COUNT;
	next = strchr(next, ':');
	next = next ? strchr(next, ' ') : 0;
	if (!next)
		return;
	next++;
	if (parse_hexadecimal(&next) == STATE_LISTENING)
		is_listening[port] = 1;
}

static void note_ports(const char *path, unsigned char *is_listening)
{
	char line[256];
	unsigned int length = 0;
	int fd = open(path, O_RDONLY, 0);
	char next;
	while (fd >= 0 && read(fd, &next, 1) == 1) {
		if (next != '\n' && length < sizeof(line) - 1) {
			line[length++] = next;
		} else if (next == '\n') {
			line[length] = 0;
			note_line(line, is_listening);
			length = 0;
		}
	}
	if (fd >= 0)
		close(fd);
}

static void list_ports(int host)
{
	static unsigned char is_listening[PORT_COUNT];
	unsigned char unused;
	note_ports("/proc/net/tcp", is_listening);
	note_ports("/proc/net/tcp6", is_listening);
	for (unsigned int port = 1; port < PORT_COUNT; port++) {
		unsigned char bytes[2] = {port, port >> 8};
		if (is_listening[port] && !write_all(host, bytes, sizeof(bytes)))
			return;
	}
	if (write_all(host, "\0", 2))
		read(host, &unused, 1);
}

// ---- commands

static void run_commands(int host)
{
	remember_children(); // to learn how they end
	set_fd(host, F_SETFL, O_RDWR | O_NONBLOCK);
	start_conversation(host);
	while (continue_conversation()) {
		struct pollfd waiting = {host, POLLIN, 0};
		poll(&waiting, 1, -1);
	}
}

// ---- the service

static void serve_connection(int host)
{
	unsigned char wanted;
	if (!read_exactly(host, &wanted, 1))
		return;
	if (wanted == DIRECT_FORWARD)
		forward(host);
	else if (wanted == DIRECT_LIST)
		list_ports(host);
	else if (wanted == DIRECT_COMMANDS)
		run_commands(host);
}

void start_direct_service(void)
{
	struct vsock_address address = {
	    .family = AF_VSOCK, .port = DIRECT_PORT, .address = ANY_ADDRESS};
	int listener = syscall(__NR_socket, AF_VSOCK, SOCK_STREAM, 0);
	if (listener < 0 || syscall(__NR_bind, listener, &address, sizeof(address)) ||
	    syscall(__NR_listen, listener, 64) || fork()) {
		if (listener >= 0)
			close(listener);
		return;
	}
	setsid(); // not part of any command that gets killed
	survive_broken_pipes();
	allow_killing_for_memory(0); // or nobody could reach the VM any more
	forget_children();
	// Programs that a command leaves in the background then become our children when it ends,
	// and not those of process 1, which would only clear them away after its next command.
	syscall(__NR_prctl, PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0);
	for (;;) {
		int host = syscall(__NR_accept4, listener, 0, 0, 0);
		if (host < 0) {
			sleep(1); // for example because there are too many files
			continue;
		}
		if (fork() == 0) {
			close(listener);
			serve_connection(host);
			_exit(0);
		}
		close(host);
	}
}
