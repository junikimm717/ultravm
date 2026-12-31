// SPDX-License-Identifier: GPL-2.0-only
// The first bytes of a snapshot file. In a header of its own because fvm reads them, too: it has to
// know how much memory a VM may use before it starts one.
#pragma once

#include <stdint.h>

#define SNAPSHOT_MAGIC "fastvm snap 6\n"

struct snapshot_start {
	char magic[16]; // SNAPSHOT_MAGIC, once the file is complete
	char build[48];
	uint64_t layout; // depends on the sizes of the structures in snapshot.h
	uint64_t ram_size;
};
