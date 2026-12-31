// SPDX-License-Identifier: GPL-2.0-only
// The first bytes of a snapshot file. In a header of its own because fvm reads them, too: it has to
// know how much memory a VM may use before it starts one.
#pragma once

#include <stdint.h>

#define MAX_LAYERS 64 // see layers.h
#define SNAPSHOT_MAGIC "fastvm snap 7\n"

struct snapshot_start {
	char magic[16]; // SNAPSHOT_MAGIC, once the file is complete
	char build[48];
	uint64_t layout; // depends on the sizes of the structures in snapshot.h
	uint64_t ram_size;
	uint64_t vcpu_count;
};
