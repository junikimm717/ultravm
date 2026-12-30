// SPDX-License-Identifier: GPL-2.0-only
// fvm forward: listens on ports here, and passes connections on to the agent in the VM. Each
// connection has a process of its own, with a thread for each direction: so none waits for another.
#define _GNU_SOURCE
#include "forward.h"

#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "../agent/protocol.h"
#include "fvm.h"
#include "guest_channel.h"
#include "relay.h"
#include "vm.h"

#define MAX_PORTS 16
#define ANSWER_TIME_LIMIT 10 // seconds. It is from the agent, and has nothing to do with the server

struct forwarded_port {
	uint16_t here, there;
};

static uint16_t parse_port(const char *text, const char *end)
{
	char *stop;
	long port = strtol(text, &stop, 10);
	if (stop != end || *text < '0' || *text > '9' || port < 1 || port > 65535)
		die("'%s' is not a port: use a number from 1 to 65535, or two as in 8080:80", text);
	return port;
}

static struct forwarded_port parse_forwarded_port(const char *text)
{
	const char *end = text + strlen(text);
	const char *colon = strchr(text, ':');
	uint16_t there = parse_port(colon ? colon + 1 : text, end);
	return (struct forwarded_port){colon ? parse_port(text, colon) : there, there};
}

static int listen_here(uint16_t port)
{
	struct sockaddr_in address = {
	    .sin_family = AF_INET,
	    .sin_port = htons(port),
	    .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
	};
	int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &(int){1}, sizeof(int));
	if (bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 64))
		die("cannot use port %d of this computer: %s (to use another one: "
		    "fvm forward NAME OTHER:%d)",
		    port, strerror(errno), port);
	return listener;
}

// Returns the connection, which the VM keeps open for as long as it runs. Prints the ports if
// wanted. The list comes from the VM, but whatever it sends are numbers, and they have to go up.
static int request_list(const char *vm_name, bool print)
{
	int connection = connect_directly(vm_name);
	if (connection < 0)
		die("no running VM named %s (to see all: fvm ls)", vm_name);
	limit_reading(connection, ANSWER_TIME_LIMIT);
	uint8_t bytes[2];
	int last = 0;
	bool is_good = write_all(connection, (char[]){DIRECT_LIST}, 1, 0);
	while (is_good && (is_good = read_exactly(connection, bytes, sizeof(bytes)))) {
		int port = bytes[0] | bytes[1] << 8;
		if (!port)
			return connection;
		is_good = port > last;
		last = port;
		if (is_good && print)
			printf("%d\n", port);
	}
	die("the VM %s does not answer. It has to be started with this version of fvm", vm_name);
}

static void end_with_parent(void)
{
	prctl(PR_SET_PDEATHSIG, SIGKILL);
}

static void serve_client(const char *vm_name, int client, uint16_t port)
{
	uint8_t request[] = {DIRECT_FORWARD, port, port >> 8}, answer;
	int connection = connect_directly(vm_name);
	limit_reading(connection, ANSWER_TIME_LIMIT);
	if (connection < 0 || !write_all(connection, request, sizeof(request), 0) ||
	    !read_exactly(connection, &answer, 1)) {
		fprintf(stderr, "fvm: the VM did not accept the connection. Are there too many?\n");
		return;
	}
	if (answer) {
		fprintf(stderr, "fvm: cannot connect to port %d in the VM: %s\n", port,
			answer == ECONNREFUSED ? "nobody listens there" : strerror(answer));
		return;
	}
	limit_reading(connection, 0);
	relay(client, connection);
}

static void accept_client(const char *vm_name, int listener, uint16_t port)
{
	int client = accept4(listener, NULL, NULL, SOCK_CLOEXEC);
	if (client < 0)
		return;
	pid_t pid = fork();
	if (pid == 0) {
		end_with_parent();
		serve_client(vm_name, client, port);
		_exit(0);
	}
	if (pid < 0)
		fprintf(stderr, "fvm: cannot start a process: %s\n", strerror(errno));
	close(client);
}

int forward_ports(const char *vm_name, char **ports)
{
	struct forwarded_port forwarded[MAX_PORTS];
	struct pollfd waiting[MAX_PORTS + 1];
	int count = 0;
	if (!*ports) {
		close(request_list(vm_name, true));
		return 0;
	}
	for (; ports[count]; count++)
		forwarded[count] = parse_forwarded_port(ports[count]);
	int vm = request_list(vm_name, false);
	for (int i = 0; i < count; i++)
		waiting[i] = (struct pollfd){listen_here(forwarded[i].here), POLLIN, 0};
	waiting[count] = (struct pollfd){vm, POLLIN, 0};
	for (int i = 0; i < count; i++)
		fprintf(stderr, "127.0.0.1:%d leads to port %d of %s\n", forwarded[i].here,
			forwarded[i].there, vm_name);

	signal(SIGCHLD, SIG_IGN); // they disappear by themselves
	signal(SIGPIPE, SIG_IGN);
	while (poll(waiting, count + 1, -1) > 0 || errno == EINTR) {
		if (waiting[count].revents) {
			fprintf(stderr, "fvm: the VM has ended, or does not answer any more\n");
			return 0;
		}
		for (int i = 0; i < count; i++) {
			if (waiting[i].revents)
				accept_client(vm_name, waiting[i].fd, forwarded[i].there);
		}
	}
	die("cannot wait for connections: %s", strerror(errno));
}
