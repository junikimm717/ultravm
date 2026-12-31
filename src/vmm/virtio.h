// SPDX-License-Identifier: GPL-2.0-only
// What all virtio devices have in common: registers, and rings for exchanging data.
//
// Virtio is the standard interface for devices of virtual machines. The guest describes buffers in
// its memory with descriptors, links these to chains, and puts the chains into a queue. The device
// takes them out, reads or fills the buffers, and hands them back.
//
// Who does what: a vCPU that accesses a register comes from exits.c to virtio_read_register() or
// virtio_write_register(). Disks do their work right there. The others have a thread
// each, which such a write only wakes up. device->lock protects everything about a device, and is
// held during the work. Only interrupt_status and waking the thread do without it.
#pragma once
#include <linux/virtio_config.h>
#include <linux/virtio_ids.h>
#include <linux/virtio_ring.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/uio.h>

#define MAX_DEVICES 8
#define MAX_QUEUES 6
#define QUEUE_SIZE 256

// Each device has a page of registers here, in the gap below 4 GiB.
#define DEVICE_REGISTERS_START 0xd0000000ul
#define DEVICE_REGISTERS_SIZE 0x1000ul

#define FEATURE(bit) (1ull << (bit))

// A queue as configured by the guest. Nothing in here can be trusted.
struct virtqueue {
	uint32_t size, ready;
	uint64_t descriptors, available, used; // guest addresses
	uint16_t next;                         // how many chains we have handled, modulo 65536
};

struct block_disk {
	bool read_only;
	uint64_t sectors;
	// If set, this copy-on-write mapping is used instead of the file. Writes are lost on exit.
	uint8_t *private_copy;
	uint8_t *modified;   // for a private copy: one bit for each page that was written to
	uint8_t *new_blocks; // the same with a byte for each block, since they were last collected
};

struct network_card {
	uint8_t mac[6];
	uint16_t mtu;
	bool is_stream; // connected to a stream socket, not to a tap device
};

struct virtio_device {
	int type; // VIRTIO_ID_BLOCK, VIRTIO_ID_NET, VIRTIO_ID_CONSOLE or VIRTIO_ID_VSOCK
	int irq;
	uint64_t offered_features, accepted_features;
	uint32_t status;
	uint32_t offered_features_half, accepted_features_half, selected_queue;
	atomic_uint interrupt_status;
	struct virtqueue queues[MAX_QUEUES];
	pthread_mutex_t lock;
	// The disk image, the network, the client of the byte channel, or where clients of the
	// direct connections arrive. -1: none
	int fd;
	int wake_fd; // wakes the thread of the device, if it has one
	struct block_disk disk;
	struct network_card network;
};

struct device_table {
	int count;
	struct virtio_device list[MAX_DEVICES];
};
extern struct device_table devices;

// ---- registers (virtio_mmio.c)

struct virtio_device *virtio_add_device(int type, uint64_t features);
bool virtio_has_thread(const struct virtio_device *device);

// (Re)create what a device needs on the host. The thread sees a wake-up right away if `awake`.
void virtio_init_host_side(struct virtio_device *device, bool awake);

void virtio_read_register(struct virtio_device *device, uint32_t offset, uint8_t data[8],
			  uint32_t length);
void virtio_write_register(struct virtio_device *device, uint32_t offset, const uint8_t data[8],
			   uint32_t length);

// ---- rings (virtio_ring.c)

// A queue whose three parts have been checked to lie in guest RAM. The guest can still change their
// contents at any time.
struct ring {
	struct virtqueue *queue;
	uint32_t size;
	struct vring_desc *descriptors;
	uint16_t *available, *used;
};

// A chain of buffers. The descriptors have been copied, and the buffers lie in guest RAM.
struct chain {
	uint16_t head;
	uint32_t writable_length;
	int count; // -1 if the chain is malformed
	struct iovec segments[QUEUE_SIZE];
};

bool ring_open(struct ring *ring, struct virtqueue *queue);

// Functions with `ahead` look at the chain that many places after the next one, so that several
// chains can be filled before the guest gets to see any of them.
bool ring_has_chain(const struct ring *ring, uint16_t ahead);
void ring_read_chain(const struct ring *ring, uint16_t ahead, int max_segments,
		     struct chain *chain);
void ring_set_used(struct ring *ring, uint16_t ahead, uint16_t head, uint32_t written);
void ring_publish(struct ring *ring, uint16_t count);

// Hand back the next chain, on its own.
void ring_finish_chain(struct ring *ring, const struct chain *chain, uint32_t written);

// Ask the guest not to notify us about new chains, while we are looking anyway.
void ring_silence_guest(struct ring *ring, bool silent);
void ring_interrupt_guest(struct ring *ring, struct virtio_device *device);

uint64_t chain_length(const struct chain *chain);
