// SPDX-License-Identifier: GPL-2.0-only
// The virtual CPUs: creating them, their state at power-on, and the loop that runs them.
#pragma once
#include <stdint.h>

// Bind vCPU n to the host's CPU first_host_cpu + n, unless that is negative. The calling thread
// must be the one that will run vCPU 0, and is moved right away.
void vcpu_pin_to_host(int first_host_cpu);

// Create a vCPU without configuring it.
void vcpu_open(int id);

// Create all vCPUs for a cold boot. The first one will start at `entry` in 64-bit mode.
void vcpu_create_all(uint64_t entry);

void *vcpu_thread(void *id);
__attribute__((noreturn)) void vcpu_run(int id);

// Stop all vCPUs but this one, until they are allowed to continue.
void vcpu_prepare_stopping(void);
void vcpu_stop_others(int id);
void vcpu_continue_others(void);
