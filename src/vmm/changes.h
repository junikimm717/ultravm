// SPDX-License-Identifier: GPL-2.0-only
// Finds out what a running VM changes in its memory and on its disks, while it goes on (-F).
//
// Memory is written to by the guest, which KVM records, and by our devices, which tell us. The
// disks are private copies, and also tell us.
#pragma once
#include "guest_memory.h"

#include <stdbool.h>
#include <stdint.h>

#define DISK_BLOCK_SIZE (64ul << 10)
#define PAGES_PER_CHUNK (HUGE_PAGE_SIZE / PAGE_SIZE)

// Sets with one bit for each page, and with one byte for each block of all disks
struct changes {
	bool is_recording;
	uint64_t *pages;      // that a save has to deal with. It takes them out
	uint64_t *free_pages; // the guest does not care what is in them
	uint8_t *blocks;      // the same as `pages` for the disks
	uint8_t *all_blocks;  // since the last save that was completed
	uint64_t block_count;
};
extern struct changes changes;

static inline bool page_is_in(const uint64_t *set, uint64_t page)
{
	return set[page / 64] >> page % 64 & 1;
}

// Before entering the sandbox, when memory and disks exist.
void changes_prepare(uint64_t block_count);

// Start recording. At first, all memory that is not shared with a snapshot counts as changed.
// Recording makes the VM slower, because it takes the huge pages away. So stop soon.
void changes_start_recording(void);
void changes_stop_recording(void);

// Add what has happened since the last call. The VM may be running, or all devices are locked.
void changes_collect(bool is_frozen);

// Replace the set of free pages by a list in the memory of the guest.
void changes_read_free_pages(uint32_t page_of_list);

// A device is about to write here. It holds its lock until it has done so.
void changes_note_memory(const void *memory, uint64_t length);
