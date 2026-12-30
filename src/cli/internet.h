// SPDX-License-Identifier: GPL-2.0-only
// Connecting to servers on the internet, and to nothing else.
#pragma once

#include <stdint.h>

// To be called once, before the first connection.
void prepare_name_lookups(void);

// Returns the connection, or -1 and sets errno. That is EACCES if the name leads to this computer
// or a private network.
int connect_to_internet(const char *name, uint16_t port);
