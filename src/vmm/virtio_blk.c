// SPDX-License-Identifier: GPL-2.0-only
// The disks of the VM. Requests are handled right away, on the thread of the vCPU that makes them.
#define _GNU_SOURCE
#include "virtio_blk.h"
#include "changes.h"
#include "guest_memory.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <linux/virtio_blk.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <unistd.h>

#define SECTOR_SIZE 512
#define MAX_DATA_SEGMENTS 126
#define MAX_SEGMENTS (MAX_DATA_SEGMENTS + 4) // with header and status, and a little to spare
#define DEVICE_NAME "fastvm"
#define MAX_DISCARD_SECTORS (1u << 21) // 1 GiB

struct disk_write_budget disk_write_budget = {.bytes_left = 4ull << 30};

bool virtio_blk_take_option(char *specification, const char *option)
{
	char *comma = strrchr(specification, ',');
	if (!comma || strcmp(comma, option))
		return false;
	*comma = 0;
	return true;
}

int virtio_blk_open_for_writing(const char *path)
{
	int fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		die_errno("disk %s", path);
	if (flock(fd, LOCK_EX | LOCK_NB)) {
		if (errno == EWOULDBLOCK)
			die("disk %s is in use by another VM", path);
		die_errno("cannot lock the disk %s", path);
	}
	return fd;
}

void virtio_blk_add(char *specification)
{
	bool read_only = false, private_copy = false;
	for (;;) {
		if (virtio_blk_take_option(specification, ",ro"))
			read_only = true;
		else if (virtio_blk_take_option(specification, ",cow"))
			private_copy = true;
		else
			break;
	}
	struct virtio_device *device = virtio_add_device(
	    VIRTIO_ID_BLOCK, FEATURE(VIRTIO_BLK_F_FLUSH) | FEATURE(VIRTIO_BLK_F_SEG_MAX) |
				 FEATURE(read_only ? VIRTIO_BLK_F_RO : VIRTIO_BLK_F_DISCARD));
	if (read_only || private_copy)
		device->fd = open(specification, O_RDONLY | O_CLOEXEC);
	else
		device->fd = virtio_blk_open_for_writing(specification);
	if (device->fd < 0)
		die_errno("disk %s", specification);
	device->disk.read_only = read_only;
	device->disk.sectors = lseek(device->fd, 0, SEEK_END) / SECTOR_SIZE;
	if (private_copy)
		virtio_blk_use_private_copy(device);
}

void virtio_blk_use_private_copy(struct virtio_device *device)
{
	struct block_disk *disk = &device->disk;
	size_t size = disk->sectors * SECTOR_SIZE;
	disk->private_copy = mmap(NULL, size ? size : 1, PROT_READ | PROT_WRITE,
				  MAP_PRIVATE | MAP_NORESERVE, device->fd, 0);
	if (disk->private_copy == MAP_FAILED)
		die_errno("cannot map a disk");
	disk->modified = allocate_zeroed(size / PAGE_SIZE / 8 + 1);
	disk->new_blocks = allocate_zeroed(size / DISK_BLOCK_SIZE + 1);
}

uint64_t virtio_blk_block_count(const struct virtio_device *device)
{
	return (device->disk.sectors * SECTOR_SIZE + DISK_BLOCK_SIZE - 1) / DISK_BLOCK_SIZE;
}

uint32_t virtio_blk_read_config(const struct virtio_device *device, uint32_t offset)
{
	switch (offset) {
	case offsetof(struct virtio_blk_config, capacity):
		return device->disk.sectors;
	case offsetof(struct virtio_blk_config, capacity) + 4:
		return device->disk.sectors >> 32;
	case offsetof(struct virtio_blk_config, seg_max):
		return MAX_DATA_SEGMENTS;
	case offsetof(struct virtio_blk_config, max_discard_sectors):
		return MAX_DISCARD_SECTORS;
	case offsetof(struct virtio_blk_config, max_discard_seg):
		return 1;
	case offsetof(struct virtio_blk_config, discard_sector_alignment):
		return PAGE_SIZE / SECTOR_SIZE;
	}
	return 0;
}

// Take the pages that a write is about to modify for the first time out of the budget.
static bool charge_budget_locked(struct block_disk *disk, uint64_t offset, uint64_t length)
{
	if (!length)
		return true;
	uint64_t last_page = (offset + length - 1) / PAGE_SIZE;
	for (uint64_t page = offset / PAGE_SIZE; page <= last_page; page++) {
		uint8_t bit = 1 << page % 8;
		if (disk->modified[page / 8] & bit)
			continue;
		if (disk_write_budget.bytes_left < PAGE_SIZE) {
			if (!disk_write_budget.exhaustion_reported)
				fprintf(stderr, "fastvm: the guest has used up its disk write "
						"budget (-q)\n");
			disk_write_budget.exhaustion_reported = true;
			return false;
		}
		disk_write_budget.bytes_left -= PAGE_SIZE;
		disk->modified[page / 8] |= bit;
	}
	return true;
}

static bool charge_budget(struct block_disk *disk, uint64_t offset, uint64_t length)
{
	// Each disk has a lock of its own, but the budget belongs to all of them.
	static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
	pthread_mutex_lock(&lock);
	bool granted = charge_budget_locked(disk, offset, length);
	pthread_mutex_unlock(&lock);
	return granted;
}

