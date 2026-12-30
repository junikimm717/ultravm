// SPDX-License-Identifier: GPL-2.0-only
// Starts all helper threads together, so that it is known when the sandbox can be completed. Until
// then, they load memory.
#pragma once
#include <pthread.h>

// Remember a thread to start. `handle` may be null; otherwise it is filled in by
// threads_start_all().
void threads_add(void *(*function)(void *), void *argument, pthread_t *handle);

// Start them. They do not run their function yet, but begin to load the memory of a clone, while
// the caller creates the rest of the VM.
void threads_start_all(void);

// Load the rest of the memory together with them. The VM must be complete, but not run yet. Returns
// once all threads are ready for the sandbox to be completed.
void threads_load_memory(void);

// Let them run their function, now that the sandbox is complete.
void threads_release(void);
