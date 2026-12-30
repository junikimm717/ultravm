// SPDX-License-Identifier: GPL-2.0-only
// The working set: the pages of a snapshot that its copies need when they start. It is only a small
// part, but scattered. A training run (-W) records it. Clones then load it in bulk and with several
// threads, before the guest runs. Otherwise the guest would stop at one page after another.
#pragma once
#include <stdbool.h>

struct training {
	int duration_ms; // 0: this is not a training run
	int pagemap_fd;  // -1 if it is not
};
extern struct training training;

// ---- using it (working_set.c)

// Has the host read the recorded pages from its disk, unless they are in its memory already.
void working_set_request(void);

// Make our own copies of the pages that the guest will write to. Any number of threads can call
// this at the same time to share the work. Each returns when there is nothing left to begin.
void working_set_copy(void);

// Map all recorded pages in the VM's page tables, once it has memory and vCPUs. Again for any
// number of threads, but only as many as there are vCPUs have something to do.
void working_set_map(void);

// ---- recording it (training.c)

// Prepare to record, after the RAM was mapped.
void training_prepare(void);

// Record which pages this clone has used until now, and exit.
__attribute__((noreturn)) void training_finish(void);

// Does that after duration_ms, unless the client on the byte channel has left before.
void *training_thread(void *unused);
