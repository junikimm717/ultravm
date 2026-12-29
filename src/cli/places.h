// SPDX-License-Identifier: GPL-2.0-only
// Places for VMs: with limits set, each VM takes one before it starts, and waits if none is free.
#pragma once

// Returns a file descriptor. The place is taken until every copy of it is closed, so the VM has to
// have one. Returns -1 if there are no limits.
//
// Waits in line for this many seconds, 0 for as long as it takes. Then exits with EXIT_NO_PLACE.
int take_place(long memory_mib, double patience);

// Prints the limits, and how much of them is taken.
void show_places(void);
