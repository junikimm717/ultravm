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

// Where a page of RAM is on the host's disk. The file is -1 if it is zero, and so nowhere.
struct place {
	int file;
	off_t offset;
};

static struct place place_of(uint64_t page)
{
	int layer = layer_of_chunk(page * PAGE_SIZE / HUGE_PAGE_SIZE);
	return (struct place){layer ? layer_file(layer) : -1,
			      SNAPSHOT_RAM_OFFSET + page * PAGE_SIZE};
}

static bool is_in_memory(struct place place)
{
	char byte;
	struct iovec target = {&byte, 1};
	return place.file < 0 || preadv2(place.file, &target, 1, place.offset, RWF_NOWAIT) == 1;
}

// Looking at a few pages is enough: they are read together, and then used together.
static bool samples_are_in_memory(const struct snapshot_header *header)
{
	for (uint32_t i = 0; i < SAMPLE_COUNT; i++) {
		uint32_t number = (uint64_t)i * header->page_run_count / SAMPLE_COUNT;
		if (!is_in_memory(place_of(header->page_runs[number].first_page)))
			return false;
	}
	return true;
}

// Returns at once. The host goes on reading while we do other things.
static void request(struct place place, uint64_t size)
{
	if (place.file >= 0)
		posix_fadvise(place.file, place.offset, size, POSIX_FADV_WILLNEED);
}

static void request_runs(const struct snapshot_header *header)
{
	struct place first = place_of(header->page_runs[0].first_page);
	off_t end = first.offset;
	for (uint32_t i = 0; i < header->page_run_count; i++) {
		const struct page_run *run = &header->page_runs[i];
		struct place next = place_of(run->first_page);
		if (next.file != first.file || next.offset > end + (off_t)(MAX_GAP * PAGE_SIZE)) {
			request(first, end - first.offset);
			first = next;
		}
		end = next.offset + run->count * PAGE_SIZE;
	}
	request(first, end - first.offset);
	trace_mark("working set requested", header->page_run_count);
}

void working_set_request(void)
{
	const struct snapshot_header *header = snapshot.header;
	const struct place loose = {snapshot.fd, header->loose_offset};
	if (header->loose_page_count && !is_in_memory(loose))
		request(loose, header->loose_page_count * PAGE_SIZE);
	if (header->page_run_count && !samples_are_in_memory(header))
		request_runs(header);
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
