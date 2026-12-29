// SPDX-License-Identifier: GPL-2.0-only
// Sampling profiler for the guest kernel (-P): regularly records the call chain of vCPU 0.
#pragma once
#include <stdbool.h>
#include <stdio.h>

struct profiler {
	int interval_us; // 0: off
	FILE *output;
};
extern struct profiler profiler;

void profiler_open(int interval_us, const char *path);
void profiler_start(void);
void profiler_take_sample(void); // on the thread of vCPU 0
void profiler_write(void);
