// SPDX-License-Identifier: GPL-2.0-only
// A malicious guest for libFuzzer: it attacks the device code of fastvm with generated input.
//
// It controls all of guest RAM, every access to ports and device registers, and what arrives from
// the network or from clients on the host. Guest RAM is a heap block of exactly the
// right size, so AddressSanitizer notices every access outside of it.
//
// With RACE=1 in the environment, a second CPU keeps rewriting descriptors while the devices parse
// them, to find values that are read twice. With CHANNEL=1, only the byte channel is tested,
// and with DIRECT=1 only direct connections.
#define _GNU_SOURCE
#include "exits.h"
#include "guest_memory.h"
#include "test_vm.h"
#include "uart.h"
#include "virtio.h"
#include "virtio_console.h"
#include "virtio_net.h"
#include "virtio_vsock.h"

#include "util.h"

#include <linux/virtio_blk.h>
#include <linux/virtio_mmio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define MAX_FRAME_SENT 80000
#define MAX_OPERATIONS 400
#define IO_DATA_OFFSET 4096
#define FREE_LIST_PORT 0x5f4 // FORK_PORT in exits.c

static struct {
	const uint8_t *next, *end;
} input;

// What KVM shares with us when a vCPU stops. The data of port accesses is on the second page.
static union {
	struct kvm_run run;
	uint8_t pages[2 * IO_DATA_OFFSET];
} stopped_vcpu;

// ---- reading the input, which continues with zeros after its end

static uint8_t next_u8(void)
{
	return input.next < input.end ? *input.next++ : 0;
}

static uint16_t next_u16(void)
{
	uint16_t low = next_u8();
	return low | next_u8() << 8;
}

static uint32_t next_u32(void)
{
	uint32_t low = next_u16();
	return low | (uint32_t)next_u16() << 16;
}

static uint64_t next_address(void)
{
	return guest_address(next_u16() * 4u);
}

// ---- what a guest can do

static void access_mmio(uint64_t address, uint32_t value, int length, bool is_write)
{
	struct kvm_run *run = &stopped_vcpu.run;
	run->mmio.phys_addr = address;
	run->mmio.is_write = is_write;
	run->mmio.len = length;
	memset(run->mmio.data, 0, sizeof(run->mmio.data));
	memcpy(run->mmio.data, &value, sizeof(value));
	handle_mmio_access(run);
}

static void write_register(int device, uint32_t offset, uint32_t value)
{
	access_mmio(DEVICE_REGISTERS_START + device * DEVICE_REGISTERS_SIZE + offset, value, 4,
		    true);
}

static void access_port(uint16_t port, uint32_t value, int size, bool is_write)
{
	bool ends_vm = port == 0x604 || (port == 0x64 && (value & 0xff) == 0xfe);
	if (is_write && ends_vm)
		return;
	struct kvm_run *run = &stopped_vcpu.run;
	run->io.port = port;
	run->io.size = size;
	run->io.count = 1;
	run->io.direction = is_write ? KVM_EXIT_IO_OUT : KVM_EXIT_IO_IN;
	run->io.data_offset = IO_DATA_OFFSET;
	memcpy((uint8_t *)run + IO_DATA_OFFSET, &value, sizeof(value));
	handle_port_access(run);
}

// ---- operations

// The same for direct connections. A bug here may do no harm that a tool could see: the buffer is a
// ring, so that too much data only overwrites older data. So check that none was accepted.
static void run_direct_thread(void)
{
	static uint8_t received[128 << 10];
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++) {
		struct vsock_connection *connection = &vsock.connections[i];
		struct pollfd waiting = {.fd = connection->fd};
		if (virtio_vsock_wants(connection, &waiting.events) && poll(&waiting, 1, 0) > 0)
			virtio_vsock_note(connection, waiting.revents);
	}
	virtio_vsock_process(&devices.list[OTHER_DEVICE]);
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++) {
		const struct vsock_connection *connection = &vsock.connections[i];
		if (connection->fd >= 0 &&
		    connection->received - connection->passed_on > VSOCK_BUFFER_SIZE)
			abort();
	}
	for (int i = 0; i < CLIENT_COUNT && !test_vm.clients_are_slow; i++)
		while (recv(test_vm.clients[i], received, sizeof(received), MSG_DONTWAIT) > 0)
			;
}

