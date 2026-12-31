// SPDX-License-Identifier: GPL-2.0-only
// Tells people at a terminal how long it took to start their VM.
#pragma once

// Call this right before starting the VM: waiting in line and preparing the image do not count.
void launch_begins(void);

// Call this when the first command runs in it. Prints nothing if stderr is not a terminal, so that
// programs that run fvm do not find this among the messages of the command.
void launch_is_done(void);

// The same for a time that was measured elsewhere, and for something else than one VM.
void show_launch_time(const char *what, double milliseconds);
