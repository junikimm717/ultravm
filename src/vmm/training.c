// SPDX-License-Identifier: GPL-2.0-only
// Records which pages of a snapshot its copies need when they start (-W).
#define _GNU_SOURCE
#include "snapshot.h"
#include "util.h"
#include "working_set.h"

#include <fcntl.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PAGES_PER_CHUNK (HUGE_PAGE_SIZE / PAGE_SIZE)
// Linux allows 65530 for each process, unless the administrator has changed that
#define MAX_AREAS 60000
// Every copy of the VM gets these pages for itself, so a big program must not make it a big VM
#define MAX_WRITTEN_PAGES (64ul << 20 >> 12)

// Bits of an entry in /proc/self/pagemap
#define PAGEMAP_PRESENT (1ull << 63)
#define PAGEMAP_IS_FILE (1ull << 61) // still the page of the snapshot, not a copy

struct training training = {.pagemap_fd = -1};

// When a page of a file is used, the host maps its neighbours as well, and we could not tell them
// apart. But it only does that inside of an area with the same settings. So change a setting that
// does not matter here for every other page.
static void separate_pages(void)
{
	uint64_t chunk_count = ram_chunk_count(), page_count = 0, area_size = PAGE_SIZE;
	for (uint64_t chunk = 0; chunk < chunk_count; chunk++)
		page_count += snapshot_has_chunk(chunk) ? PAGES_PER_CHUNK : 0;
	while (page_count * PAGE_SIZE / area_size > MAX_AREAS)
		area_size *= 2;
	for (uint64_t offset = 0; offset < guest_memory.size; offset += 2 * area_size) {
		if (!snapshot_has_chunk(offset / HUGE_PAGE_SIZE))
			continue;
		// If this is refused, we record some pages too many
		if (madvise(guest_memory.base + offset, area_size, MADV_DONTFORK))
			return;
	}
}

void training_prepare(void)
{
	training.pagemap_fd = CHECK(open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC));
	separate_pages();
}

// Add a page to the last run, or start a new one.
static void record_page(struct snapshot_header *header, uint32_t page, bool is_written)
{
	uint32_t count = header->page_run_count;
	struct page_run *last = count ? &header->page_runs[count - 1] : NULL;
	if (last && last->first_page + last->count == page && last->is_written == is_written &&
	    page % MAX_RUN_LENGTH)
		last->count++;
	else if (count < MAX_PAGE_RUNS)
		header->page_runs[header->page_run_count++] =
		    (struct page_run){.first_page = page, .count = 1, .is_written = is_written};
}

static uint64_t record_used_pages(struct snapshot_header *header)
{
	static uint64_t entries[PAGES_PER_CHUNK];
	uint64_t used = 0, written = 0;
	uint64_t page_count = guest_memory.size / PAGE_SIZE;
	uint64_t first_host_page = (uintptr_t)guest_memory.base / PAGE_SIZE;
	for (uint64_t start = 0; start < page_count; start += PAGES_PER_CHUNK) {
		// Zero, so there is nothing to load. And preparing a single page there would make
		// the host give every clone a huge one.
		if (!snapshot_has_chunk(start / PAGES_PER_CHUNK))
			continue;
		off_t position = (first_host_page + start) * sizeof(entries[0]);
		if (pread(training.pagemap_fd, entries, sizeof(entries), position) !=
		    sizeof(entries))
			break;
		for (uint64_t i = 0; i < PAGES_PER_CHUNK && start + i < page_count; i++) {
			bool is_written = !(entries[i] & PAGEMAP_IS_FILE);
			if (!(entries[i] & PAGEMAP_PRESENT) ||
			    (is_written && written == MAX_WRITTEN_PAGES))
				continue;
			record_page(header, start + i, is_written);
			written += is_written;
			used++;
		}
	}
	return used;
}

void training_finish(void)
{
	static atomic_flag finishing = ATOMIC_FLAG_INIT;
	if (atomic_flag_test_and_set(&finishing))
		for (;;)
			pause();
	struct snapshot_header *header = snapshot.header;
	header->page_run_count = 0;
	uint64_t used = record_used_pages(header);
	size_t size = offsetof(struct snapshot_header, page_runs[header->page_run_count]) -
		      offsetof(struct snapshot_header, page_run_count);
	snapshot_write(&header->page_run_count, size,
		       offsetof(struct snapshot_header, page_run_count));
	if (snapshot.write_error)
		die("cannot write the snapshot (%s)", strerror(snapshot.write_error));
	fprintf(stderr, "fastvm: working set recorded, %lu pages in %u runs\n", used,
		header->page_run_count);
	vm_exit(0);
}

void *training_thread(void *unused)
{
	(void)unused;
	usleep(training.duration_ms * 1000);
	training_finish();
}
