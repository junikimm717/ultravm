// SPDX-License-Identifier: GPL-2.0-only
// Snapshots that only contain what has changed since the one that the VM was started from. For the
// rest they refer to older files. Each file is a layer, and layers are numbered from 1, the oldest.
//
// Memory is divided into chunks and disks into blocks. A table says for each in which layer it is.
//
// The guest may have taken over the fastvm that writes a layer, and wants to get at more through
// those that start from it. So a layer does not say which files it needs. Whoever starts us has to
// know that, and names them with -L. And a VM only keeps read access to the layers it has written,
// because others use their memory from then on.
#pragma once
#include "changes.h"
#include "guest_memory.h"
#include "snapshot.h"

#include <linux/limits.h>
#include <stdbool.h>
#include <stdint.h>

#define MAX_LOOSE_PAGES (4ul << 20)
#define NO_LOOSE_PAGE UINT32_MAX // in the list of pages: this place is not used
#define MAX_DISK_BLOCKS (2ul << 20)
#define LAYER_TABLE_OFFSET (5ul << 20)

struct layer_table {
	uint32_t count; // in a file: without that file itself
	struct file_identity identities[MAX_LAYERS];
	uint8_t chunks[MAX_CHUNKS];           // 0: all zero
	uint8_t disk_blocks[MAX_DISK_BLOCKS]; // of all disks, one after another. 0: as in its file
};
_Static_assert(LAYER_TABLE_OFFSET + sizeof(struct layer_table) <= SNAPSHOT_RAM_OFFSET,
	       "the table of layers does not fit in front of the memory");

struct layers {
	struct layer_table table; // where everything of this VM came from
	char names[MAX_LAYERS][PATH_MAX];
	int files[MAX_LAYERS];
	uint64_t mapped_blocks;        // of the disks that have been restored so far
	int own_files[MAX_LAYERS + 1]; // those that this VM has written itself, by number; or -1
	int loose_fd;                  // where single pages are loaded from, or -1
};
extern struct layers layers;

// ---- starting from them (layers.c)

// Read the table of the snapshot that is being restored, if it has one, and open its layers. `path`
// is that of the snapshot. Exits if the others do not fit.
void layers_open(const char *path, char *const *older, uint32_t older_count);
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

// Before entering the sandbox, when the disks have been mapped. Returns false if this VM is too
// big.
bool layers_prepare_saving(void);

// More than any layer of this VM needs.
uint64_t layers_biggest_file(void);

// Save most of what has changed while the VM is running. All of these note errors in
// snapshot.write_error.
void layers_save_most(void);

// Put the rest aside. The VM has to stand still, but only for this.
void layers_save_rest(void);

// Write what was put aside, once the VM is running again.
struct saved_changes layers_finish_saving(void);

// The new file is complete, and a layer of this VM from now on. Takes over the file, which has to
// be open only for reading.
void layers_adopt(const char *name, int fd);
