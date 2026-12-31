// SPDX-License-Identifier: GPL-2.0-only
// The virtual machine that devices.c attacks: guest RAM, a disk, and a network card, byte channel
// or device for direct connections. Only devices.c includes this, so it contains the functions,
// too.
#pragma once
#include "changes.h"
#include "egress_filter.h"
#include "fork_control.h"
#include "guest_memory.h"
#include "snapshot.h"
#include "uart.h"
#include "virtio.h"
#include "virtio_blk.h"
#include "virtio_console.h"
#include "virtio_net.h"
#include "virtio_vsock.h"
#include "vm.h"

#include <fcntl.h>
#include <linux/virtio_blk.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#define DISK_SIZE (64u << 10)
#define SMALL_QUEUE 8
#define CLIENT_COUNT 4 // of direct connections
#define UNUSED_FD 1000
#define RAM_SIZE (192u << 10)
#define LOW_RAM_SIZE (128u << 10) // the rest appears at 4 GiB, as in big VMs
#define ALL_STATUS_BITS 15        // the driver is ready

// The first byte of the input chooses the devices and their state
enum mode {
	MODE_STREAM = 1, // no tap, but a stream socket. Also limits the disk write budget
	MODE_READ_ONLY = 2,
	MODE_DRIVER_READY = 4, // start as after a normal driver has set up the devices
	MODE_ALL_FEATURES = 8,
	MODE_PRIVATE_DISK = 16, // as in clones and with ,cow
	MODE_CHANNEL = 32,      // a byte channel in place of the network
	MODE_PORT_READY = 64,
	MODE_EGRESS_FILTER = 128,
	MODE_DIRECT = MODE_CHANNEL | MODE_EGRESS_FILTER, // direct connections in their place
};

enum { DISK, OTHER_DEVICE };

struct guest_queue {
	uint64_t address;
	uint32_t size;
	uint16_t available_index;
};

static struct {
	int peer_fd; // the other end of the network or channel
	bool has_channel, has_direct;
	bool clients_are_slow;     // they read nothing
	int clients[CLIENT_COUNT]; // the other ends of direct connections, -1 if closed
	struct guest_queue queues[2][MAX_QUEUES];
} test_vm;

static struct {
	bool has_race;
	uint8_t forced_mode;
	int disk_fd;
} setup;

static void *rewrite_descriptors(void *unused)
{
	(void)unused;
	uint32_t random = 1;
	for (;;) {
		for (uint32_t table = 0x1000; table <= 0x3000; table += 0x1000) {
			volatile struct vring_desc *descriptors =
			    (struct vring_desc *)(guest_memory.base + table);
			for (int i = 0; i < SMALL_QUEUE; i++) {
				random = random * 1103515245 + 12345;
				descriptors[i].len = random & 0x10000 ? 16 : 0x7fffffff;
				descriptors[i].addr = random & 0x20000 ? 0x8000 : ~0ull >> 1;
				descriptors[i].flags = random >> 20 & 3;
			}
		}
	}
	return NULL;
}

// Once, before the first VM
static void test_vm_initialize(void)
{
	setup.has_race = getenv("RACE");
	setup.forced_mode = getenv("CHANNEL") ? MODE_CHANNEL | MODE_DRIVER_READY : 0;
	if (getenv("DIRECT"))
		setup.forced_mode = MODE_DIRECT | MODE_DRIVER_READY;
	if (setup.has_race) {
		pthread_t thread;
		guest_memory.base = calloc(1, RAM_SIZE);
		pthread_create(&thread, NULL, rewrite_descriptors, NULL);
	}
	dup2(open("/dev/null", O_RDWR), STDOUT_FILENO); // the output of the serial port
	vm.fd = -1;
	setup.disk_fd = memfd_create("disk", 0);
	if (ftruncate(setup.disk_fd, DISK_SIZE))
		abort();
	signal(SIGPIPE, SIG_IGN);
}

