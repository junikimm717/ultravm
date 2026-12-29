// SPDX-License-Identifier: GPL-2.0-only
// Records which pages clones of a snapshot need when they start, and loads them in bulk.
#define _GNU_SOURCE
#include "working_set.h"
#include "snapshot.h"
#include "trace.h"
#include "util.h"

#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PAGES_PER_CHUNK (HUGE_PAGE_SIZE / PAGE_SIZE)
// If this many of the 512 pages of a chunk are used, one copied huge page is faster
#define HUGE_PAGE_THRESHOLD 200
#define LOADED_AS_HUGE_PAGE UINT32_MAX

// Bits of an entry in /proc/self/pagemap
#define PAGEMAP_PRESENT (1ull << 63)
#define PAGEMAP_FILE_BACKED (1ull << 61)

struct training training = {.pagemap_fd = -1};

static bool host_has_huge_pages(void)
{
	char setting[64];
	return read_small_file("/sys/kernel/mm/transparent_hugepage/enabled", setting,
			       sizeof(setting)) &&
	       *setting && !strstr(setting, "[never]");
}

static void count_pages_per_chunk(uint32_t *counts)
{
	const struct snapshot_header *header = snapshot.header;
	uint64_t page_count = guest_memory.size / PAGE_SIZE;
	for (uint32_t i = 0; i < header->page_run_count; i++) {
		uint64_t first = header->page_runs[i].first_page;
		uint64_t end = first + header->page_runs[i].count;
		for (uint64_t page = first; page < end && page < page_count; page++)
			counts[page / PAGES_PER_CHUNK]++;
	}
}

static void load_as_huge_page(uint64_t chunk)
{
	uint64_t offset = chunk * HUGE_PAGE_SIZE;
	uint8_t *target = guest_memory.base + offset;
	if (mmap(target, HUGE_PAGE_SIZE, PROT_READ | PROT_WRITE,
		 MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0) == MAP_FAILED)
		die_errno("cannot allocate a huge page");
	madvise(target, HUGE_PAGE_SIZE, MADV_HUGEPAGE);
	for (size_t done = 0; done < HUGE_PAGE_SIZE;) {
		ssize_t length = pread(snapshot.fd, target + done, HUGE_PAGE_SIZE - done,
				       SNAPSHOT_RAM_OFFSET + offset + done);
		if (length <= 0)
			die_errno("cannot read the snapshot");
		done += length;
	}
}

static void load_run(const struct page_run *run)
{
	uint64_t offset = run->first_page * PAGE_SIZE;
	uint64_t length = run->count * PAGE_SIZE;
	if (offset + length > guest_memory.size)
		return;
	madvise(guest_memory.base + offset, length,
		run->is_written ? MADV_POPULATE_WRITE : MADV_POPULATE_READ);
}

void working_set_load(void)
{
	const struct snapshot_header *header = snapshot.header;
	uint64_t chunk_count = ram_chunk_count();
	uint32_t *used_pages = calloc(chunk_count, sizeof(*used_pages));
	if (!used_pages)
		die("out of memory");
	count_pages_per_chunk(used_pages);
	bool use_huge_pages = host_has_huge_pages();
	for (uint64_t chunk = 0; use_huge_pages && chunk < chunk_count; chunk++) {
		bool is_complete = (chunk + 1) * HUGE_PAGE_SIZE <= guest_memory.size;
		// Chunks that are not in the snapshot become huge pages anyway, on first touch
		if (used_pages[chunk] < HUGE_PAGE_THRESHOLD || !is_complete ||
		    !snapshot_has_chunk(chunk))
			continue;
		load_as_huge_page(chunk);
		used_pages[chunk] = LOADED_AS_HUGE_PAGE;
	}
	for (uint32_t i = 0; i < header->page_run_count; i++) {
		uint64_t chunk = header->page_runs[i].first_page / PAGES_PER_CHUNK;
		if (chunk < chunk_count && used_pages[chunk] != LOADED_AS_HUGE_PAGE)
			load_run(&header->page_runs[i]);
	}
	free(used_pages);
	trace_mark("working set loaded", header->page_run_count);
}

void working_set_prefault(void)
{
	for (uint32_t i = 0; i < snapshot.header->page_run_count; i++) {
		const struct page_run *run = &snapshot.header->page_runs[i];
		guest_memory_prefault(guest_address(run->first_page * PAGE_SIZE),
				      run->count * PAGE_SIZE);
	}
	trace_mark("prefault", 0);
}

void training_open(void)
{
	training.pagemap_fd = CHECK(open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC));
}

// Add a page to the last run, or start a new one. Runs do not extend beyond a chunk.
static void record_page(struct snapshot_header *header, uint64_t page, bool is_written)
{
	uint32_t count = header->page_run_count;
	struct page_run *last = count ? &header->page_runs[count - 1] : NULL;
	if (last && last->first_page + last->count == page && last->is_written == is_written &&
	    page % PAGES_PER_CHUNK)
		last->count++;
	else if (count < MAX_PAGE_RUNS)
		header->page_runs[header->page_run_count++] =
		    (struct page_run){page, 1, is_written};
}

static uint64_t record_used_pages(struct snapshot_header *header)
{
	static uint64_t entries[PAGES_PER_CHUNK];
	uint64_t used = 0;
	uint64_t page_count = guest_memory.size / PAGE_SIZE;
	uint64_t first_host_page = (uintptr_t)guest_memory.base / PAGE_SIZE;
	for (uint64_t start = 0; start < page_count; start += PAGES_PER_CHUNK) {
		off_t position = (first_host_page + start) * sizeof(entries[0]);
		if (pread(training.pagemap_fd, entries, sizeof(entries), position) !=
		    sizeof(entries))
			break;
		for (uint64_t i = 0; i < PAGES_PER_CHUNK && start + i < page_count; i++) {
			if (!(entries[i] & PAGEMAP_PRESENT))
				continue;
			// A page that was written to is no longer backed by the snapshot
			record_page(header, start + i, !(entries[i] & PAGEMAP_FILE_BACKED));
			used++;
		}
	}
	return used;
}

void *training_thread(void *unused)
{
	(void)unused;
	struct snapshot_header *header = snapshot.header;
	usleep(training.duration_ms * 1000);
	header->page_run_count = 0;
	uint64_t used = record_used_pages(header);
	size_t size = offsetof(struct snapshot_header, page_runs[header->page_run_count]) -
		      offsetof(struct snapshot_header, page_run_count);
	snapshot_write(&header->page_run_count, size,
		       offsetof(struct snapshot_header, page_run_count));
	fprintf(stderr, "fastvm: working set recorded, %lu pages in %u runs\n", used,
		header->page_run_count);
	vm_exit(0);
}
