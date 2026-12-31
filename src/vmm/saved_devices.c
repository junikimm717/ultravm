// SPDX-License-Identifier: GPL-2.0-only
// The state of the devices as it is in a snapshot.
#include "saved_devices.h"
#include "cmos.h"
#include "uart.h"
#include "util.h"
#include "virtio_blk.h"
#include "virtio_console.h"
#include "virtio_net.h"
#include "virtio_vsock.h"

#include <string.h>
#include <sys/eventfd.h>

_Static_assert(MAX_SAVED_PORTS == VSOCK_MAX_CONNECTIONS, "each connection needs a place");

static struct saved_device save_device(const struct virtio_device *device)
{
	struct saved_device saved = {
	    .type = device->type,
	    .status = device->status,
	    .interrupt_status = device->interrupt_status,
	    .selected_queue = device->selected_queue,
	    .offered_features_half = device->offered_features_half,
	    .accepted_features_half = device->accepted_features_half,
	    .offered_features = device->offered_features,
	    .accepted_features = device->accepted_features,
	    .sectors = device->disk.sectors,
	    .is_read_only = device->disk.read_only,
	    .mtu = device->network.mtu,
	};
	memcpy(saved.queues, device->queues, sizeof(saved.queues));
	memcpy(saved.mac, device->network.mac, sizeof(saved.mac));
	return saved;
}

static void save_serial_port(struct saved_devices *saved)
{
	const struct uart_registers *registers = &uart.registers;
	saved->ier = registers->ier;
	saved->lcr = registers->lcr;
	saved->mcr = registers->mcr;
	saved->scr = registers->scr;
	saved->dll = registers->dll;
	saved->dlm = registers->dlm;
	saved->fcr = registers->fcr;
	saved->transmit_empty_pending = registers->transmit_empty_pending;
	saved->has_serial_irq = registers->irq_level;
}

static void save_open_ports(struct saved_devices *saved)
{
	saved->open_port_count = 0;
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++)
		if (vsock.connections[i].host_port && vsock.connections[i].fd >= 0)
			saved->open_ports[saved->open_port_count++] =
			    vsock.connections[i].host_port;
	saved->next_host_port = vsock.next_host_port;
}

void devices_save(struct saved_devices *saved)
{
	saved->count = devices.count;
	for (int i = 0; i < devices.count; i++)
		saved->list[i] = save_device(&devices.list[i]);
	save_serial_port(saved);
	saved->cmos_index = cmos_index;
	saved->channel_port_ready = byte_channel.port_ready;
	saved->channel_may_accept = byte_channel.may_accept;
	save_open_ports(saved);
}

// ---- loading

static uint64_t possible_features(int type)
{
	switch (type) {
	case VIRTIO_ID_BLOCK:
		return DISK_FEATURES;
	case VIRTIO_ID_NET:
		return NETWORK_FEATURES | NETWORK_OFFLOAD_FEATURES;
	case VIRTIO_ID_CONSOLE:
		return CONSOLE_FEATURES;
	}
	return FEATURE(VIRTIO_F_VERSION_1);
}

static bool is_possible(const struct saved_device *saved)
{
	if (saved->offered_features & ~possible_features(saved->type) ||
	    saved->accepted_features & ~saved->offered_features)
		return false;
	for (int i = 0; i < MAX_QUEUES; i++)
		if (saved->queues[i].size > QUEUE_SIZE || saved->queues[i].ready > 1)
			return false;
	return true;
}

// Except for disks, there is only one of each kind, whose state is in global variables.
static bool are_possible(const struct saved_devices *saved)
{
	int networks = 0, channels = 0, direct = 0;
	if (saved->count > MAX_DEVICES || saved->open_port_count > MAX_SAVED_PORTS)
		return false;
	for (uint32_t i = 0; i < saved->count; i++) {
		const struct saved_device *device = &saved->list[i];
		networks += device->type == VIRTIO_ID_NET;
		channels += device->type == VIRTIO_ID_CONSOLE;
		direct += device->type == VIRTIO_ID_VSOCK;
		bool is_known = device->type == VIRTIO_ID_BLOCK || device->type == VIRTIO_ID_NET ||
				device->type == VIRTIO_ID_CONSOLE ||
				device->type == VIRTIO_ID_VSOCK;
		if (!is_known || !is_possible(device))
			return false;
	}
	return networks <= 1 && channels <= 1 && direct <= 1;
}

static void load_device(const struct saved_device *saved)
{
	struct virtio_device *device = virtio_add_device(saved->type, 0);
	device->offered_features = saved->offered_features;
	device->accepted_features = saved->accepted_features;
	device->offered_features_half = saved->offered_features_half;
	device->accepted_features_half = saved->accepted_features_half;
	device->status = saved->status;
	device->interrupt_status = saved->interrupt_status;
	device->selected_queue = saved->selected_queue;
	device->disk.sectors = saved->sectors;
	device->disk.read_only = saved->is_read_only;
	device->network.mtu = saved->mtu;
	memcpy(device->queues, saved->queues, sizeof(device->queues));
	memcpy(device->network.mac, saved->mac, sizeof(saved->mac));
	if (virtio_has_thread(device)) // it does not know what the guest wanted last
		eventfd_write(device->wake_fd, 1);
}

static void load_serial_port(const struct saved_devices *saved)
{
	uart.registers = (struct uart_registers){
	    .ier = saved->ier,
	    .lcr = saved->lcr,
	    .mcr = saved->mcr,
	    .scr = saved->scr,
	    .dll = saved->dll,
	    .dlm = saved->dlm,
	    .fcr = saved->fcr,
	    .transmit_empty_pending = saved->transmit_empty_pending,
	    .irq_level = saved->has_serial_irq,
	};
}

void devices_load(const struct saved_devices *saved)
{
	if (!are_possible(saved))
		die("the snapshot is damaged: no fastvm has such devices");
	for (uint32_t i = 0; i < saved->count; i++)
		load_device(&saved->list[i]);
	load_serial_port(saved);
	cmos_index = saved->cmos_index;
	byte_channel.port_ready = saved->channel_port_ready;
	byte_channel.may_accept = saved->channel_may_accept;
}
