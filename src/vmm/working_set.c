// SPDX-License-Identifier: GPL-2.0-only
// Records which pages of a snapshot its copies need when they start. If those are not in the host's
// memory, all of them are requested at once. Otherwise the guest would wait for one after another.
#define _GNU_SOURCE
#include "working_set.h"
#include "snapshot.h"
#include "trace.h"
#include "util.h"

#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/uio.h>
#include <unistd.h>

#define PAGES_PER_CHUNK (HUGE_PAGE_SIZE / PAGE_SIZE)
// Reading this many pages that nobody needs is faster than another request
#define MAX_GAP 32
#define SAMPLE_COUNT 8

// Bits of an entry in /proc/self/pagemap
#define PAGEMAP_PRESENT (1ull << 63)

struct training training = {.pagemap_fd = -1};

static bool is_in_memory(uint64_t page)
{
	char byte;
	struct iovec target = {&byte, 1};
	off_t offset = SNAPSHOT_RAM_OFFSET + page * PAGE_SIZE;
	return preadv2(snapshot.fd, &target, 1, offset, RWF_NOWAIT) == 1;
}

// Looking at a few pages is enough: they are read together, and then used together.
static bool samples_are_in_memory(const struct snapshot_header *header)
{
	for (uint32_t i = 0; i < SAMPLE_COUNT; i++) {
		uint32_t run = (uint64_t)i * header->page_run_count / SAMPLE_COUNT;
		if (!is_in_memory(header->page_runs[run].first_page))
			return false;
	}
	return true;
}

// Returns at once. The host goes on reading while we do other things.
static void request_pages(uint64_t first, uint64_t end)
{
	posix_fadvise(snapshot.fd, SNAPSHOT_RAM_OFFSET + first * PAGE_SIZE,
		      (end - first) * PAGE_SIZE, POSIX_FADV_WILLNEED);
}

void working_set_request(void)
{
	const struct snapshot_header *header = snapshot.header;
	if (!header->page_run_count || samples_are_in_memory(header))
		return;
	uint64_t first = header->page_runs[0].first_page, end = first;
	for (uint32_t i = 0; i < header->page_run_count; i++) {
		const struct page_run *run = &header->page_runs[i];
		if (run->first_page > end + MAX_GAP) {
			request_pages(first, end);
			first = run->first_page;
		}
		end = (uint64_t)run->first_page + run->count;
	}
	request_pages(first, end);
	trace_mark("working set requested", header->page_run_count);
}

void training_open(void)
{
	training.pagemap_fd = CHECK(open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC));
}

// Add a page to the last run, or start a new one.
static void record_page(struct snapshot_header *header, uint32_t page)
{
	uint32_t count = header->page_run_count;
	struct page_run *last = count ? &header->page_runs[count - 1] : NULL;
	if (last && last->first_page + last->count == page)
		last->count++;
	else if (count < MAX_PAGE_RUNS)
		header->page_runs[header->page_run_count++] = (struct page_run){page, 1};
}

static uint64_t record_used_pages(struct snapshot_header *header)
{
	static uint64_t entries[PAGES_PER_CHUNK];
	uint64_t used = 0;
	uint64_t page_count = guest_memory.size / PAGE_SIZE;
	uint64_t first_host_page = (uintptr_t)guest_memory.base / PAGE_SIZE;
	for (uint64_t start = 0; start < page_count; start += PAGES_PER_CHUNK) {
		if (!snapshot_has_chunk(start / PAGES_PER_CHUNK))
			continue; // was empty, so there is nothing to read
		off_t position = (first_host_page + start) * sizeof(entries[0]);
		if (pread(training.pagemap_fd, entries, sizeof(entries), position) !=
		    sizeof(entries))
			break;
		for (uint64_t i = 0; i < PAGES_PER_CHUNK && start + i < page_count; i++) {
			if (!(entries[i] & PAGEMAP_PRESENT))
				continue;
			record_page(header, start + i);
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
