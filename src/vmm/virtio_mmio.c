// SPDX-License-Identifier: GPL-2.0-only
// The table of virtio devices, and the registers through which the guest sets them up.
#define _GNU_SOURCE
#include "util.h"
#include "virtio.h"
#include "virtio_blk.h"
#include "virtio_console.h"
#include "virtio_net.h"
#include "virtio_vsock.h"

#include <linux/virtio_mmio.h>
#include <string.h>
#include <sys/eventfd.h>

#define FIRST_DEVICE_IRQ 5
#define VIRTIO_MAGIC 0x74726976 // "virt"
#define VIRTIO_VERSION 2
#define VENDOR_ID 0x4d565346 // "FSVM"

struct device_table devices;

bool virtio_has_thread(const struct virtio_device *device)
{
	return device->type != VIRTIO_ID_BLOCK; // disks are handled on the vCPU that asks
}

void virtio_init_host_side(struct virtio_device *device, bool awake)
{
	pthread_mutex_init(&device->lock, NULL);
	device->fd = -1;
	if (virtio_has_thread(device))
		device->wake_fd = CHECK(eventfd(awake, EFD_CLOEXEC | EFD_NONBLOCK));
}

struct virtio_device *virtio_add_device(int type, uint64_t features)
{
	if (devices.count == MAX_DEVICES)
		die("too many devices, at most %d are possible", MAX_DEVICES);
	struct virtio_device *device = &devices.list[devices.count];
	device->type = type;
	device->offered_features = FEATURE(VIRTIO_F_VERSION_1) | features;
	device->irq = FIRST_DEVICE_IRQ + devices.count++;
	virtio_init_host_side(device, false);
	return device;
}

static uint32_t queue_count(const struct virtio_device *device)
{
	switch (device->type) {
	case VIRTIO_ID_NET:
		return NETWORK_QUEUE_COUNT;
	case VIRTIO_ID_CONSOLE:
		return CONSOLE_QUEUE_COUNT;
	case VIRTIO_ID_VSOCK:
		return VSOCK_QUEUE_COUNT;
	}
	return 1;
}

static uint32_t read_config(const struct virtio_device *device, uint32_t offset)
{
	switch (device->type) {
	case VIRTIO_ID_NET:
		return virtio_net_read_config(device, offset);
	case VIRTIO_ID_CONSOLE:
		return virtio_console_read_config(offset);
	case VIRTIO_ID_VSOCK:
		return virtio_vsock_read_config(offset);
	}
	return virtio_blk_read_config(device, offset);
}

static uint32_t read_offered_features(const struct virtio_device *device)
{
	switch (device->offered_features_half) {
	case 0:
		return device->offered_features;
	case 1:
		return device->offered_features >> 32;
	}
	return 0;
}

static uint32_t read_register(const struct virtio_device *device, uint32_t offset)
{
	bool queue_exists = device->selected_queue < queue_count(device);
	switch (offset) {
	case VIRTIO_MMIO_MAGIC_VALUE:
		return VIRTIO_MAGIC;
	case VIRTIO_MMIO_VERSION:
		return VIRTIO_VERSION;
	case VIRTIO_MMIO_DEVICE_ID:
		return device->type;
	case VIRTIO_MMIO_VENDOR_ID:
		return VENDOR_ID;
	case VIRTIO_MMIO_DEVICE_FEATURES:
		return read_offered_features(device);
	case VIRTIO_MMIO_QUEUE_NUM_MAX:
		return queue_exists ? QUEUE_SIZE : 0;
	case VIRTIO_MMIO_QUEUE_READY:
		return queue_exists ? device->queues[device->selected_queue].ready : 0;
	case VIRTIO_MMIO_INTERRUPT_STATUS:
		return device->interrupt_status;
	case VIRTIO_MMIO_STATUS:
		return device->status;
	case VIRTIO_MMIO_SHM_LEN_LOW:
	case VIRTIO_MMIO_SHM_LEN_HIGH:
		return ~0u; // there are no shared memory regions
	}
	return offset >= VIRTIO_MMIO_CONFIG ? read_config(device, offset - VIRTIO_MMIO_CONFIG) : 0;
}

static void set_low_half(uint64_t *target, uint32_t value)
{
	*target = (*target & ~0xffffffffull) | value;
}

static void set_high_half(uint64_t *target, uint32_t value)
{
	*target = (*target & 0xffffffffull) | (uint64_t)value << 32;
}

static void accept_features(struct virtio_device *device, uint32_t value)
{
	if (device->accepted_features_half == 0)
		set_low_half(&device->accepted_features, value);
	else if (device->accepted_features_half == 1)
		set_high_half(&device->accepted_features, value);
	device->accepted_features &= device->offered_features;
}