static void note_blocks(struct block_disk *disk, uint64_t offset, uint64_t length)
{
	uint64_t last_block = (offset + length - 1) / DISK_BLOCK_SIZE;
	for (uint64_t block = offset / DISK_BLOCK_SIZE; block <= last_block; block++)
		disk->new_blocks[block] = 1;
}

static void copy_private(struct block_disk *disk, const struct iovec *data, int count,
			 uint64_t offset, bool is_write)
{
	uint8_t *position = disk->private_copy + offset;
	for (int i = 0; i < count; i++) {
		if (is_write)
			memcpy(position, data[i].iov_base, data[i].iov_len);
		else
			memcpy(data[i].iov_base, position, data[i].iov_len);
		position += data[i].iov_len;
	}
}

static bool is_in_range(const struct block_disk *disk, uint64_t sector, uint64_t length)
{
	return sector <= disk->sectors && length <= (disk->sectors - sector) * SECTOR_SIZE;
}

static uint8_t transfer(struct virtio_device *device, const struct iovec *data, int count,
			uint64_t sector, bool is_write)
{
	struct block_disk *disk = &device->disk;
	uint64_t length = 0;
	for (int i = 0; i < count; i++)
		length += data[i].iov_len;
	if (!is_in_range(disk, sector, length) || (is_write && disk->read_only))
		return VIRTIO_BLK_S_IOERR;
	uint64_t offset = sector * SECTOR_SIZE;
	if (disk->private_copy) {
		if (is_write && !charge_budget(disk, offset, length))
			return VIRTIO_BLK_S_IOERR;
		if (is_write && length)
			note_blocks(disk, offset, length);
		copy_private(disk, data, count, offset, is_write);
		return VIRTIO_BLK_S_OK;
	}
	ssize_t done = is_write ? pwritev(device->fd, data, count, offset)
				: preadv(device->fd, data, count, offset);
	return done == (ssize_t)length ? VIRTIO_BLK_S_OK : VIRTIO_BLK_S_IOERR;
}

static uint8_t flush(struct virtio_device *device)
{
	if (device->disk.private_copy || fdatasync(device->fd) == 0)
		return VIRTIO_BLK_S_OK;
	return VIRTIO_BLK_S_IOERR;
}

// The guest no longer needs what is in this area, so the computer gets the space back. This is only
// a hint, and not every file system can do it.
static uint8_t discard(struct virtio_device *device, const struct iovec *data, int count)
{
	struct virtio_blk_discard_write_zeroes area;
	const struct block_disk *disk = &device->disk;
	if (count != 1 || data->iov_len != sizeof(area) || disk->read_only)
		return VIRTIO_BLK_S_IOERR;
	memcpy(&area, data->iov_base, sizeof(area));
	uint64_t length = (uint64_t)area.num_sectors * SECTOR_SIZE;
	if (!length || !is_in_range(disk, area.sector, length))
		return VIRTIO_BLK_S_IOERR;
	if (!disk->private_copy)
		fallocate(device->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
			  area.sector * SECTOR_SIZE, length);
	return VIRTIO_BLK_S_OK;
}

static void write_device_name(const struct iovec *buffer)
{
	size_t length = strlen(DEVICE_NAME);
	memset(buffer->iov_base, 0, buffer->iov_len);
	memcpy(buffer->iov_base, DEVICE_NAME, buffer->iov_len < length ? buffer->iov_len : length);
}

// The first segment is the header, the last one receives the status, and the data is in between.
static uint8_t handle_request(struct virtio_device *device, const struct chain *chain)
{
	struct virtio_blk_outhdr header;
	memcpy(&header, chain->segments[0].iov_base, sizeof(header));
	const struct iovec *data = &chain->segments[1];
	int data_count = chain->count - 2;
	switch (header.type) {
	case VIRTIO_BLK_T_IN:
		return transfer(device, data, data_count, header.sector, false);
	case VIRTIO_BLK_T_OUT:
		return transfer(device, data, data_count, header.sector, true);
	case VIRTIO_BLK_T_FLUSH:
		return flush(device);
	case VIRTIO_BLK_T_DISCARD:
		return discard(device, data, data_count);
	case VIRTIO_BLK_T_GET_ID:
		if (data_count > 0)
			write_device_name(data);
		return VIRTIO_BLK_S_OK;
	}
	return VIRTIO_BLK_S_UNSUPP;
}

void virtio_blk_process(struct virtio_device *device)
{
	struct ring ring;
	if (!ring_open(&ring, &device->queues[0]))
		return;
	bool any_done = false;
	while (ring_has_chain(&ring, 0)) {
		struct chain chain;
		ring_read_chain(&ring, 0, MAX_SEGMENTS, &chain);
		if (chain.count < 2 || chain.segments[0].iov_len < sizeof(struct virtio_blk_outhdr))
			return;
		const struct iovec *status = &chain.segments[chain.count - 1];
		if (!status->iov_len)
			return;
		*(uint8_t *)status->iov_base = handle_request(device, &chain);
		ring_finish_chain(&ring, &chain, chain.writable_length);
		any_done = true;
	}
	if (any_done)
		ring_interrupt_guest(&ring, device);
}
