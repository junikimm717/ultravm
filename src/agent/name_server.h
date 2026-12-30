// SPDX-License-Identifier: GPL-2.0-only
// Answers programs in the VM that look up names, with addresses that we make up.
#pragma once

// Returns 0 if it worked. To be called before the processes that use the rest are started.
int prepare_names(void);

// Asks the host about every name, see DIRECT_NAMES. Returns when it is gone.
void answer_queries(int socket, int host);

// Writes the name that this address was made up for, or else the address itself. Needs room for
// NAME_MAX_BYTES and a zero.
void find_name(unsigned int address, char *name);
