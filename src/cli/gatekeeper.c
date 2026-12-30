// SPDX-License-Identifier: GPL-2.0-only
// Opens connections to servers on the internet for a VM that has no network, if they are allowed.
//
// The VM cannot open connections to us. Instead, we always keep a few open to its agent, which uses
// one of them when a program wants to connect, and says where to. See DIRECT_OUTSIDE in protocol.h.
//
// The VM is hostile, and talks to this process. So it gives up access to the user's files.
#define _GNU_SOURCE
#include "gatekeeper.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "../agent/protocol.h"
#include "file_access.h"
#include "fvm.h"
#include "guest_channel.h"
#include "internet.h"
#include "relay.h"

#define SPARE_CONNECTIONS 4
#define MAX_CONNECTIONS 56  // of the 64 that a VM accepts, so that commands still get through
#define START_TIME_LIMIT 10 // seconds
#define RETRY_DELAY 100000  // microseconds
#define IDLE_DELAY 100      // milliseconds, see answer_names()
#define MAX_LOG_SIZE (1 << 20)
#define MAX_SHOWN 20
#define PRIVATE_MARK '!' // in the log: this name leads to a private network

static const struct allowlist *allowed;
static int vm_socket, blocked_log;
static sem_t wanted, places; // connections to the VM: to be opened, and possible

static int connect_to_agent(char purpose)
{
	struct sockaddr_un address = {.sun_family = AF_UNIX};
	// The socket itself may have been deleted, so that nobody else can use it
	snprintf(address.sun_path, sizeof(address.sun_path), "/proc/self/fd/%d", vm_socket);
	int connection = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (connect(connection, (struct sockaddr *)&address, sizeof(address)) ||
	    !write_all(connection, &purpose, 1, 0)) {
		close(connection);
		return -1;
	}
	return connection;
}

static void note_blocked(const char *format, const char *name, int port)
{
	struct stat info;
	if (!is_server_name(name) || fstat(blocked_log, &info) || info.st_size > MAX_LOG_SIZE)
		return;
	dprintf(blocked_log, format, name, port);
}

static bool read_name(int connection, char name[NAME_MAX_BYTES + 1])
{
	uint8_t length;
	if (!read_exactly(connection, &length, 1) || length > NAME_MAX_BYTES ||
	    !read_exactly(connection, name, length))
		return false;
	name[length] = '\0';
	return true;
}

// ---- connections

static int open_connection(const char *name, uint16_t port)
{
	bool is_web = port == 80 || port == 443;
	if (!is_server_name(name) || !allows_server(allowed, name, port)) {
		note_blocked(is_web ? "%s\n" : "%s:%d\n", name, port);
		errno = EACCES;
		return -1;
	}
	int server = connect_to_internet(name, port);
	if (server < 0 && errno == EACCES)
		note_blocked("!%s\n", name, 0);
	return server;
}

static void serve_program(int agent, uint16_t port)
{
	char name[NAME_MAX_BYTES + 1];
	if (!read_name(agent, name))
		return;
	int server = open_connection(name, port);
	uint8_t answer = server < 0 ? errno : 0;
	if (write_all(agent, &answer, 1, 0) && server >= 0)
		relay(agent, server);
	close(server);
}

static void *keep_connection(void *unused)
{
	(void)unused;
	uint8_t port[2];
	int agent = connect_to_agent(DIRECT_OUTSIDE);
	bool is_used = agent >= 0 && read_exactly(agent, port, sizeof(port));
	if (!is_used)
		usleep(RETRY_DELAY); // the VM is ending, or has no place for another connection
	sem_post(&wanted);
	if (is_used)
		serve_program(agent, port[0] | port[1] << 8);
	close(agent);
	sem_post(&places);
	return NULL;
}

static void *keep_connections(void *unused)
{
	pthread_attr_t detached;
	pthread_attr_init(&detached);
	pthread_attr_setdetachstate(&detached, PTHREAD_CREATE_DETACHED);
	pthread_attr_setstacksize(&detached, 512 << 10);
	for (;;) {
		pthread_t thread;
		sem_wait(&wanted);
		sem_wait(&places);
		while (pthread_create(&thread, &detached, keep_connection, NULL))
			usleep(RETRY_DELAY);
	}
	return unused;
}

// ---- names

static int start_names(void)
{
	uint16_t ports[MAX_PORTS_OF_LIST];
	uint8_t request[1 + 2 * MAX_PORTS_OF_LIST], answer;
	int count = ports_of_list(allowed, ports);
	request[0] = count;
	for (int i = 0; i < count; i++) {
		request[1 + 2 * i] = ports[i];
		request[2 + 2 * i] = ports[i] >> 8;
	}
	int agent = connect_to_agent(DIRECT_NAMES);
	limit_reading(agent, START_TIME_LIMIT);
	if (agent < 0 || !write_all(agent, request, 1 + 2 * count, 0) ||
	    !read_exactly(agent, &answer, 1) || answer)
		_exit(EXIT_FVM_FAILED);
	limit_reading(agent, 0);
	return agent;
}

static void open_spares(void)
{
	for (int i = 0; i < SPARE_CONNECTIONS; i++)
		sem_post(&wanted);
}

