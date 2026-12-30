// SPDX-License-Identifier: GPL-2.0-only
// Lets VMs share a snapshot in huge pages. A file that was just written is in memory in small ones.
#define _GNU_SOURCE
#include "merge_pages.h"

#include <fcntl.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef MADV_COLLAPSE // since Linux 6.1
#define MADV_COLLAPSE 25
#endif

#define HUGE_PAGE_SIZE (2ul << 20)

// Linux only merges what has the same alignment in memory as in the file.
static uint8_t *map_aligned(int fd, size_t size)
{
	uint8_t *space = mmap(NULL, size + HUGE_PAGE_SIZE, PROT_NONE,
			      MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (space == MAP_FAILED)
		return NULL;
	uintptr_t start = ((uintptr_t)space + HUGE_PAGE_SIZE - 1) & ~(HUGE_PAGE_SIZE - 1);
	void *file = mmap((void *)start, size, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0);
	return file == MAP_FAILED ? NULL : file;
}

static void merge(int fd, size_t size)
{
	uint8_t *file = map_aligned(fd, size);
	if (!file)
		return;
	off_t position = 0;
	// Leaves out what is empty. That would become a part of the file's memory otherwise.
	while ((position = lseek(fd, position, SEEK_DATA)) >= 0) {
		position &= ~(HUGE_PAGE_SIZE - 1);
		if (position + HUGE_PAGE_SIZE <= size)
			madvise(file + position, HUGE_PAGE_SIZE, MADV_COLLAPSE);
		position += HUGE_PAGE_SIZE;
	}
}

// This only makes VMs faster, so it does not matter if it fails.
void merge_cached_pages(const char *path)
{
	struct stat status;
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	fdatasync(fd); // Linux leaves out what has not been written to the disk yet
	if (!fstat(fd, &status))
		merge(fd, status.st_size);
	close(fd);
}
