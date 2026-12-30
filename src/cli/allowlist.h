// SPDX-License-Identifier: GPL-2.0-only
// The servers on the internet that a VM may reach.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_ALLOWED 256
#define MAX_PORTS_OF_LIST 16

// Each entry is NAME or NAME:PORT, where NAME may start with "*." for everything below it.
struct allowlist {
	const char *entries[MAX_ALLOWED];
	int count;
};

// Exits with a message if it makes no sense.
void allow_server(struct allowlist *list, const char *entry);

// Whether a VM could mean a server on the internet by this. It may contain anything.
bool is_server_name(const char *name);

bool allows_name(const struct allowlist *list, const char *name); // on some port
bool allows_server(const struct allowlist *list, const char *name, uint16_t port);

// Writes all ports that the VM may be able to use, and some that programs often try, so that we
// can say what was blocked. Returns how many.
int ports_of_list(const struct allowlist *list, uint16_t ports[MAX_PORTS_OF_LIST]);