// The names are not looked up here: a VM could tell others something by the names it asks for.
//
// Spare connections keep the VM busy for some milliseconds, while the user's command wants to
// start. So they have to wait until a program asks for a name. Some never do and connect to an
// address, so we do not wait for long.
static void answer_names(int agent)
{
	char name[NAME_MAX_BYTES + 1];
	struct pollfd question = {agent, POLLIN, 0};
	poll(&question, 1, IDLE_DELAY);
	open_spares();
	while (read_name(agent, name)) {
		uint8_t answer = is_server_name(name) && allows_name(allowed, name);
		if (!answer)
			note_blocked("%s\n", name, 0);
		if (!write_all(agent, &answer, 1, 0))
			return;
	}
}

// ---- the process

static void close_other_files(int ready)
{
	const int kept[] = {vm_socket, blocked_log, ready};
	int next = STDERR_FILENO + 1;
	for (size_t i = 0; i < sizeof(kept) / sizeof(*kept); i++)
		dup3(kept[i], next + 64 + i, O_CLOEXEC); // out of the way of the final places
	for (size_t i = 0; i < sizeof(kept) / sizeof(*kept); i++)
		dup3(next + 64 + i, next + i, O_CLOEXEC);
	close_range(next + sizeof(kept) / sizeof(*kept), ~0u, 0);
	int nowhere = open("/dev/null", O_RDWR);
	for (int fd = STDIN_FILENO; fd <= STDERR_FILENO; fd++)
		dup2(nowhere, fd);
	close(nowhere);
	vm_socket = next;
	blocked_log = next + 1;
}

static void __attribute__((noreturn)) keep_gate(int ready)
{
	pthread_t thread;
	setsid(); // a Ctrl-C is for the command in the VM
	signal(SIGPIPE, SIG_IGN);
	prctl(PR_SET_NAME, "fvm-gatekeeper");
	close_other_files(ready);
	ready = vm_socket + 2;
	prepare_name_lookups();
	give_up_files();
	int names = start_names();
	sem_init(&wanted, 0, 0);
	sem_init(&places, 0, MAX_CONNECTIONS);
	if (pthread_create(&thread, NULL, keep_connections, NULL))
		_exit(EXIT_FVM_FAILED);
	write_all(ready, "", 1, 0);
	close(ready);
	answer_names(names);
	_exit(0); // the VM has ended
}

struct gatekeeper start_gatekeeper(const struct allowlist *list, int socket_file, int log)
{
	int ends[2];
	if (pipe2(ends, O_CLOEXEC))
		die("cannot make a pipe: %s", strerror(errno));
	allowed = list;
	vm_socket = socket_file;
	blocked_log = log;
	struct gatekeeper gatekeeper = {.pid = fork(), .ready = ends[0]};
	if (gatekeeper.pid < 0)
		die("cannot start a process: %s", strerror(errno));
	if (gatekeeper.pid == 0)
		keep_gate(ends[1]);
	close(ends[1]);
	return gatekeeper;
}

bool wait_for_gatekeeper(const struct gatekeeper *gatekeeper)
{
	char byte;
	bool is_ready = read_exactly(gatekeeper->ready, &byte, 1);
	close(gatekeeper->ready);
	return is_ready;
}

// ---- telling the user

struct blocked_list {
	char lines[MAX_SHOWN][NAME_MAX_BYTES + 8];
	int count, more;
};

static void add_blocked(struct blocked_list *list, const char *line)
{
	for (int i = 0; i < list->count; i++) {
		if (!strcmp(list->lines[i], line))
			return;
	}
	if (list->count == MAX_SHOWN)
		list->more = 1;
	else
		snprintf(list->lines[list->count++], sizeof(list->lines[0]), "%s", line);
}

static void read_blocked(struct blocked_list *list, int log, off_t since)
{
	char line[NAME_MAX_BYTES + 8];
	int copy = dup(log);
	FILE *file = copy < 0 ? NULL : fdopen(copy, "r");
	if (!file)
		return;
	fseeko(file, since, SEEK_SET);
	while (fgets(line, sizeof(line), file)) {
		line[strcspn(line, "\n")] = '\0';
		add_blocked(list, line);
	}
	fclose(file);
}

static void explain_allowing(const struct blocked_list *blocked, const char *setup)
{
	if (!setup) {
		fprintf(stderr, "To allow one of them, start the VM with: --allow NAME\n");
		return;
	}
	fprintf(stderr, "To allow this: fvm allow %s", setup);
	for (int i = 0; i < blocked->count; i++) {
		if (*blocked->lines[i] != PRIVATE_MARK)
			fprintf(stderr, " %s", blocked->lines[i]);
	}
	fputc('\n', stderr);
}

void show_blocked(int log, off_t since, const char *setup)
{
	static struct blocked_list blocked;
	int could_be_allowed = 0;
	read_blocked(&blocked, log, since);
	for (int i = 0; i < blocked.count; i++) {
		const char *name = blocked.lines[i];
		if (*name == PRIVATE_MARK)
			fprintf(stderr,
				"fvm: blocked %s: it leads to this computer or a private network\n",
				name + 1);
		else if (!could_be_allowed++)
			fprintf(stderr, "fvm: blocked, because the VM may not connect there:\n");
		if (*name != PRIVATE_MARK)
			fprintf(stderr, "  %s\n", name);
	}
	if (blocked.more)
		fprintf(stderr, "  ... and more\n");
	if (could_be_allowed)
		explain_allowing(&blocked, setup);
}