// A client leaves, stops sending, or sends something.
static void act_as_client(uint8_t operation)
{
	static const uint8_t data[70000];
	int number = operation >> 4 & 3;
	uint8_t choice = next_u8();
	if (choice < 30) {
		close(test_vm.clients[number]);
		test_vm_connect_client(number);
	} else if (choice < 50) {
		shutdown(test_vm.clients[number], SHUT_WR);
	} else {
		size_t length = choice < 100 ? next_u16() : choice;
		send(test_vm.clients[number], data, length, MSG_DONTWAIT | MSG_NOSIGNAL);
	}
	run_direct_thread();
}

// What the thread of the device does when it is woken up. Afterwards, the peer reads everything.
static void run_device_thread(void)
{
	static uint8_t received[128 << 10];
	bool wants_input, wants_output;
	struct virtio_device *device = &devices.list[OTHER_DEVICE];
	if (test_vm.has_direct) {
		run_direct_thread();
		return;
	}
	if (test_vm.has_channel)
		virtio_console_process(device, &wants_input, &wants_output);
	else
		virtio_net_process(device, &wants_input);
	while (recv(test_vm.peer_fd, received, sizeof(received), MSG_DONTWAIT) > 0)
		;
}

static void replace_client_that_left(void)
{
	struct virtio_device *device = &devices.list[OTHER_DEVICE];
	if (!test_vm.has_channel || device->fd >= 0)
		return;
	close(test_vm.peer_fd);
	test_vm_connect_peer(device, SOCK_STREAM);
	virtio_console_announce_client(true);
}

static void write_to_ram(void)
{
	uint32_t offset = next_u16() * 4u;
	int length = next_u8();
	for (int i = 0; i < length; i++) {
		uint8_t value = next_u8();
		if (offset + i < RAM_SIZE)
			guest_memory.base[offset + i] = value;
	}
}

// A correct set-up, so that the interesting code is reachable
static void configure_queue(int device, int queue)
{
	uint32_t size = 1u << (next_u8() % 10);
	uint64_t address = next_address() & ~0xfull;
	const uint64_t parts[3] = {address, address + 16 * size, address + 18 * size + 8};
	write_register(device, VIRTIO_MMIO_QUEUE_SEL, queue);
	write_register(device, VIRTIO_MMIO_QUEUE_NUM, size);
	for (int i = 0; i < 3; i++) {
		write_register(device, VIRTIO_MMIO_QUEUE_DESC_LOW + 16 * i, parts[i]);
		write_register(device, VIRTIO_MMIO_QUEUE_DESC_HIGH + 16 * i, parts[i] >> 32);
	}
	write_register(device, VIRTIO_MMIO_QUEUE_READY, 1);
	test_vm.queues[device][queue] =
	    (struct guest_queue){address, size, devices.list[device].queues[queue].next};
}

// Bugs live at the edges, so the lengths and addresses below aim for them instead of waiting for
// luck.
static uint32_t next_buffer_length(uint8_t choice)
{
	static const uint32_t interesting[] = {0,  1,  10, 11,  12,   13,   15,    16,    17,   26,
					       43, 44, 45, 512, 1514, 4096, 40000, 65535, 65580};
	if (choice < 40)
		return next_u32();
	if (choice < 80)
		return next_u16();
	if (choice < 230)
		return interesting[choice % ARRAY_SIZE(interesting)];
	return next_u8();
}

