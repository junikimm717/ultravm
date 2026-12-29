// SPDX-License-Identifier: GPL-2.0-only
// Lets the first disk grow while the VM runs.
#include "disk_growth.h"
#include "virtio.h"
#include "vm.h"

#include <linux/virtio_mmio.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#define MIB_SHIFT 20
#define SECTOR_SIZE 512
#define STAT_BLOCK_SIZE 512 // for st_blocks, on every file system

// We never take this much of the computer's disk: a tenth of it, but at most 10 GiB
#define RESERVE_FRACTION 10
#define RESERVE_MAX (10ull << 30)

uint64_t disk_growth_limit;

static struct virtio_device *growing_disk(void)
{
	struct virtio_device *device = &devices.list[0];
	bool writes_to_file = devices.count > 0 && device->type == VIRTIO_ID_BLOCK &&
			      !device->disk.private_copy && !device->disk.read_only;
	return disk_growth_limit && writes_to_file ? device : NULL;
}

bool disk_growth_is_possible(void)
{
	return growing_disk();
}

static uint64_t subtract(uint64_t amount, uint64_t less)
{
	return amount > less ? amount - less : 0;
}

static uint64_t available_bytes(int fd)
{
	struct stat file;
	struct statfs host;
	if (fstat(fd, &file) || fstatfs(fd, &host))
		return 0;
	uint64_t size = file.st_size;
	uint64_t reserve = host.f_blocks * host.f_frsize / RESERVE_FRACTION;
	if (reserve > RESERVE_MAX)
		reserve = RESERVE_MAX;
	// The guest may still fill what it has, which does not take space on the computer yet
	uint64_t promised = subtract(size, (uint64_t)file.st_blocks * STAT_BLOCK_SIZE);
	uint64_t space = subtract(host.f_bavail * host.f_frsize, reserve + promised);
	uint64_t allowed = subtract(disk_growth_limit, size);
	return space < allowed ? space : allowed;
}

static uint32_t available_locked(const struct virtio_device *device)
{
	uint64_t mib = available_bytes(device->fd) >> MIB_SHIFT;
	return mib < INT32_MAX ? mib : INT32_MAX;
}

uint32_t disk_growth_available(void)
{
	struct virtio_device *device = growing_disk();
	if (!device)
		return 0;
	pthread_mutex_lock(&device->lock);
	uint32_t mib = available_locked(device);
	pthread_mutex_unlock(&device->lock);
	return mib;
}

void disk_grow(uint32_t mib)
{
	struct virtio_device *device = growing_disk();
	if (!device)
		return;
	pthread_mutex_lock(&device->lock);
	uint32_t available = available_locked(device);
	uint64_t added = (uint64_t)(mib < available ? mib : available) << MIB_SHIFT;
	uint64_t size = device->disk.sectors * SECTOR_SIZE;
	if (added && ftruncate(device->fd, size + added) == 0) {
		device->disk.sectors = (size + added) / SECTOR_SIZE;
		atomic_fetch_or(&device->interrupt_status, VIRTIO_MMIO_INT_CONFIG);
		vm_pulse_irq(device->irq);
	} else {
		disk_growth_limit = 0; // the file system may not allow bigger files
	}
	pthread_mutex_unlock(&device->lock);
}
