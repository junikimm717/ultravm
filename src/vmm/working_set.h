// SPDX-License-Identifier: GPL-2.0-only
// Clones of a snapshot touch much the same pages when they start, and taking a fault for each of
// them is most of the cost of starting. So a training run (-W) records the pages, and later clones
// get them in bulk.
#pragma once
#include <stdbool.h>

struct training {
	int duration_ms; // 0: this is not a training run
	int pagemap_fd;  // -1 if it is not
};
extern struct training training;

// Read the recorded pages into guest RAM, before the vCPUs exist.
void working_set_load(void);

// Enter them into the CPU's nested page tables, once the vCPUs exist.
void working_set_prefault(void);

// After duration_ms, record which pages this clone has used, and exit.
void training_open(void);
void *training_thread(void *unused);
