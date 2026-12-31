// SPDX-License-Identifier: GPL-2.0-only
// Places for VMs: with limits set, each VM takes one before it starts, and waits if none is free.
#pragma once

// Fills in file descriptors. Each place is taken until every copy of its descriptor is closed, so
// the VM has to have one. They are -1 if there are no limits.
//
// Waits in line for this many seconds, 0 for as long as it takes. Then exits with EXIT_NO_PLACE.
void take_places(int *places, int count, long memory_mib, double patience);

// Prints the limits, and how much of them is taken.
void show_places(void);
