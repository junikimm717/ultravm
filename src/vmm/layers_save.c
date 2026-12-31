// SPDX-License-Identifier: GPL-2.0-only
// Saves what a running VM has changed as a new layer, and stops it only for a moment.
//
// A chunk with many changes is saved as a whole. The few changes of other chunks are "loose pages",
// which are saved one after another, and which copies of the VM load on top. All this happens while
// the VM is running. When it stands still, only what has changed meanwhile is copied, again as
// loose pages, and written to the file later.
#include "layers.h"
#include "util.h"
#include "virtio_blk.h"

#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define MAX_LOOSE_PAGES_IN_CHUNK 64
#define MAX_ROUNDS 4
#define FEW_PAGES 64
#define BUFFER_SIZE (64ul << 20)
#define MAX_PARKED 4096

struct parked {
	uint64_t offset, size;
};

static struct {
	struct layer_table table; // for the file that is being written, whose number is count + 1
	struct saved_changes saved;
	uint32_t *loose_pages; // the numbers of the pages, in the order of the file
	uint32_t *places;      // for each page: 1 + its index there, or 0
	uint64_t loose_count, loose_offset;
	// What has been copied, but not written
	uint8_t *buffer;
	uint64_t buffer_used;
	struct parked parked[MAX_PARKED];
	int parked_count;
} saving;

bool layers_prepare_saving(void)
{
	const uint64_t page_count = guest_memory.size / PAGE_SIZE;
	if (layers.mapped_blocks > MAX_DISK_BLOCKS)
		return false;
	if (!snapshot.header->has_layers)
		for (uint64_t chunk = 0; chunk < ram_chunk_count(); chunk++)
			layers.table.chunks[chunk] = snapshot_has_chunk(chunk);
	changes_prepare(layers.mapped_blocks);
	for (unsigned i = 0; i < ARRAY_SIZE(layers.own_files); i++)
		layers.own_files[i] = -1;
	saving.buffer = allocate_zeroed(BUFFER_SIZE);
	madvise(saving.buffer, BUFFER_SIZE, MADV_HUGEPAGE);
	saving.loose_pages = allocate_zeroed(MAX_LOOSE_PAGES * sizeof(uint32_t));
	saving.places = allocate_zeroed(page_count * sizeof(uint32_t));
	return true;
}

uint64_t layers_biggest_file(void)
{
	const uint64_t pages = guest_memory.size / PAGE_SIZE;
	return layers_disks_offset() + layers.mapped_blocks * DISK_BLOCK_SIZE +
	       2 * pages * (PAGE_SIZE + sizeof(uint32_t)); // a loose page can move once
}

static uint64_t count_bits(const uint64_t *set, const uint64_t *without, uint64_t chunk)
{
	uint64_t count = 0;
	for (uint64_t i = chunk * PAGES_PER_CHUNK / 64; i < (chunk + 1) * PAGES_PER_CHUNK / 64; i++)
		count += __builtin_popcountll((set ? set[i] : ~0ull) & ~without[i]);
	return count;
}

static bool must_be_saved(uint64_t page, bool is_first_time)
{
	if (page >= guest_memory.size / PAGE_SIZE || page_is_in(changes.free_pages, page))
		return false;
	return !is_first_time || !snapshot_page_is_zero(guest_memory.base + page * PAGE_SIZE);
}

// What is not written reads as zeros. But the second time, there may be something else in the file.
static void save_chunk(uint64_t chunk, bool is_first_time)
{
	uint64_t page = chunk * PAGES_PER_CHUNK, chunk_end = page + PAGES_PER_CHUNK;
	while (page < chunk_end) {
		uint64_t end = page;
		while (end < chunk_end && must_be_saved(end, is_first_time))
			end++;
		if (end > page) {
			snapshot_write(guest_memory.base + page * PAGE_SIZE,
				       (end - page) * PAGE_SIZE,
				       SNAPSHOT_RAM_OFFSET + page * PAGE_SIZE);
			saving.saved.bytes += (end - page) * PAGE_SIZE;
		}
		page = end + 1;
	}
}

// Free pages are not saved, but may be in use again until the VM stands still. So they stay on the
// list, and are looked at again then.
static void keep_only_free_pages(uint64_t chunk)
{
	for (uint64_t i = chunk * PAGES_PER_CHUNK / 64; i < (chunk + 1) * PAGES_PER_CHUNK / 64; i++)
		changes.pages[i] &= changes.free_pages[i];
}

static void forget_loose_page(uint64_t page)
{
	if (saving.places[page])
		saving.loose_pages[saving.places[page] - 1] = NO_LOOSE_PAGE;
	saving.places[page] = 0;
}

