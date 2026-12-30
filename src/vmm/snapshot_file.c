// SPDX-License-Identifier: GPL-2.0-only
// The file format of snapshots: allocating, checking and writing its parts.
#define _GNU_SOURCE
#include "snapshot.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <string.h>
#include <unistd.h>

#define LAYOUT (sizeof(struct snapshot_header) * 1000003 + sizeof(struct saved_vcpu))
#define MIN_RAM_SIZE (64ul << 20)

#ifndef FVM_ID // set by the Makefile: a hash of the sources
#define FVM_ID "unversioned"
#endif

struct snapshot snapshot = {.fd = -1};

void snapshot_allocate_header(void)
{
	snapshot.header = allocate_zeroed(sizeof(*snapshot.header));
	snapshot.header->start.layout = LAYOUT;
	strncpy(snapshot.header->start.build, FVM_ID, sizeof(snapshot.header->start.build) - 1);
}

void snapshot_allocate_vcpus(void)
{
	size_t size = vm.vcpu_count * sizeof(*snapshot.vcpus);
	if (sizeof(*snapshot.header) + size > SNAPSHOT_RAM_OFFSET)
		die("the state of the vCPUs does not fit into the header of a snapshot");
	snapshot.vcpus = allocate_zeroed(size);
}

void snapshot_write(const void *data, size_t size, uint64_t offset)
{
	const uint8_t *position = data;
	while (size) {
		ssize_t written = pwrite(snapshot.fd, position, size, offset);
		if (written < 0 && errno == EINTR)
			continue;
		if (written <= 0)
			die_errno("cannot write the snapshot");
		position += written;
		size -= written;
		offset += written;
	}
}

void snapshot_mark_valid(void)
{
	snapshot_write(SNAPSHOT_MAGIC, sizeof(SNAPSHOT_MAGIC), 0);
}

uint64_t ram_chunk_count(void)
{
	return (guest_memory.size + HUGE_PAGE_SIZE - 1) / HUGE_PAGE_SIZE;
}

bool snapshot_has_chunk(uint64_t chunk)
{
	return snapshot.header->chunk_present[chunk / 8] >> chunk % 8 & 1;
}

static bool header_fits_this_build(const struct snapshot_header *header)
{
	return !strncmp(header->start.build, FVM_ID, sizeof(header->start.build) - 1) &&
	       header->start.layout == LAYOUT && header->vcpu_count >= 1 &&
	       header->vcpu_count <= MAX_VCPUS && header->devices.count >= 0 &&
	       header->devices.count <= MAX_DEVICES && header->start.ram_size >= MIN_RAM_SIZE &&
	       header->start.ram_size <= MAX_CHUNKS * HUGE_PAGE_SIZE;
}

static bool page_runs_are_inside_ram(const struct snapshot_header *header)
{
	uint64_t page_count = header->start.ram_size / PAGE_SIZE;
	for (uint32_t i = 0; i < header->page_run_count; i++) {
		const struct page_run *run = &header->page_runs[i];
		if (run->count > MAX_RUN_LENGTH ||
		    (uint64_t)run->first_page + run->count > page_count)
			return false;
	}
	return true;
}

static bool read_exactly(void *target, size_t size, uint64_t offset)
{
	return pread(snapshot.fd, target, size, offset) == (ssize_t)size;
}

void snapshot_open(const char *path, bool writable)
{
	struct snapshot_header *header = snapshot.header;
	snapshot.fd = open(path, (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC);
	if (snapshot.fd < 0)
		die_errno("snapshot %s", path);
	const size_t fixed_size = offsetof(struct snapshot_header, page_runs);
	if (!read_exactly(header, fixed_size, 0) ||
	    memcmp(header->start.magic, SNAPSHOT_MAGIC, sizeof(SNAPSHOT_MAGIC)))
		die("%s is not a complete snapshot of this version", path);
	if (!header_fits_this_build(header))
		die("%s was written by a different build of fastvm, take the snapshot again", path);
	if (header->page_run_count > MAX_PAGE_RUNS ||
	    !read_exactly(header->page_runs, header->page_run_count * sizeof(header->page_runs[0]),
			  fixed_size) ||
	    !page_runs_are_inside_ram(header))
		die("%s: the recorded working set is damaged, take the snapshot again", path);
	vm.vcpu_count = header->vcpu_count;
	snapshot_allocate_vcpus();
	if (!read_exactly(snapshot.vcpus, vm.vcpu_count * sizeof(*snapshot.vcpus), sizeof(*header)))
		die("%s is incomplete, take the snapshot again", path);
}