static uint64_t next_buffer_address(uint8_t choice, uint32_t length)
{
	if (choice < 128)
		return next_address();
	if (choice >= 240) {
		uint64_t low = next_u32();
		return low | (uint64_t)next_u8() << 32;
	}
	// Ends at the last byte of one of the two parts of RAM, or up to 3 bytes behind it
	unsigned excess = (choice >> 1) % 4;
	if (choice & 1)
		return LOW_RAM_SIZE - (uint64_t)length + excess;
	return guest_address(RAM_SIZE - (uint64_t)length + excess - (choice % 3 == 0));
}

static void write_disk_header(uint64_t address, bool any_sector)
{
	struct virtio_blk_outhdr header = {.type = next_u8() % (VIRTIO_BLK_T_DISCARD + 2)};
	if (any_sector) {
		uint64_t low = next_u32();
		header.sector = low | (uint64_t)next_u32() << 32;
	} else {
		header.sector = next_u8();
	}
	void *target = guest_pointer(address, sizeof(header));
	if (target)
		memcpy(target, &header, sizeof(header));
}

static void write_packet_header(uint64_t address)
{
	static const uint32_t amounts[] = {0,     1,     10,    44,         4096,
					   65535, 65536, 65537, 0x7fffffff, ~0u};
	uint8_t choice = next_u8();
	struct virtio_vsock_hdr header = {
	    .src_cid = 3,
	    .dst_cid = 2,
	    .src_port = VSOCK_AGENT_PORT,
	    .dst_port = 0x10000 + choice % (CLIENT_COUNT + 2),
	    .len = amounts[next_u8() % ARRAY_SIZE(amounts)],
	    .type = VIRTIO_VSOCK_TYPE_STREAM,
	    .op = next_u8() % 9,
	    .flags = choice >> 6,
	    .buf_alloc = amounts[next_u8() % ARRAY_SIZE(amounts)],
	    .fwd_cnt = amounts[next_u8() % ARRAY_SIZE(amounts)],
	};
	if (choice % 16 == 0) // damage any of these
		((uint8_t *)&header)[next_u8() % sizeof(header)] = next_u8();
	void *target = guest_pointer(address, sizeof(header));
	if (target)
		memcpy(target, &header, sizeof(header));
}

static void write_control_message(uint64_t address)
{
	struct virtio_console_control message = {.id = 1, .value = 1};
	message.event = next_u8() % 4 ? VIRTIO_CONSOLE_DEVICE_READY : next_u8() % 8;
	void *target = guest_pointer(address, sizeof(message));
	if (target)
		memcpy(target, &message, sizeof(message));
}

static bool add_descriptor(int device, int queue, uint16_t head, int position, bool is_last)
{
	const struct guest_queue *q = &test_vm.queues[device][queue];
	uint16_t index = (head + position) % q->size;
	void *target = guest_pointer(q->address + 16ull * index, sizeof(struct vring_desc));
	if (!target)
		return false;
	uint8_t flags = next_u8();
	uint8_t length_choice = next_u8(), address_choice = next_u8();
	bool forms_loop = is_last && (flags & 0x60) == 0x60;
	struct vring_desc descriptor;
	descriptor.len = next_buffer_length(length_choice);
	descriptor.addr = next_buffer_address(address_choice, descriptor.len);
	// The first buffer holds a header. Often try one that is too short, at the end of RAM.
	if (position == 0 && (flags & 0x18) == 0x18) {
		descriptor.len = length_choice % (test_vm.has_direct ? 48 : 16);
		descriptor.addr = guest_address(RAM_SIZE - descriptor.len);
	}
	descriptor.flags =
	    (flags & VRING_DESC_F_WRITE) | (!is_last || forms_loop ? VRING_DESC_F_NEXT : 0);
	if (forms_loop)
		descriptor.next = head % q->size;
	else
		descriptor.next = flags & 128 ? next_u16() : (head + position + 1) % q->size;
	if (position == 0 && address_choice < 128) {
		if (device == DISK)
			write_disk_header(descriptor.addr, flags & 1);
		else if (test_vm.has_direct && queue == 1)
			write_packet_header(descriptor.addr);
		else if (test_vm.has_channel && queue == 3) // control messages from the guest
			write_control_message(descriptor.addr);
	}
	memcpy(target, &descriptor, sizeof(descriptor));
	return true;
}

