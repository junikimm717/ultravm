// SPDX-License-Identifier: GPL-2.0-only
// Error reporting, time, and small file helpers used everywhere.
#define _GNU_SOURCE
#include "util.h"
#include "terminal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

uint64_t monotonic_ns(void)
{
	struct timespec time;
	clock_gettime(CLOCK_MONOTONIC, &time);
	return time.tv_sec * 1000000000ull + time.tv_nsec;
}

void die(const char *format, ...)
{
	va_list arguments;
	va_start(arguments, format);
	terminal_restore();
	fprintf(stderr, "fastvm: ");
	vfprintf(stderr, format, arguments);
	fprintf(stderr, "\n");
	_exit(1);
}

void die_errno(const char *format, ...)
{
	int error = errno;
	va_list arguments;
	va_start(arguments, format);
	terminal_restore();
	fprintf(stderr, "fastvm: ");
	vfprintf(stderr, format, arguments);
	fprintf(stderr, " (%s)\n", strerror(error));
	_exit(1);
}

void *allocate_zeroed(size_t size)
{
	void *memory = mmap(NULL, size, PROT_READ | PROT_WRITE,
			    MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (memory == MAP_FAILED)
		die_errno("cannot allocate %zu bytes", size);
	return memory;
}

bool read_small_file(const char *path, char *buffer, size_t size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;
	ssize_t length = read(fd, buffer, size - 1);
	close(fd);
	if (length < 0)
		return false;
	buffer[length] = 0;
	return true;
}

int parse_inherited_fd(const char *text)
{
	char *end;
	long fd = strtol(text, &end, 10);
	if (end == text || *end || fd < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC))
		return -1;
	return fd;
}

int unix_socket(const char *path, struct sockaddr_un *address)
{
	*address = (struct sockaddr_un){.sun_family = AF_UNIX};
	if (strlen(path) >= sizeof(address->sun_path))
		die("%s: the path is too long for a socket", path);
	strcpy(address->sun_path, path);
	return CHECK(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
}

int listen_on(const char *path)
{
	struct sockaddr_un address;
	int fd = unix_socket(path, &address);
	mode_t old_mask = umask(077);
	if (bind(fd, (struct sockaddr *)&address, sizeof(address)) || listen(fd, 8))
		die_errno("cannot listen on %s", path);
	umask(old_mask);
	CHECK(fcntl(fd, F_SETFL, O_RDWR | O_NONBLOCK));
	return fd;
}

int inherited_stream_socket(char option, const char *number)
{
	int fd = parse_inherited_fd(number);
	int type;
	socklen_t length = sizeof(type);
	if (fd < 0 || getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) || type != SOCK_STREAM)
		die("-%c: %s is not an open stream socket", option, number);
	CHECK(fcntl(fd, F_SETFL, O_RDWR | O_NONBLOCK));
	return fd;
}
