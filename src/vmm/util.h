// SPDX-License-Identifier: GPL-2.0-only
// Error reporting, time, and small file helpers used everywhere.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ARRAY_SIZE(array) (sizeof(array) / sizeof(*(array)))

uint64_t monotonic_ns(void);

// Print a message and end the process. die_errno() adds what errno says.
__attribute__((noreturn, format(printf, 1, 2))) void die(const char *format, ...);
__attribute__((noreturn, format(printf, 1, 2))) void die_errno(const char *format, ...);

// For calls that only fail when something is badly wrong: evaluates to the result, or dies.
#define CHECK(call)                                                                                \
	({                                                                                         \
		long result_ = (long)(call);                                                       \
		if (result_ < 0)                                                                   \
			die_errno("%s:%d: %s", __FILE__, __LINE__, #call);                         \
		result_;                                                                           \
	})

// Zero-filled memory that only takes up space once it is written to.
void *allocate_zeroed(size_t size);

// Read the start of a small file into a zero-terminated buffer.
bool read_small_file(const char *path, char *buffer, size_t size);

// Parse the number of an open file descriptor and make it close-on-exec. Returns -1 on error.
int parse_inherited_fd(const char *text);

// Create a Unix stream socket and fill in the address for `path`.
struct sockaddr_un;
int unix_socket(const char *path, struct sockaddr_un *address);

// Both return a non-blocking stream socket. The first one creates it, for clients to connect to.
int listen_on(const char *path);
int inherited_stream_socket(char option, const char *number);
