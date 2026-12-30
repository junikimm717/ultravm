// SPDX-License-Identifier: GPL-2.0-only
// Reading, writing, and passing on what comes over a connection.
#include "relay.h"
#include "nolibc.h"

#define SHUT_WR 1

int write_all(int fd, const void *data, unsigned int length)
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

int read_exactly(int fd, void *data, unsigned int length)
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
void relay(int host, int server)
{
	int pid = fork();
	int from = pid ? host : server, to = pid ? server : host;
	while (pid >= 0 && pass_on(from, to))
		;
	if (pid > 0)
		waitpid(pid, 0, 0); // orphans would remain as zombies until the next command
}