static void set_up_disk(struct virtio_device *device, uint8_t mode)
{
	static uint8_t *private_copy;
	static uint8_t modified[DISK_SIZE / PAGE_SIZE / 8 + 1];
	static uint8_t new_blocks[DISK_SIZE / DISK_BLOCK_SIZE + 1];
	device->type = VIRTIO_ID_BLOCK;
	device->fd = setup.disk_fd;
	device->disk.sectors = DISK_SIZE / 512;
	device->disk.read_only = mode & MODE_READ_ONLY;
	device->offered_features = FEATURE(VIRTIO_F_VERSION_1) | FEATURE(VIRTIO_BLK_F_FLUSH) |
				   FEATURE(VIRTIO_BLK_F_SEG_MAX);
	if (device->disk.read_only)
		device->offered_features |= FEATURE(VIRTIO_BLK_F_RO);
	if (!(mode & MODE_PRIVATE_DISK))
		return;
	free(private_copy);
	private_copy = calloc(1, DISK_SIZE);
	memset(modified, 0, sizeof(modified));
	device->disk.private_copy = private_copy;
	device->disk.modified = modified;
	device->disk.new_blocks = new_blocks;
	disk_write_budget.bytes_left = mode & MODE_STREAM ? 5 * PAGE_SIZE : 1 << 30;
}

// `type` is that of the socket between the device and its new peer
static void test_vm_connect_peer(struct virtio_device *device, int type)
{
	int sockets[2];
	if (socketpair(AF_UNIX, type | SOCK_NONBLOCK, 0, sockets))
		abort();
	device->fd = sockets[0];
	test_vm.peer_fd = sockets[1];
}

static void set_up_network(struct virtio_device *device, uint8_t mode)
{
	bool is_stream = mode & MODE_STREAM;
	device->type = VIRTIO_ID_NET;
	device->network.is_stream = is_stream;
	device->offered_features = FEATURE(VIRTIO_F_VERSION_1) | FEATURE(VIRTIO_NET_F_MAC) |
				   FEATURE(VIRTIO_NET_F_MRG_RXBUF) | FEATURE(VIRTIO_NET_F_CSUM) |
				   FEATURE(VIRTIO_NET_F_GUEST_CSUM);
	// The second type keeps the boundaries of frames, like a tap
	test_vm_connect_peer(device, is_stream ? SOCK_STREAM : SOCK_SEQPACKET);
	memset(&network_link, 0, sizeof(network_link));
	egress_filter.enabled = mode & MODE_EGRESS_FILTER;
	egress_filter.allow_dns = true;
}

static void set_up_channel(struct virtio_device *device, uint8_t mode)
{
	device->type = VIRTIO_ID_CONSOLE;
	device->network.is_stream = true;
	device->offered_features =
	    FEATURE(VIRTIO_F_VERSION_1) | FEATURE(VIRTIO_CONSOLE_F_MULTIPORT);
	test_vm_connect_peer(device, mode & MODE_STREAM ? SOCK_STREAM : SOCK_SEQPACKET);
	bool port_ready = mode & MODE_PORT_READY;
	// With a socket to listen on, a client that leaves does not end the process
	byte_channel = (struct byte_channel){
	    .listen_fd = UNUSED_FD, .port_ready = port_ready, .may_accept = port_ready};
	virtio_console_announce_client(true);
}

static void test_vm_connect_client(int number)
{
	int sockets[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sockets))
		abort();
	test_vm.clients[number] = sockets[1];
	if (!virtio_vsock_add_client(sockets[0]))
		close(sockets[0]);
}