// What this VM has saved before is in a file, and usually still in memory there. Reading it is
// faster than writing it again.
static void drop_unchanged_pages(uint64_t chunk)
{
	static uint8_t saved[HUGE_PAGE_SIZE / 16];
	const int fd = layers.own_files[saving.table.chunks[chunk]];
	if (fd < 0)
		return;
	for (uint64_t offset = 0; offset < HUGE_PAGE_SIZE; offset += sizeof(saved)) {
		uint64_t start = chunk * HUGE_PAGE_SIZE + offset;
		if (pread(fd, saved, sizeof(saved), SNAPSHOT_RAM_OFFSET + start) != sizeof(saved))
			return;
		for (uint64_t i = 0; i < sizeof(saved); i += PAGE_SIZE) {
			uint64_t page = (start + i) / PAGE_SIZE;
			if (page_is_in(changes.pages, page) &&
			    !memcmp(saved + i, guest_memory.base + start + i, PAGE_SIZE))
				changes.pages[page / 64] &= ~(1ull << page % 64);
		}
	}
}

static void drop_all_unchanged_pages(void)
{
	for (uint64_t chunk = 0; chunk < ram_chunk_count(); chunk++)
		if (count_bits(changes.pages, changes.free_pages, chunk))
			drop_unchanged_pages(chunk);
}

static void save_chunks(void)
{
	const uint8_t new_layer = saving.table.count + 1;
	for (uint64_t chunk = 0; chunk < ram_chunk_count(); chunk++) {
		if (!count_bits(NULL, changes.free_pages, chunk)) {
			saving.table.chunks[chunk] = 0;
			continue;
		}
		if (count_bits(changes.pages, changes.free_pages, chunk) <=
		    MAX_LOOSE_PAGES_IN_CHUNK)
			continue;
		for (uint64_t i = 0; i < PAGES_PER_CHUNK; i++)
			forget_loose_page(chunk * PAGES_PER_CHUNK + i);
		keep_only_free_pages(chunk);
		bool is_first_time = saving.table.chunks[chunk] != new_layer;
		save_chunk(chunk, is_first_time);
		saving.saved.chunks += is_first_time;
		saving.table.chunks[chunk] = new_layer;
	}
}

static void write_or_park(const void *data, uint64_t size, uint64_t offset, bool is_frozen)
{
	saving.saved.bytes += size;
	if (!is_frozen || saving.parked_count == MAX_PARKED ||
	    size > BUFFER_SIZE - saving.buffer_used) {
		snapshot_write(data, size, offset);
		return;
	}
	memcpy(saving.buffer + saving.buffer_used, data, size);
	saving.buffer_used += size;
	struct parked *last = &saving.parked[saving.parked_count - 1];
	if (saving.parked_count && last->offset + last->size == offset)
		last->size += size;
	else
		saving.parked[saving.parked_count++] = (struct parked){offset, size};
}

static void save_disk(const struct virtio_device *device, uint64_t first_block, bool is_frozen)
{
	const uint64_t disk_size = device->disk.sectors * 512;
	uint8_t *blocks = &changes.blocks[first_block], *next = blocks;
	while ((next = memchr(next, 1, blocks + virtio_blk_block_count(device) - next))) {
		uint64_t number = next - changes.blocks, offset = (next - blocks) * DISK_BLOCK_SIZE;
		*next = 0;
		uint64_t size = DISK_BLOCK_SIZE;
		if (offset + size > disk_size)
			size = disk_size - offset;
		write_or_park(device->disk.private_copy + offset, size,
			      layers_disks_offset() + number * DISK_BLOCK_SIZE, is_frozen);
		saving.table.disk_blocks[number] = saving.table.count + 1;
		saving.saved.disk_blocks++;
	}
}

static void save_disks(bool is_frozen)
{
	uint64_t first_block = 0;
	for (int i = 0; i < devices.count; i++) {
		if (devices.list[i].type != VIRTIO_ID_BLOCK)
			continue;
		save_disk(&devices.list[i], first_block, is_frozen);
		first_block += virtio_blk_block_count(&devices.list[i]);
	}
}

static uint64_t count_all_pages_to_save(void)
{
	uint64_t count = 0;
	for (uint64_t chunk = 0; chunk < ram_chunk_count(); chunk++)
		count += count_bits(changes.pages, changes.free_pages, chunk);
	return count;
}

static void save_loose_page(uint64_t page, bool is_frozen)
{
	if (!saving.places[page]) {
		if (saving.loose_count == MAX_LOOSE_PAGES) {
			snapshot.write_error = EFBIG;
			return;
		}
		saving.loose_pages[saving.loose_count++] = page;
		saving.places[page] = saving.loose_count;
	}
	write_or_park(guest_memory.base + page * PAGE_SIZE, PAGE_SIZE,
		      saving.loose_offset + (saving.places[page] - 1) * PAGE_SIZE, is_frozen);
}

