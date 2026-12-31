// SPDX-License-Identifier: GPL-2.0-only
// Receives the files that a running VM is saved to (-F).
#define _GNU_SOURCE
#include "fork_control.h"
#include "changes.h"
#include "layers.h"
#include "snapshot.h"
#include "util.h"

#include <linux/limits.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

struct fork_control fork_control = {
    .listen_fd = -1, .wake_fd = -1, .lock = PTHREAD_MUTEX_INITIALIZER};

void fork_control_prepare(const char *socket)
{
	fork_control.listen_fd = inherited_stream_socket('F', socket);
	fork_control.wake_fd = CHECK(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
}

void fork_control_refuse(void)
{
	close(fork_control.listen_fd);
	fork_control.listen_fd = -1;
}

static bool change_state(enum fork_state from, enum fork_state to)
{
	int expected = from;
	return atomic_compare_exchange_strong(&fork_control.state, &expected, to);
}

// ---- on a vCPU

void fork_control_take_free_list(uint32_t page)
{
	pthread_mutex_lock(&fork_control.lock);
	if (fork_control.state == FORK_WANTED || fork_control.state == FORK_READY)
		changes_read_free_pages(page);
	if (change_state(FORK_WANTED, FORK_WORKING))
		eventfd_write(fork_control.wake_fd, 1);
	pthread_mutex_unlock(&fork_control.lock);
}

bool fork_control_begin_rest(void)
{
	pthread_mutex_lock(&fork_control.lock);
	bool is_wanted = change_state(FORK_READY, FORK_STOPPED);
	pthread_mutex_unlock(&fork_control.lock);
	return is_wanted;
}

void fork_control_end_rest(struct pause_times pause)
{
	fork_control.pause = pause;
	change_state(FORK_STOPPED, FORK_SAVED);
	eventfd_write(fork_control.wake_fd, 1);
}

// ---- on our thread

struct request {
	int client;
	char name[PATH_MAX]; // of the new layer. Only for our own list
	int reading_fd;      // the same file as snapshot.fd
};

static void close_file(int *fd)
{
	if (*fd >= 0)
		close(*fd);
	*fd = -1;
}

static bool receive_request(struct request *request)
{
	struct iovec data = {request->name, sizeof(request->name) - 1};
	int fds[2];
	union {
		char space[CMSG_SPACE(sizeof(fds))];
		struct cmsghdr aligned;
	} control = {0};
	struct msghdr message = {.msg_iov = &data,
				 .msg_iovlen = 1,
				 .msg_control = control.space,
				 .msg_controllen = sizeof(control.space)};
	ssize_t length = recvmsg(request->client, &message, MSG_CMSG_CLOEXEC);
	struct cmsghdr *header = CMSG_FIRSTHDR(&message);
	if (length <= 0 || !header || header->cmsg_level != SOL_SOCKET ||
	    header->cmsg_type != SCM_RIGHTS || header->cmsg_len != CMSG_LEN(sizeof(fds)))
		return false;
	request->name[length] = 0;
	memcpy(fds, CMSG_DATA(header), sizeof(fds));
	snapshot.fd = fds[0];
	request->reading_fd = fds[1];
	return true;
}

static void send_text(int client, const char *text)
{
	size_t length = strlen(text);
	while (length) {
		ssize_t sent = write(client, text, length);
		if (sent <= 0)
			return; // it has left, and will not miss this
		text += sent;
		length -= sent;
	}
}

static void send_report(int client, const struct saved_changes *saved, uint64_t most_us)
{
	char line[300];
	const struct pause_times *pause = &fork_control.pause;
	snprintf(line, sizeof(line),
		 "saved freeze_us=%lu state_us=%lu copy_us=%lu before_us=%lu chunks=%lu "
		 "loose_pages=%lu disk_blocks=%lu in_pause=%lu bytes=%lu\n",
		 pause->freeze_us, pause->state_us, pause->copy_us, most_us, saved->chunks,
		 saved->loose_pages, saved->disk_blocks, saved->pages_in_pause, saved->bytes);
	send_text(client, line);
	for (uint32_t i = 0; i < layers.table.count; i++) {
		send_text(client, layers.names[i]);
		send_text(client, "\n");
	}
}

static void send_failure(int client)
{
	char line[40];
	snprintf(line, sizeof(line), "failed %d\n", snapshot.write_error);
	send_text(client, line);
}

static void finish(struct request *request, uint64_t most_us)
{
	struct saved_changes saved = layers_finish_saving();
	close_file(&snapshot.fd);
	if (snapshot.write_error) {
		send_failure(request->client);
		return;
	}
	layers_adopt(request->name, request->reading_fd);
	request->reading_fd = -1;
	send_report(request->client, &saved, most_us);
}

// Returns false if the client has left before the VM was saved.
static bool wait_for_vcpu(int client)
{
	eventfd_t count;
	struct pollfd events[] = {{.fd = fork_control.wake_fd, .events = POLLIN},
				  {.fd = client, .events = POLLIN}};
	while (poll(events, 2, -1) < 0)
		;
	if (!events[0].revents)
		return false;
	eventfd_read(fork_control.wake_fd, &count);
	return true;
}

// From here on, the guest cannot begin to save. If it has begun, wait until it is done.
static bool give_up(void)
{
	pthread_mutex_lock(&fork_control.lock);
	bool has_ended = change_state(FORK_WANTED, FORK_IDLE) ||
			 change_state(FORK_READY, FORK_IDLE) || fork_control.state == FORK_IDLE;
	pthread_mutex_unlock(&fork_control.lock);
	return has_ended;
}

static void save(struct request *request)
{
	uint64_t most_us = 0;
	change_state(FORK_IDLE, FORK_WANTED);
	send_text(request->client, "ready\n");
	for (;;) {
		if (!wait_for_vcpu(request->client) && give_up())
			return;
		if (fork_control.state == FORK_WORKING) {
			uint64_t start_time = monotonic_ns();
			layers_save_most();
			most_us = (monotonic_ns() - start_time) / 1000;
			change_state(FORK_WORKING, snapshot.write_error ? FORK_IDLE : FORK_READY);
			if (snapshot.write_error) {
				send_failure(request->client);
				return;
			}
		} else if (fork_control.state == FORK_SAVED) {
			finish(request, most_us);
			change_state(FORK_SAVED, FORK_IDLE);
			return;
		}
	}
}

void *fork_control_thread(void *unused)
{
	static struct request request;
	(void)unused;
	for (;;) {
		struct pollfd event = {.fd = fork_control.listen_fd, .events = POLLIN};
		if (poll(&event, 1, -1) <= 0)
			continue;
		request.client = accept4(fork_control.listen_fd, NULL, NULL, SOCK_CLOEXEC);
		if (request.client < 0)
			continue;
		if (receive_request(&request)) {
			changes_start_recording();
			save(&request);
			changes_stop_recording();
			close_file(&snapshot.fd);
			close_file(&request.reading_fd);
		}
		close(request.client);
	}
	return NULL;
}
