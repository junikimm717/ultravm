// SPDX-License-Identifier: GPL-2.0-only
// Timing and statistics for -v. Collected in memory and printed when the VM ends.
#pragma once
#include <stdbool.h>
#include <stdint.h>

extern bool verbose; // -v

void trace_start(void);
void trace_mark(const char *label, uint32_t value);
void trace_port_access(uint16_t port);
void trace_mmio_access(void);
void trace_open_statistics(void); // of KVM, about the first vCPU, before that runs
void trace_print(void);