static void set_up_direct_connections(struct virtio_device *device, uint8_t mode)
{
	device->type = VIRTIO_ID_VSOCK;
	device->offered_features = FEATURE(VIRTIO_F_VERSION_1);
	virtio_vsock_connect(device, "none");
	vsock.reset_count = vsock.next_turn = 0;
	test_vm.clients_are_slow = mode & MODE_STREAM;
	test_vm.peer_fd = -1;
	for (int i = 0; i < CLIENT_COUNT; i++) {
		test_vm_connect_client(i);
		if (!(mode & MODE_PORT_READY))
			continue;
		// Open since a while, so that the counters are about to wrap around
		struct vsock_connection *connection = &vsock.connections[i];
		uint32_t bytes = i % 2 ? 0 : -100;
		connection->is_open = true;
		connection->to_tell = 0;
		connection->guest_buffer_size = i < 2 ? VSOCK_BUFFER_SIZE : 10;
		connection->sent = connection->guest_taken = bytes;
		connection->received = connection->passed_on = connection->passed_on_told = bytes;
	}
}

static void set_up_queue(int device, int queue, uint64_t address)
{
	devices.list[device].queues[queue] = (struct virtqueue){
	    .size = SMALL_QUEUE,
	    .ready = 1,
	    .descriptors = address,
	    .available = address + 16 * SMALL_QUEUE,
	    .used = address + 18 * SMALL_QUEUE + 8,
	};
	test_vm.queues[device][queue] =
	    (struct guest_queue){.address = address, .size = SMALL_QUEUE};
}

static void pretend_driver_is_ready(uint8_t mode)
{
	set_up_queue(DISK, 0, 0x1000);
	set_up_queue(OTHER_DEVICE, 0, 0x2000);
	set_up_queue(OTHER_DEVICE, 1, 0x3000);
	for (int queue = 2; test_vm.has_channel && queue < CONSOLE_QUEUE_COUNT; queue++)
		set_up_queue(OTHER_DEVICE, queue, 0x4000 + 0x1000 * queue);
	if (test_vm.has_direct)
		set_up_queue(OTHER_DEVICE, 2, 0x6000);
	for (int i = 0; i < devices.count; i++) {
		struct virtio_device *device = &devices.list[i];
		device->status = ALL_STATUS_BITS;
		if (mode & MODE_ALL_FEATURES)
			device->accepted_features = device->offered_features;
	}
}

static void test_vm_set_up(uint8_t mode)
{
	mode |= setup.forced_mode;
	if (!setup.has_race)
		guest_memory.base = calloc(1, RAM_SIZE);
	guest_memory.size = RAM_SIZE;
	guest_memory.low_size = LOW_RAM_SIZE;
	if (!changes.is_recording)
		changes_prepare(0);
	changes.is_recording = true;     // so that devices note what they write
	fork_control.state = FORK_READY; // so that the guest may say which of its memory is free
	snapshot.requested = false;
	uart.registers.ier = uart.registers.lcr = uart.registers.mcr = 0;
	uart.input_read = uart.input_written = 0;
	memset(&devices, 0, sizeof(devices));
	memset(test_vm.queues, 0, sizeof(test_vm.queues));
	devices.count = 2;
	for (int i = 0; i < devices.count; i++)
		pthread_mutex_init(&devices.list[i].lock, NULL);
	set_up_disk(&devices.list[DISK], mode);
	struct virtio_device *other = &devices.list[OTHER_DEVICE];
	other->wake_fd = eventfd(0, EFD_NONBLOCK);
	test_vm.has_direct = (mode & MODE_DIRECT) == MODE_DIRECT;
	test_vm.has_channel = mode & MODE_CHANNEL && !test_vm.has_direct;
	if (test_vm.has_direct)
		set_up_direct_connections(other, mode);
	else if (test_vm.has_channel)
		set_up_channel(other, mode);
	else
		set_up_network(other, mode);
	if (mode & MODE_DRIVER_READY)
		pretend_driver_is_ready(mode);
}

static void test_vm_tear_down(void)
{
	struct virtio_device *other = &devices.list[OTHER_DEVICE];
	if (other->fd >= 0)
		close(other->fd);
	if (test_vm.has_direct) {
		virtio_vsock_reset();
		for (int i = 0; i < CLIENT_COUNT; i++)
			close(test_vm.clients[i]);
	} else {
		close(test_vm.peer_fd);
	}
	close(other->wake_fd);
	if (!setup.has_race)
		free(guest_memory.base);
}
