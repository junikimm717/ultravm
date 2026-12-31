// SPDX-License-Identifier: GPL-2.0-only
// A byte channel between a socket on the host and a program in the guest (-x).
#pragma once
#include "virtio.h"

#include <linux/virtio_console.h>

#define CONSOLE_FEATURES (FEATURE(VIRTIO_F_VERSION_1) | FEATURE(VIRTIO_CONSOLE_F_MULTIPORT))
#define CONSOLE_QUEUE_COUNT 6
#define MAX_CONTROL_MESSAGES 16

struct byte_channel {
	// Clients are accepted here, one at a time. -1: the VM ends when its client leaves.
	int listen_fd;
	// Waiting to be sent to the guest
	struct virtio_console_control messages[MAX_CONTROL_MESSAGES];
	int message_count;
	bool port_ready; // the driver in the guest has set up the port
	// Whether the next client may be let in. After a client that sent something has left, the
	// guest has to reopen the port first. Otherwise it could miss the change, and take the
	// bytes of the new client for the rest of what the old one was sending.
	bool may_accept;
	bool client_sent_data;
	uint16_t most_control_buffers; // the most that the guest ever had queued for our messages
	size_t sent_of_chain;          // how much of the guest's next chain the client already has
};
extern struct byte_channel byte_channel;

// `specification` is none, fd:N (a connected socket), listenfd:N or listen:PATH.
void virtio_console_add(const char *specification);
void virtio_console_connect(struct virtio_device *device, const char *specification);

uint32_t virtio_console_read_config(uint32_t offset);
void virtio_console_reset(void);

// Tell the guest whether a client is connected.
void virtio_console_announce_client(bool connected);

// Move bytes and control messages. Sets what the caller should wait for on the client's socket.
void virtio_console_process(struct virtio_device *device, bool *wants_input, bool *wants_output);

void *virtio_console_thread(void *device);
