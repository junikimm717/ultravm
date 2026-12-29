// SPDX-License-Identifier: GPL-2.0-only
// Ending the programs in a VM whose disk is kept.
#pragma once

// Asks all programs to end, kills those that do not, and writes everything to the disk. The agent
// itself goes on running. Returns an exit status.
int shut_down(void);
