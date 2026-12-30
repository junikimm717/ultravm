// SPDX-License-Identifier: GPL-2.0-only
// Reading from connections, and passing on what comes over them.
#include "relay.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "guest_channel.h"

bool read_exactly(int fd, void *data, size_t length)
{
	uint8_t *next = data;
	while (length) {
		ssize_t count = read(fd, next, length);
		if (count < 0 && errno == EINTR)
			continue;
		if (count <= 0)
			return false;
		next += count;
		length -= count;
	}
	return true;
}

void limit_reading(int fd, int seconds)
{
	struct timeval limit = {.tv_sec = seconds};
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof(limit));
}

// Waits for data. Returns false if there is no point, because nobody would take it.
static bool wait_for_data(int from, int to)
{
	struct pollfd waiting[] = {{from, POLLIN, 0}, {to, 0, 0}};
	while (poll(waiting, 2, -1) < 0) {
		if (errno != EINTR)
			return false;
	}
	return !waiting[1].revents;
}

struct direction {
	int from, to;
};

static void *pass_on(void *argument)
{
	const struct direction *direction = argument;
	uint8_t buffer[65536];
	while (wait_for_data(direction->from, direction->to)) {
		ssize_t length = read(direction->from, buffer, sizeof(buffer));
		if (length < 0 && errno == EINTR)
			continue;
		if (length <= 0 || !write_all(direction->to, buffer, length, 0))
			break;
	}
	shutdown(direction->to, SHUT_WR);
	return NULL;
}

void relay(int one, int other)
{
	struct direction there = {one, other}, back = {other, one};
	pthread_t thread;
	if (pthread_create(&thread, NULL, pass_on, &there))
		return;
	pass_on(&back);
	pthread_join(thread, NULL);
}
