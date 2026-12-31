// SPDX-License-Identifier: GPL-2.0-only
// Finds out what a running VM changes in its memory and on its disks, while it goes on (-F).
#define _GNU_SOURCE
#include "changes.h"
#include "snapshot.h"
#include "util.h"
#include "virtio.h"
#include "virtio_blk.h"
#include "vm.h"
#include "working_set.h"

#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

// Bits of an entry in /proc/self/pagemap
#define PAGEMAP_PRESENT (1ull << 63)
#define PAGEMAP_SWAPPED (1ull << 62)
#define PAGEMAP_IS_FILE (1ull << 61)

// The list of free memory: its length, then blocks of 2^order pages
#define FREE_LIST_ORDER_SHIFT 28
#define MAX_FREE_BLOCKS (64u << 10) // more than our driver sends

struct changes changes;

static uint64_t *written_by_devices;
static uint64_t *log_of_kvm;

static uint64_t page_count(void)
{
	return guest_memory.size / PAGE_SIZE;
}

static size_t set_size(void)
{
	return ram_chunk_count() * PAGES_PER_CHUNK / 64 * sizeof(uint64_t);
}

static void add_pages(uint64_t *set, uint64_t first, uint64_t end)
{
	while (first < end) {
		uint64_t count = 64 - first % 64;
		if (count > end - first)
			count = end - first;
		uint64_t bits = (count == 64 ? ~0ull : (1ull << count) - 1) << first % 64;
		if ((__atomic_load_n(&set[first / 64], __ATOMIC_RELAXED) & bits) != bits)
			__atomic_fetch_or(&set[first / 64], bits, __ATOMIC_RELAXED);
		first += count;
	}
}

void changes_prepare(uint64_t block_count)
{
	training.pagemap_fd = CHECK(open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC));
	changes.pages = allocate_zeroed(set_size());
	changes.free_pages = allocate_zeroed(set_size());
	written_by_devices = allocate_zeroed(set_size());
	log_of_kvm = allocate_zeroed(set_size());
	changes.block_count = block_count;
	changes.blocks = allocate_zeroed(block_count + 1);
	changes.all_blocks = allocate_zeroed(block_count + 1);
}

static void collect_disks(void)
{
	uint64_t first = 0;
	for (int i = 0; i < devices.count; i++) {
		struct virtio_device *device = &devices.list[i];
		if (device->type != VIRTIO_ID_BLOCK)
			continue;
		uint64_t count = virtio_blk_block_count(device);
		uint8_t *new = device->disk.new_blocks, *next = new;
		while ((next = memchr(next, 1, new + count - next))) {
			*next = 0;
			changes.blocks[first + (next - new)] = 1;
			changes.all_blocks[first + (next - new)] = 1;
		}
		first += count;
	}
}

static void collect_set(uint64_t *set)
{
	for (uint64_t i = 0; i < set_size() / sizeof(*set); i++) {
		if (!set[i])
			continue;
		changes.pages[i] |= set[i];
		set[i] = 0;
	}
}

void changes_collect(bool is_frozen)
{
	guest_memory_take_log(log_of_kvm);
	collect_set(log_of_kvm);
	// With all locks, no device is between telling us about a write and doing it
	for (int i = 0; i < devices.count && !is_frozen; i++)
		pthread_mutex_lock(&devices.list[i].lock);
	collect_set(written_by_devices);
	collect_disks();
	for (int i = 0; i < devices.count && !is_frozen; i++)
		pthread_mutex_unlock(&devices.list[i].lock);
}

// Pages that do not belong to a file are copies that the VM has made to write to them.
static void find_private_pages(void)
{
	static uint64_t entries[PAGES_PER_CHUNK];
	uint64_t first_entry = (uintptr_t)guest_memory.base / PAGE_SIZE;
	for (uint64_t page = 0; page < page_count(); page += PAGES_PER_CHUNK) {
		if (pread(training.pagemap_fd, entries, sizeof(entries),
			  (first_entry + page) * sizeof(entries[0])) != sizeof(entries))
			die_errno("cannot find out which memory has changed");
		for (uint64_t i = 0; i < PAGES_PER_CHUNK && page + i < page_count(); i++)
			if (entries[i] & (PAGEMAP_PRESENT | PAGEMAP_SWAPPED) &&
			    !(entries[i] & PAGEMAP_IS_FILE))
				changes.pages[(page + i) / 64] |= 1ull << (page + i) % 64;
	}
}

void changes_start_recording(void)
{
	__atomic_store_n(&changes.is_recording, true, __ATOMIC_SEQ_CST);
	guest_memory_start_log();
	memset(changes.pages, 0, set_size());
	find_private_pages();
	changes_collect(false);
	memcpy(changes.blocks, changes.all_blocks, changes.block_count);
}

void changes_stop_recording(void)
{
	__atomic_store_n(&changes.is_recording, false, __ATOMIC_SEQ_CST);
	guest_memory_stop_log();
}

void changes_read_free_pages(uint32_t page_of_list)
{
	const uint64_t address = (uint64_t)page_of_list * PAGE_SIZE;
	const uint32_t *list = guest_pointer(address, sizeof(*list));
	memset(changes.free_pages, 0, set_size());
	uint32_t count = list ? __atomic_load_n(&list[0], __ATOMIC_RELAXED) : 0;
	if (count > MAX_FREE_BLOCKS)
		count = MAX_FREE_BLOCKS;
	list = guest_pointer(address, (1 + (uint64_t)count) * sizeof(*list));
	for (uint32_t i = 0; list && i < count; i++) {
		uint32_t entry = __atomic_load_n(&list[1 + i], __ATOMIC_RELAXED);
		uint64_t page = entry & ((1u << FREE_LIST_ORDER_SHIFT) - 1);
		uint64_t length = PAGE_SIZE << (entry >> FREE_LIST_ORDER_SHIFT);
		const uint8_t *block = guest_pointer(page * PAGE_SIZE, length);
		if (!block)
			continue;
		uint64_t first = (block - guest_memory.base) / PAGE_SIZE;
		add_pages(changes.free_pages, first, first + length / PAGE_SIZE);
	}
}

void changes_note_memory(const void *memory, uint64_t length)
{
	if (!__atomic_load_n(&changes.is_recording, __ATOMIC_SEQ_CST) || !length)
		return;
	uint64_t offset = (const uint8_t *)memory - guest_memory.base;
	add_pages(written_by_devices, offset / PAGE_SIZE, (offset + length - 1) / PAGE_SIZE + 1);
}
