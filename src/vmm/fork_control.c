// SPDX-License-Identifier: GPL-2.0-only
// Receives the files that a running VM is saved to (-F).
#define _GNU_SOURCE
#include "fork_control.h"
#include "changes.h"
#include "layers.h"
#include "snapshot.h"
#include "util.h"

#include <poll.h>
#include <stddef.h>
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

// The name is that of the file when seen from the root directory.
static int receive_file(int client, char *path, size_t size)
{
	struct iovec data = {path, size - 1};
	union {
		char space[CMSG_SPACE(sizeof(int))];
		struct cmsghdr aligned;
	} control = {0};
	struct msghdr message = {.msg_iov = &data,
				 .msg_iovlen = 1,
				 .msg_control = control.space,
				 .msg_controllen = sizeof(control.space)};
	int fd = -1;
	ssize_t length = recvmsg(client, &message, MSG_CMSG_CLOEXEC);
	if (length <= 0)
		return -1;
	path[length] = 0;
	struct cmsghdr *header = CMSG_FIRSTHDR(&message);
	if (header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS)
		memcpy(&fd, CMSG_DATA(header), sizeof(fd));
	return fd;
}

static void finish(int client, const char *path, uint64_t most_us)
{
	char report[256];
	uint64_t start_time = monotonic_ns();
	struct saved_changes saved = layers_finish_saving(path);
	const struct pause_times *pause = &fork_control.pause;
	int length = snprintf(report, sizeof(report),
			      "freeze_us=%lu state_us=%lu copy_us=%lu before_us=%lu after_us=%lu "
			      "chunks=%lu loose_pages=%lu disk_blocks=%lu in_pause=%lu bytes=%lu\n",
			      pause->freeze_us, pause->state_us, pause->copy_us, most_us,
			      (monotonic_ns() - start_time) / 1000, saved.chunks, saved.loose_pages,
			      saved.disk_blocks, saved.pages_in_pause, saved.bytes);
	if (write(client, report, length) != length)
		perror("fastvm: cannot report");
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

// Returns whether the VM was saved.
static bool serve(int client, const char *path)
{
	uint64_t most_us = 0;
	changes_start_recording();
	change_state(FORK_IDLE, FORK_WANTED);
	for (;;) {
		if (!wait_for_vcpu(client) && give_up())
			return false;
		if (fork_control.state == FORK_WORKING) {
			uint64_t start_time = monotonic_ns();
			bool is_possible = layers_save_most();
			most_us = (monotonic_ns() - start_time) / 1000;
			change_state(FORK_WORKING, is_possible ? FORK_READY : FORK_IDLE);
			if (!is_possible)
				return false;
		} else if (fork_control.state == FORK_SAVED) {
			finish(client, path, most_us);
			change_state(FORK_SAVED, FORK_IDLE);
			return true;
		}
	}
}

void *fork_control_thread(void *unused)
{
	static char path[PATH_MAX];
	(void)unused;
	for (;;) {
		struct pollfd event = {.fd = fork_control.listen_fd, .events = POLLIN};
		if (poll(&event, 1, -1) <= 0)
			continue;
		int client = accept4(fork_control.listen_fd, NULL, NULL, SOCK_CLOEXEC);
		if (client < 0)
			continue;
		snapshot.fd = receive_file(client, path, sizeof(path));
		if (snapshot.fd >= 0) {
			bool is_saved = serve(client, path);
			changes_stop_recording();
			if (!is_saved)
				close(snapshot.fd);
			snapshot.fd = -1;
		}
		close(client);
	}
	return NULL;
}
