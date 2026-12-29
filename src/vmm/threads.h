// SPDX-License-Identifier: GPL-2.0-only
// Starts all helper threads together, so that it is known when the sandbox can be completed.
#pragma once
#include <pthread.h>

// Remember a thread to start. `handle` may be null; otherwise it is filled in by
// threads_start_all().
void threads_add(void *(*function)(void *), void *argument, pthread_t *handle);

// Start them. Returns once all of them are up, but they do not run their function yet.
void threads_start_all(void);

// Let them run their function, now that the sandbox is complete.
void threads_release(void);