static void make_available(struct guest_queue *q, uint16_t head)
{
	uint8_t *available = guest_pointer(q->address + 16 * q->size, 4 + 2 * q->size);
	if (!available)
		return;
	memcpy(available + 4 + 2 * (q->available_index % q->size), &head, sizeof(head));
	q->available_index++;
	memcpy(available + 2, &q->available_index, sizeof(q->available_index));
}

// Chance does not put these together: a good request, except for the area that it names, which can
// also be too short, at the end of RAM.
static void add_discard_request(void)
{
	struct guest_queue *q = &test_vm.queues[DISK][0];
	const struct virtio_blk_outhdr header = {.type = VIRTIO_BLK_T_DISCARD};
	struct virtio_blk_discard_write_zeroes area = {.sector = next_u8()};
	uint32_t length = 1 + next_u8() % (sizeof(area) + 1);
	uint64_t header_address = guest_address(0), area_address = guest_address(RAM_SIZE - length);
	struct vring_desc *descriptors = guest_pointer(q->address, 3 * sizeof(*descriptors));
	if (q->size < 3 || !descriptors)
		return;
	area.num_sectors = next_u8() % 2 ? next_u8() : next_u32();
	memcpy(guest_pointer(header_address, sizeof(header)), &header, sizeof(header));
	memcpy(guest_pointer(area_address, length), &area,
	       length < sizeof(area) ? length : sizeof(area));
	const struct vring_desc chain[] = {
	    {header_address, sizeof(header), VRING_DESC_F_NEXT, 1},
	    {area_address, length, VRING_DESC_F_NEXT, 2},
	    {header_address + sizeof(header), 1, VRING_DESC_F_WRITE, 0},
	};
	memcpy(descriptors, chain, sizeof(chain));
	make_available(q, 0);
}

// Queue a chain of up to 8 descriptors, which may be malformed
static void add_chain(int device, int queue)
{
	struct guest_queue *q = &test_vm.queues[device][queue];
	if (!q->size)
		return;
	uint16_t head = next_u16();
	int count = 1 + next_u8() % 8;
	for (int i = 0; i < count; i++)
		if (!add_descriptor(device, queue, head, i, i == count - 1))
			break;
	make_available(q, head);
}

static void lie_about_available_chains(int device, int queue)
{
	const struct guest_queue *q = &test_vm.queues[device][queue];
	uint16_t *available = q->size ? guest_pointer(q->address + 16 * q->size, 4) : NULL;
	if (available)
		available[1] = next_u16();
}

// Send something from the other side of the network or channel
static void send_frame_to_guest(uint8_t operation)
{
	static const uint32_t interesting[] = {
	    ETH_HLEN,
	    1514,
	    1524,
	    65535,
	    MAX_FRAME_SIZE - 1,
	    MAX_FRAME_SIZE,
	    MAX_FRAME_SIZE + 1,
	    MAX_FRAME_SIZE + 13,
	    79000,
	};
	static uint8_t message[4 + MAX_FRAME_SENT];
	bool has_length = devices.list[OTHER_DEVICE].network.is_stream;
	uint8_t choice = next_u8();
	uint32_t length;
	if (operation & 16)
		length = next_u16();
	else
		length = choice < 90 ? interesting[choice % 9] : next_u8();
	uint32_t claimed_length = length;
	if (operation & 32)
		claimed_length = next_u8() & 1 ? next_u32() : length + next_u8() % 5 - 2;
	uint8_t *frame = message;
	if (has_length) {
		claimed_length = __builtin_bswap32(claimed_length);
		memcpy(message, &claimed_length, sizeof(claimed_length));
		frame += sizeof(claimed_length);
	}
	for (uint32_t i = 0; i < length; i++)
		frame[i] = i < 64 ? next_u8() : i;
	send(test_vm.peer_fd, message, frame - message + length, MSG_DONTWAIT | MSG_NOSIGNAL);
	run_device_thread();
}

