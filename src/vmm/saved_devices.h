// SPDX-License-Identifier: GPL-2.0-only
// The state of the devices as it is in a snapshot: only what the guest has set up, and nothing that
// belongs to the process that wrote it.
//
// Such a file may have been written by a fastvm that its guest had taken over (see layers.h). So
// loading checks everything, like what comes from a guest.
#pragma once
#include "virtio.h"

#include <stdint.h>

#define MAX_SAVED_PORTS 64

struct saved_device {
	int32_t type;
	uint32_t status, interrupt_status, selected_queue;
	uint32_t offered_features_half, accepted_features_half;
	uint64_t offered_features, accepted_features;
	struct virtqueue queues[MAX_QUEUES];
	uint64_t sectors;
	uint32_t is_read_only;
	uint8_t mac[6];
	uint16_t mtu;
};

struct saved_devices {
	uint32_t count;
	struct saved_device list[MAX_DEVICES];
	uint8_t ier, lcr, mcr, scr, dll, dlm, fcr, transmit_empty_pending; // of the serial port
	uint8_t has_serial_irq;
	uint8_t cmos_index;
	uint8_t channel_port_ready, channel_may_accept;
	// Direct connections that were open. They do not exist in the copies
	uint32_t open_ports[MAX_SAVED_PORTS], open_port_count, next_host_port;
};

// The caller has stopped all devices.
void devices_save(struct saved_devices *saved);

// Fills in the table of devices, without anything on the host. Exits if the state is impossible.
void devices_load(const struct saved_devices *saved);