static void set_status(struct virtio_device *device, uint32_t status)
{
	device->status = status;
	if (!status) { // reset
		memset(device->queues, 0, sizeof(device->queues));
		device->interrupt_status = 0;
		device->accepted_features = 0;
		if (device->type == VIRTIO_ID_CONSOLE)
			virtio_console_reset();
		else if (device->type == VIRTIO_ID_VSOCK)
			virtio_vsock_reset();
	}
	// After a reset as well: while a thread waits for a file that we have closed, it stays open
	bool is_ready = status & VIRTIO_CONFIG_S_DRIVER_OK;
	if (virtio_has_thread(device) && (is_ready || !status)) {
		if (is_ready && device->type == VIRTIO_ID_NET)
			virtio_net_apply_offloads(device);
		eventfd_write(device->wake_fd, 1);
	}
}

static void write_queue_register(struct virtqueue *queue, uint32_t offset, uint32_t value)
{
	switch (offset) {
	case VIRTIO_MMIO_QUEUE_NUM:
		queue->size = value <= QUEUE_SIZE ? value : 0;
		break;
	case VIRTIO_MMIO_QUEUE_READY:
		queue->ready = value & 1;
		break;
	case VIRTIO_MMIO_QUEUE_DESC_LOW:
		set_low_half(&queue->descriptors, value);
		break;
	case VIRTIO_MMIO_QUEUE_DESC_HIGH:
		set_high_half(&queue->descriptors, value);
		break;
	case VIRTIO_MMIO_QUEUE_AVAIL_LOW:
		set_low_half(&queue->available, value);
		break;
	case VIRTIO_MMIO_QUEUE_AVAIL_HIGH:
		set_high_half(&queue->available, value);
		break;
	case VIRTIO_MMIO_QUEUE_USED_LOW:
		set_low_half(&queue->used, value);
		break;
	case VIRTIO_MMIO_QUEUE_USED_HIGH:
		set_high_half(&queue->used, value);
		break;
	}
}

static void write_register(struct virtio_device *device, uint32_t offset, uint32_t value)
{
	switch (offset) {
	case VIRTIO_MMIO_DEVICE_FEATURES_SEL:
		device->offered_features_half = value;
		return;
	case VIRTIO_MMIO_DRIVER_FEATURES_SEL:
		device->accepted_features_half = value;
		return;
	case VIRTIO_MMIO_DRIVER_FEATURES:
		accept_features(device, value);
		return;
	case VIRTIO_MMIO_QUEUE_SEL:
		device->selected_queue = value;
		return;
	case VIRTIO_MMIO_QUEUE_NOTIFY:
		if (device->type == VIRTIO_ID_BLOCK)
			virtio_blk_process(device);
		return;
	case VIRTIO_MMIO_STATUS:
		set_status(device, value);
		return;
	}
	if (device->selected_queue >= queue_count(device))
		return;
	write_queue_register(&device->queues[device->selected_queue], offset, value);
}

void virtio_read_register(struct virtio_device *device, uint32_t offset, uint8_t data[8],
			  uint32_t length)
{
	uint32_t value;
	if (offset == VIRTIO_MMIO_INTERRUPT_STATUS) {
		// Read for every interrupt, so do not wait for the lock of the device's thread
		value = device->interrupt_status;
		length = sizeof(value);
	} else {
		pthread_mutex_lock(&device->lock);
		value = read_register(device, offset & ~3u) >> (8 * (offset & 3));
		pthread_mutex_unlock(&device->lock);
	}
	memset(data, 0, 8);
	memcpy(data, &value, length < sizeof(value) ? length : sizeof(value));
}

void virtio_write_register(struct virtio_device *device, uint32_t offset, const uint8_t data[8],
			   uint32_t length)
{
	uint32_t value = 0;
	memcpy(&value, data, length < sizeof(value) ? length : sizeof(value));
	if (length == sizeof(value)) {
		// These are written all the time, so they do not wait for the lock either
		if (offset == VIRTIO_MMIO_INTERRUPT_ACK) {
			atomic_fetch_and(&device->interrupt_status, ~value);
			return;
		}
		if (offset == VIRTIO_MMIO_QUEUE_NOTIFY && virtio_has_thread(device)) {
			eventfd_write(device->wake_fd, 1);
			return;
		}
	}
	pthread_mutex_lock(&device->lock);
	write_register(device, offset, value);
	pthread_mutex_unlock(&device->lock);
}