static void access_any_address(uint8_t operation)
{
	uint64_t low = next_u32();
	uint64_t high = next_u8();
	uint64_t address = low | high << (operation & 64 ? 40 : 32);
	access_mmio(address, next_u32(), 1 << (operation >> 4 & 3), operation >> 7);
}

static void negotiate_features(int device)
{
	write_register(device, VIRTIO_MMIO_DRIVER_FEATURES_SEL, 0);
	write_register(device, VIRTIO_MMIO_DRIVER_FEATURES, next_u32());
	write_register(device, VIRTIO_MMIO_STATUS, ALL_STATUS_BITS);
}

static void notify_device(int device)
{
	write_register(device, VIRTIO_MMIO_QUEUE_NOTIFY, 0);
	if (device == OTHER_DEVICE)
		run_device_thread();
}

static void access_any_register(int device, uint8_t operation, bool is_write)
{
	uint64_t offset = next_u16() % DEVICE_REGISTERS_SIZE;
	uint32_t value = is_write ? next_u32() : 0;
	access_mmio(DEVICE_REGISTERS_START + device * DEVICE_REGISTERS_SIZE + offset, value,
		    1 << (operation >> 4 & 3), is_write);
}

// A list of free memory, with blocks that may be anywhere
static void send_free_list(void)
{
	uint32_t page = next_u8() % 48, count = next_u8(),
		 *list = guest_pointer(page * 4096ul, 4096);
	for (uint32_t i = 0; list && i < count; i++)
		list[1 + i] = next_u8() % 4 ? next_u8() | (uint32_t)next_u8() << 28 : next_u32();
	if (list)
		list[0] = count % 8 ? count : next_u32();
	access_port(FREE_LIST_PORT, page, 4, true);
}

static void access_any_port(uint8_t operation)
{
	uint16_t port = next_u16();
	if (port % 16 == 0) {
		send_free_list();
		return;
	}
	access_port(port, next_u32(), 1 << (operation >> 4) % 3, operation >> 7);
}

static void perform_operation(uint8_t operation)
{
	int device = operation >> 7;
	int queue = device ? operation >> 6 & 1 : 0;
	if (device && test_vm.has_channel)
		queue = 2 + (operation >> 4 & 3); // the queues that are in use
	switch (operation & 15) {
	case 0:
		access_any_register(device, operation, true);
		break;
	case 1:
		access_any_register(device, operation, false);
		break;
	case 2:
		write_to_ram();
		break;
	case 3:
		configure_queue(device, queue);
		break;
	case 4:
	case 5:
		if (device == DISK && (operation & 0x60) == 0x60)
			add_discard_request();
		else
			add_chain(device, queue);
		break;
	case 6:
		negotiate_features(device);
		break;
	case 8:
		if (test_vm.has_channel && operation & 16) // the client leaves
			shutdown(test_vm.peer_fd, SHUT_RDWR);
		notify_device(device);
		break;
	case 7:
		notify_device(device);
		break;
	case 9:
	case 10:
		if (test_vm.has_direct)
			act_as_client(operation);
		else
			send_frame_to_guest(operation);
		break;
	case 11:
		access_any_port(operation);
		break;
	case 12:
		access_port(UART_FIRST_PORT + (operation >> 4 & 7), next_u8(), 1, operation >> 7);
		break;
	case 13:
		lie_about_available_chains(device, queue);
		break;
	case 14:
		access_any_address(operation);
		break;
	case 15:
		run_device_thread();
		break;
	}
}

int LLVMFuzzerInitialize(int *argc, char ***argv)
{
	(void)argc;
	(void)argv;
	test_vm_initialize();
	return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	if (size < 4)
		return 0;
	input.next = data;
	input.end = data + size;
	test_vm_set_up(next_u8());
	for (int i = 0; input.next < input.end && i < MAX_OPERATIONS; i++) {
		replace_client_that_left();
		perform_operation(next_u8());
	}
	test_vm_tear_down();
	return 0;
}
