// SPDX-License-Identifier: GPL-2.0-only
// Lets the host save a running VM, which goes on afterwards (-F).
//
// Whoever connects to the socket sends the name of a new file together with the file, opened twice:
// for writing, and for reading. After the answer "ready" the guest may ask for a snapshot, once:
//
//   the guest sends a list of its free memory     WANTED  -> WORKING
//   this thread saves most of what has changed    WORKING -> READY
//   the guest sends the list again, and stops     READY   -> STOPPED
//   its last vCPU puts the rest aside             STOPPED -> SAVED, and the VM goes on
//   this thread writes the rest to the file, closes the one for writing, and answers
//
// The answer is "failed N" with an error number, and the VM is as before. Or it is a line that
// begins with "saved", and then the names of all layers that belong together, the oldest first.
// The new one is the last, and the VM itself needs them as well from now on.
#pragma once
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

// The guest reads these numbers.
enum fork_state { FORK_IDLE, FORK_WANTED, FORK_WORKING, FORK_READY, FORK_STOPPED, FORK_SAVED };

struct pause_times {
	uint64_t freeze_us, state_us, copy_us;
};

struct fork_control {
	int listen_fd; // -1: not possible for this VM
	int wake_fd;   // tells the thread that a vCPU has changed the state
	atomic_int state;
	struct pause_times pause;
	pthread_mutex_t lock; // for changes of the state
};
extern struct fork_control fork_control;

// Before entering the sandbox. `socket` is the number of a file descriptor.
void fork_control_prepare(const char *socket);

// If it is not possible after all. Clients then cannot connect.
void fork_control_refuse(void);
void *fork_control_thread(void *unused);

// ---- for the vCPUs

void fork_control_take_free_list(uint32_t page);

// Whether the rest is to be saved now. If so, the other function has to be called afterwards.
bool fork_control_begin_rest(void);
void fork_control_end_rest(struct pause_times pause);
