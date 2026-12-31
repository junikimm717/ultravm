// SPDX-License-Identifier: GPL-2.0-only
// The disks of the VM.
#pragma once
#include "virtio.h"

#include <linux/virtio_blk.h>

// All that a disk may offer to the guest
#define DISK_FEATURES                                                                              \
	(FEATURE(VIRTIO_F_VERSION_1) | FEATURE(VIRTIO_BLK_F_FLUSH) |                               \
	 FEATURE(VIRTIO_BLK_F_SEG_MAX) | FEATURE(VIRTIO_BLK_F_RO) | FEATURE(VIRTIO_BLK_F_DISCARD))

// Private copies keep what the guest writes in host memory, so all disks share a budget for that.
// Beyond it, writes fail with an I/O error.
struct disk_write_budget {
	uint64_t bytes_left;
	bool exhaustion_reported;
};
extern struct disk_write_budget disk_write_budget;

// `specification` is PATH[,ro][,cow]. The options are cut off, which leaves the path.
void virtio_blk_add(char *specification);

// Cut an option such as ",ro" off the end. Returns whether it was there.
bool virtio_blk_take_option(char *specification, const char *option);

// Two VMs that write to the same file system would destroy it, so this also locks the file, for as
// long as this process runs.
int virtio_blk_open_for_writing(const char *path);

// Make the disk writable for the guest without changing the image.
void virtio_blk_use_private_copy(struct virtio_device *device);

// How many blocks of DISK_BLOCK_SIZE the disk has. The last one may be shorter.
uint64_t virtio_blk_block_count(const struct virtio_device *device);

uint32_t virtio_blk_read_config(const struct virtio_device *device, uint32_t offset);

// Handle all waiting requests. The caller holds the lock of the device.
void virtio_blk_process(struct virtio_device *device);
