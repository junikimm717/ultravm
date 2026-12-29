// SPDX-License-Identifier: GPL-2.0-only
// The working set: the pages of a snapshot that its copies need when they start. It is only a small
// part, but scattered. A training run (-W) records it, for when the snapshot is not in the host's
// memory.
#pragma once
#include <stdbool.h>

struct training {
	int duration_ms; // 0: this is not a training run
	int pagemap_fd;  // -1 if it is not
};
extern struct training training;

// Has the host read the recorded pages from its disk, unless they are in its memory already.
void working_set_request(void);

// After duration_ms, record which pages this clone has used, and exit.
void training_open(void);
void *training_thread(void *unused);
