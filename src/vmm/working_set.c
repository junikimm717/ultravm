// SPDX-License-Identifier: GPL-2.0-only
// Loads the pages of a snapshot that its copies need when they start, all at once.
#define _GNU_SOURCE
#include "working_set.h"
#include "layers.h"
#include "snapshot.h"
#include "trace.h"

#include <fcntl.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/uio.h>

// Reading this many pages that nobody needs is faster than another request
#define MAX_GAP 32
#define SAMPLE_COUNT 8

static atomic_uint next_to_copy, next_to_map; // numbers of runs
static atomic_int next_vcpu;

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
		uint32_t number = (uint64_t)i * header->page_run_count / SAMPLE_COUNT;
		if (!is_in_memory(header->page_runs[number].first_page))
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
	if (header->has_layers || !header->page_run_count || samples_are_in_memory(header))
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

// The next run that nobody has begun yet, or null.
static const struct page_run *take_run(atomic_uint *next)
{
	const struct snapshot_header *header = snapshot.header;
	if (training.duration_ms) // must only see the pages that the guest uses by itself
		return NULL;
	uint32_t number = atomic_fetch_add(next, 1);
	return number < header->page_run_count ? &header->page_runs[number] : NULL;
}

void working_set_copy(void)
{
	layers_load_loose_pages();
	const struct page_run *run;
	while ((run = take_run(&next_to_copy))) {
		// Hosts before Linux 5.14 refuse this. The guest then causes the copies itself.
		if (run->is_written)
			madvise(guest_memory.base + run->first_page * PAGE_SIZE,
				run->count * PAGE_SIZE, MADV_POPULATE_WRITE);
	}
}

void working_set_map(void)
{
	int vcpu = atomic_fetch_add(&next_vcpu, 1);
	if (vcpu >= vm.vcpu_count)
		return;
	const struct page_run *run;
	while ((run = take_run(&next_to_map)))
		if (!guest_memory_map(vcpu, guest_address(run->first_page * PAGE_SIZE),
				      run->count * PAGE_SIZE))
			return;
}
