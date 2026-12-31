// SPDX-License-Identifier: GPL-2.0-only
// The network card of the VM.
#pragma once
#include "virtio.h"

#include <linux/if_ether.h>
#include <linux/virtio_net.h>
#include <stddef.h>

#define NETWORK_QUEUE_COUNT 2

// All that the card may offer to the guest. The second group needs a tap device.
#define NETWORK_FEATURES                                                                           \
	(FEATURE(VIRTIO_F_VERSION_1) | FEATURE(VIRTIO_NET_F_MAC) |                                 \
	 FEATURE(VIRTIO_NET_F_MRG_RXBUF) | FEATURE(VIRTIO_NET_F_MTU))
#define NETWORK_OFFLOAD_FEATURES                                                                   \
	(FEATURE(VIRTIO_NET_F_CSUM) | FEATURE(VIRTIO_NET_F_GUEST_CSUM) |                           \
	 FEATURE(VIRTIO_NET_F_GUEST_TSO4) | FEATURE(VIRTIO_NET_F_GUEST_TSO6) |                     \
	 FEATURE(VIRTIO_NET_F_HOST_TSO4) | FEATURE(VIRTIO_NET_F_HOST_TSO6))

// Every frame in the rings starts with this header, which describes checksums and segmentation.
#define NET_HEADER_SIZE sizeof(struct virtio_net_hdr_v1)
#define MAX_FRAME_SIZE                                                                             \
	(65535 + ETH_HLEN + 4) // the largest IP packet, with Ethernet header and VLAN tag

// The way to the outside. At most one device can have it at a time.
struct network_link {
	bool is_down;              // the other end is gone; the guest just sees silence
	uint8_t stream[256 << 10]; // bytes from a stream socket that are not yet cut into frames
	size_t stream_start, stream_end;
	uint8_t frame[NET_HEADER_SIZE + MAX_FRAME_SIZE]; // waits until the guest supplies buffers
	size_t frame_length;                             // 0: none is waiting
};
extern struct network_link network_link;

uint32_t virtio_net_read_config(const struct virtio_device *device, uint32_t offset);

// Tell the tap device which kinds of unfinished packets the guest is able to receive.
void virtio_net_apply_offloads(struct virtio_device *device);

// Move some frames in both directions. Returns true if there may be more to do right away. Sets
// `wants_input` if a frame from outside could be passed on now.
bool virtio_net_process(struct virtio_device *device, bool *wants_input);

void *virtio_net_thread(void *device);
