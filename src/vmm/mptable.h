// SPDX-License-Identifier: GPL-2.0-only
// Tells the guest which CPUs and interrupts exist, in the format of the Intel MultiProcessor
// Specification.
#pragma once

void mptable_write(void);