static void save_loose_pages(bool is_frozen)
{
	for (uint64_t i = 0; i < guest_memory.size / PAGE_SIZE / 64; i++) {
		uint64_t left = changes.pages[i] & ~changes.free_pages[i];
		changes.pages[i] &= changes.free_pages[i];
		for (; left; left &= left - 1)
			save_loose_page(i * 64 + __builtin_ctzll(left), is_frozen);
	}
}

// Based on the first layer alone. So a VM can be saved any number of times, although each time adds
// a layer: now and then, one takes the place of all others.
//
// The chunks have to be saved as a whole. For the next layer, we only find those loose pages again
// that this VM has changed itself, and it may only ever have read some of these.
static void leave_out_layers(void)
{
	const uint8_t new_layer = 2;
	saving.table.count = 1;
	for (uint64_t chunk = 0; chunk < ram_chunk_count(); chunk++) {
		if (saving.table.chunks[chunk] <= 1)
			continue;
		keep_only_free_pages(chunk);
		save_chunk(chunk, true);
		saving.table.chunks[chunk] = new_layer;
	}
	for (uint64_t block = 0; block < changes.block_count; block++) {
		if (saving.table.disk_blocks[block] <= 1)
			continue;
		saving.table.disk_blocks[block] = 0;
		changes.blocks[block] = 1;
	}
}

static void begin(void)
{
	memcpy(&saving.table, &layers.table, sizeof(saving.table));
	memset(&saving.saved, 0, sizeof(saving.saved));
	for (uint64_t i = 0; i < saving.loose_count; i++)
		if (saving.loose_pages[i] != NO_LOOSE_PAGE)
			saving.places[saving.loose_pages[i]] = 0;
	saving.loose_count = saving.buffer_used = saving.parked_count = 0;
	memset(saving.buffer, 0, HUGE_PAGE_SIZE); // so that it exists when the VM stands still
	saving.loose_offset = layers_disks_offset() + changes.block_count * DISK_BLOCK_SIZE;
	snapshot.write_error = 0;
	if (saving.table.count == MAX_LAYERS)
		leave_out_layers();
}

void layers_save_most(void)
{
	begin();
	changes_collect(false);
	if (saving.table.count == layers.table.count)
		drop_all_unchanged_pages();
	for (int round = 0; round < MAX_ROUNDS; round++) {
		uint64_t before = count_all_pages_to_save();
		save_chunks();
		save_loose_pages(false);
		save_disks(false);
		changes_collect(false);
		uint64_t left = count_all_pages_to_save();
		if (left <= FEW_PAGES || left > before / 2)
			break;
	}
}

void layers_save_rest(void)
{
	changes_collect(true);
	save_disks(true);
	save_loose_pages(true);
}

static void write_parked(void)
{
	const uint8_t *position = saving.buffer;
	for (int i = 0; i < saving.parked_count; i++) {
		snapshot_write(position, saving.parked[i].size, saving.parked[i].offset);
		position += saving.parked[i].size;
	}
	madvise(saving.buffer, BUFFER_SIZE, MADV_DONTNEED);
}

static void write_tables(void)
{
	struct snapshot_header *header = snapshot.header;
	const uint64_t end = saving.loose_offset + saving.loose_count * PAGE_SIZE;
	header->loose_offset = saving.loose_offset;
	header->loose_page_count = saving.loose_count;
	header->has_layers = true;
	header->disk_block_count = changes.block_count;
	if (ftruncate(snapshot.fd, end) && !snapshot.write_error)
		snapshot.write_error = errno;
	snapshot_write(saving.loose_pages, saving.loose_count * sizeof(*saving.loose_pages), end);
	snapshot_write(&saving.table, sizeof(saving.table), LAYER_TABLE_OFFSET);
	snapshot_write_header();
}

struct saved_changes layers_finish_saving(void)
{
	saving.saved.pages_in_pause = saving.buffer_used / PAGE_SIZE;
	saving.saved.loose_pages = saving.loose_count;
	write_parked();
	write_tables();
	return saving.saved;
}

void layers_adopt(const char *name, int fd)
{
	const uint32_t number = saving.table.count++; // counts from 0
	if (saving.table.count <= layers.table.count) // older ones were left out
		for (unsigned i = 0; i < ARRAY_SIZE(layers.own_files); i++) {
			if (layers.own_files[i] >= 0)
				close(layers.own_files[i]);
			layers.own_files[i] = -1;
		}
	saving.table.identities[number] = identity_of_file(fd);
	memcpy(&layers.table, &saving.table, sizeof(layers.table));
	strncpy(layers.names[number], name, PATH_MAX - 1);
	layers.own_files[layers.table.count] = fd;
	memset(changes.all_blocks, 0, changes.block_count);
}
