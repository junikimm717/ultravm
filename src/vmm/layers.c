// SPDX-License-Identifier: GPL-2.0-only
// Finds, saves and loads what a VM has changed in its memory and on its disks.
#define _GNU_SOURCE
#include "layers.h"
#include "changes.h"
#include "util.h"
#include "virtio.h"
#include "virtio_blk.h"

#include <fcntl.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

#define SECTOR_SIZE 512
#define LOOSE_BATCH 64 // pages that a thread loads at once

struct layers layers = {.loose_fd = -1};

static struct {
	uint32_t *pages; // their numbers
	uint64_t count;
	atomic_ulong next; // the first that no thread has begun to load
} loose;

static uint64_t disk_size(const struct virtio_device *device)
{
	return device->disk.sectors * SECTOR_SIZE;
}

uint64_t layers_disks_offset(void)
{
	return SNAPSHOT_RAM_OFFSET + ram_chunk_count() * HUGE_PAGE_SIZE;
}

static void read_part(void *target, size_t size, size_t offset)
{
	if (pread(snapshot.fd, target, size, LAYER_TABLE_OFFSET + offset) != (ssize_t)size)
		die("the snapshot is incomplete");
}

static void read_table(void)
{
	struct layer_table *table = &layers.table;
	read_part(&table->count, sizeof(table->count), 0);
	if (table->count >= MAX_LAYERS)
		die("the snapshot is damaged");
	read_part(table->paths, table->count * sizeof(table->paths[0]),
		  offsetof(struct layer_table, paths));
	read_part(table->chunks, snapshot.header->start.ram_size / HUGE_PAGE_SIZE + 1,
		  offsetof(struct layer_table, chunks));
	read_part(table->disk_blocks, snapshot.header->disk_block_count,
		  offsetof(struct layer_table, disk_blocks));
}

static void read_loose_page_list(void)
{
	uint64_t count = snapshot.header->loose_page_count;
	size_t size = count * sizeof(*loose.pages);
	uint64_t offset = snapshot.header->loose_offset + count * PAGE_SIZE;
	if (count > MAX_LOOSE_PAGES)
		die("the snapshot is damaged");
	loose.pages = allocate_zeroed(size + 1);
	if (pread(snapshot.fd, loose.pages, size, offset) != (ssize_t)size)
		die("the snapshot is incomplete");
	layers.loose_fd = CHECK(dup(layers.files[layers.table.count - 1]));
	loose.count = count;
}

void layers_open(const char *path)
{
	struct layer_table *table = &layers.table;
	if (snapshot.header->has_layers)
		read_table();
	if (!realpath(path, table->paths[table->count++]))
		die_errno("snapshot %s", path);
	for (uint32_t i = 0; i < table->count; i++) {
		layers.files[i] = open(table->paths[i], O_RDONLY | O_CLOEXEC);
		if (layers.files[i] < 0)
			die_errno("the snapshot needs %s", table->paths[i]);
	}
	if (snapshot.header->has_layers)
		read_loose_page_list();
}

void layers_close(void)
{
	for (uint32_t i = 0; i < layers.table.count; i++)
		close(layers.files[i]);
}

int layer_of_chunk(uint64_t chunk)
{
	return snapshot.header->has_layers ? layers.table.chunks[chunk] : snapshot_has_chunk(chunk);
}

int layer_file(int layer)
{
	if (layer < 1 || (uint32_t)layer > layers.table.count)
		die("the snapshot is damaged");
	return layers.files[layer - 1];
}

void layers_map_disk(struct virtio_device *device)
{
	const uint64_t count = virtio_blk_block_count(device);
	const uint64_t first_block = layers.mapped_blocks;
	layers.mapped_blocks += count;
	if (!snapshot.header->has_layers)
		return;
	const uint8_t *sources = &layers.table.disk_blocks[first_block];
	for (uint64_t first = 0, end; first < count; first = end) {
		for (end = first + 1; end < count && sources[end] == sources[first]; end++)
			;
		if (!sources[first])
			continue;
		uint64_t offset = first * DISK_BLOCK_SIZE;
		uint64_t size = (end - first) * DISK_BLOCK_SIZE;
		if (offset + size > disk_size(device))
			size = disk_size(device) - offset;
		if (mmap(device->disk.private_copy + offset, size, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_FIXED | MAP_NORESERVE, layer_file(sources[first]),
			 layers_disks_offset() + first_block * DISK_BLOCK_SIZE + offset) ==
		    MAP_FAILED)
			die_errno("cannot map the changes on a disk");
	}
}

// ---- single pages

// A few pages in a chunk that is empty otherwise must not each cost the host a huge page.
void layers_avoid_huge_pages(void)
{
	uint64_t last_chunk = UINT64_MAX;
	for (uint64_t i = 0; i < loose.count; i++) {
		uint64_t chunk = loose.pages[i] / PAGES_PER_CHUNK;
		if (loose.pages[i] == NO_LOOSE_PAGE || chunk == last_chunk ||
		    chunk >= ram_chunk_count() || layers.table.chunks[chunk])
			continue;
		madvise(guest_memory.base + chunk * HUGE_PAGE_SIZE, HUGE_PAGE_SIZE,
			MADV_NOHUGEPAGE);
		last_chunk = chunk;
	}
}

static void load_loose_pages(uint64_t first, uint64_t count)
{
	static _Thread_local uint8_t unused[PAGE_SIZE];
	struct iovec targets[LOOSE_BATCH];
	for (uint64_t i = 0; i < count; i++) {
		uint64_t page = loose.pages[first + i];
		void *target = guest_memory.base + page * PAGE_SIZE;
		if (page == NO_LOOSE_PAGE)
			target = unused;
		else if (page >= guest_memory.size / PAGE_SIZE)
			die("the snapshot is damaged");
		targets[i] = (struct iovec){target, PAGE_SIZE};
	}
	if (preadv(layers.loose_fd, targets, count,
		   snapshot.header->loose_offset + first * PAGE_SIZE) !=
	    (ssize_t)(count * PAGE_SIZE))
		die("the snapshot is incomplete");
}

void layers_load_loose_pages(void)
{
	uint64_t first;
	while ((first = atomic_fetch_add(&loose.next, LOOSE_BATCH)) < loose.count) {
		uint64_t left = loose.count - first;
		load_loose_pages(first, left < LOOSE_BATCH ? left : LOOSE_BATCH);
	}
}
