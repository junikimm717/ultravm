// SPDX-License-Identifier: GPL-2.0-only
// Snapshots that only contain what has changed since the one that the VM was started from. For the
// rest they refer to older files. Each file is a layer, and layers are numbered from 1, the oldest.
//
// Memory is divided into chunks and disks into blocks. A table says for each in which layer it is.
#pragma once
#include "changes.h"
#include "guest_memory.h"
#include "snapshot.h"

#include <linux/limits.h>
#include <stdbool.h>
#include <stdint.h>

#define MAX_LAYERS 64
#define MAX_LOOSE_PAGES (4ul << 20)
#define NO_LOOSE_PAGE UINT32_MAX // in the list of pages: this place is not used
#define MAX_DISK_BLOCKS (1ul << 20)
#define LAYER_TABLE_OFFSET (5ul << 20)

struct layer_table {
	uint32_t count; // in a file: without that file itself, which does not know its name
	char paths[MAX_LAYERS][PATH_MAX];
	uint8_t chunks[MAX_CHUNKS];           // 0: all zero
	uint8_t disk_blocks[MAX_DISK_BLOCKS]; // of all disks, one after another. 0: as in its file
};
_Static_assert(LAYER_TABLE_OFFSET + sizeof(struct layer_table) <= SNAPSHOT_RAM_OFFSET,
	       "the table of layers does not fit in front of the memory");

struct layers {
	struct layer_table table; // where everything of this VM came from
	int files[MAX_LAYERS];
	uint64_t mapped_blocks;        // of the disks that have been restored so far
	int own_files[MAX_LAYERS + 1]; // those that this VM has written itself, by number; or -1
	int loose_fd;                  // where single pages are loaded from, or -1
};
extern struct layers layers;

// ---- starting from them (layers.c)

// Read the table of the snapshot that is being restored, if it has one, and open its layers.
void layers_open(const char *path);
void layers_close(void);

// Which layer has this chunk, and the file of a layer.
int layer_of_chunk(uint64_t chunk);
int layer_file(int layer);

// Where the disks begin in a file, behind the memory.
uint64_t layers_disks_offset(void);

// Map what older VMs have changed on a disk over its private copy. In the order of the disks.
void layers_map_disk(struct virtio_device *device);

// Once memory is mapped, and before the pages are loaded.
void layers_avoid_huge_pages(void);

// Copy the pages that were saved one by one to where they belong. Any number of threads can call
// this at the same time to share the work.
void layers_load_loose_pages(void);

// ---- saving to snapshot.fd (layers_save.c)

struct saved_changes {
	uint64_t chunks, disk_blocks, loose_pages, pages_in_pause, bytes;
};

// Before entering the sandbox, when the disks have been mapped.
void layers_prepare_saving(void);

// Save most of what has changed while the VM is running. Returns false if there are too many
// layers.
bool layers_save_most(void);

// Put the rest aside. The VM has to stand still, but only for this.
void layers_save_rest(void);

// Write what was put aside, once the VM is running again. `path` is the name of the file, which is
// a layer of this VM from now on. It keeps snapshot.fd.
struct saved_changes layers_finish_saving(const char *path);
