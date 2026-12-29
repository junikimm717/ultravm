// SPDX-License-Identifier: GPL-2.0-only
// The first disk can grow while the VM runs, if the VM writes to a file (-d FILE,rw or -d FILE).
// Our kernel patch asks for it when the file system in the VM is full.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Up to which size (-g). 0: it cannot grow.
extern uint64_t disk_growth_limit;

bool disk_growth_is_possible(void);

// By how many MiB it could grow now, without taking the last space from others on this computer.
uint32_t disk_growth_available(void);

// Grow by up to this many MiB, and tell the guest.
void disk_grow(uint32_t mib);
