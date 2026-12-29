// SPDX-License-Identifier: GPL-2.0-only
// The network card of the VM. A thread moves frames between the rings and the host.
//
// That is either a tap device, where frames keep their virtio header, so that offloads pass
// straight through, or a stream socket with the protocol that passt and QEMU use: each frame
// follows its length, a 32-bit big-endian number.
#define _GNU_SOURCE
#include "virtio_net.h"
#include "egress_filter.h"

#include <errno.h>
#include <linux/if_tun.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define LENGTH_SIZE sizeof(uint32_t)
#define FRAMES_PER_ROUND 64

enum { RECEIVE_QUEUE, TRANSMIT_QUEUE };
enum delivery { FRAME_DONE, NEEDS_BUFFERS };

struct network_link network_link;

uint32_t virtio_net_read_config(const struct virtio_device *device, uint32_t offset)
{
	const uint8_t *mac = device->network.mac;
	switch (offset) {
	case offsetof(struct virtio_net_config, mac):
		return mac[0] | mac[1] << 8 | mac[2] << 16 | (uint32_t)mac[3] << 24;
	case offsetof(struct virtio_net_config, mac) + 4:
		return mac[4] | mac[5] << 8;
	case offsetof(struct virtio_net_config, mtu) - 2:
		return (uint32_t)device->network.mtu << 16;
	}
	return 0;
}

void virtio_net_apply_offloads(struct virtio_device *device)
{
	if (device->network.is_stream)
		return;
	uint64_t features = device->accepted_features;
	unsigned offloads = 0;
	if (features & FEATURE(VIRTIO_NET_F_GUEST_CSUM)) {
		offloads = TUN_F_CSUM;
		if (features & FEATURE(VIRTIO_NET_F_GUEST_TSO4))
			offloads |= TUN_F_TSO4;
		if (features & FEATURE(VIRTIO_NET_F_GUEST_TSO6))
			offloads |= TUN_F_TSO6;
	}
	ioctl(device->fd, TUNSETOFFLOAD, offloads);
}

// ---- from the outside to the guest

static bool fetch_frame_from_tap(int fd)
{
	struct network_link *link = &network_link;
	ssize_t length = read(fd, link->frame, sizeof(link->frame));
	if (length > (ssize_t)NET_HEADER_SIZE)
		link->frame_length = length;
	else if (length == 0)
		link->is_down = true;
	else if (length < 0 && errno != EAGAIN && errno != EINTR && errno != EIO)
		link->is_down = true; // EIO only means that the interface is not up at the moment
	return link->frame_length;
}

// Cut the next frame out of the received bytes, if it is complete.
static bool take_frame_from_stream(void)
{
	struct network_link *link = &network_link;
	size_t available = link->stream_end - link->stream_start;
	const uint8_t *next = link->stream + link->stream_start;
	uint32_t length;
	if (available < LENGTH_SIZE)
		return false;
	memcpy(&length, next, LENGTH_SIZE);
	length = __builtin_bswap32(length);
	if (length < ETH_HLEN || length > MAX_FRAME_SIZE) {
		fprintf(stderr, "fastvm: bad frame length from the network backend, "
				"the network is down\n");
		link->is_down = true;
		return false;
	}
	if (available < LENGTH_SIZE + length)
		return false;
	memset(link->frame, 0, NET_HEADER_SIZE);
	memcpy(link->frame + NET_HEADER_SIZE, next + LENGTH_SIZE, length);
	link->stream_start += LENGTH_SIZE + length;
	link->frame_length = NET_HEADER_SIZE + length;
	return true;
}

static bool receive_stream(int fd)
{
	struct network_link *link = &network_link;
	if (link->stream_start) { // make room at the end
		link->stream_end -= link->stream_start;
		memmove(link->stream, link->stream + link->stream_start, link->stream_end);
		link->stream_start = 0;
	}
	ssize_t length = recv(fd, link->stream + link->stream_end,
			      sizeof(link->stream) - link->stream_end, MSG_DONTWAIT);
	if (length == 0 || (length < 0 && errno != EAGAIN && errno != EINTR)) {
		fprintf(stderr, "fastvm: the network backend went away\n");
		link->is_down = true;
	}
	if (length <= 0)
		return false;
	link->stream_end += length;
	return true;
}

// Get the next frame, with its header, into network_link.frame.
static bool fetch_frame(struct virtio_device *device)
{
	if (network_link.frame_length)
		return true;
	if (network_link.is_down)
		return false;
	if (!device->network.is_stream)
		return fetch_frame_from_tap(device->fd);
	while (!take_frame_from_stream())
		if (network_link.is_down || !receive_stream(device->fd))
			return false;
	return true;
}

// Copy as much of the waiting frame as fits. Returns the number of bytes.
static size_t fill_chain(const struct chain *chain, size_t frame_offset)
{
	size_t copied = 0;
	size_t left = network_link.frame_length - frame_offset;
	for (int i = 0; i < chain->count && left; i++) {
		size_t length = chain->segments[i].iov_len;
		if (length > left)
			length = left;
		memcpy(chain->segments[i].iov_base, network_link.frame + frame_offset + copied,
		       length);
		copied += length;
		left -= length;
	}
	return copied;
}

// Pass the waiting frame to the guest, or drop it if the guest does not supply sensible buffers.
static enum delivery deliver_frame(struct virtio_device *device, struct ring *ring)
{
	bool may_use_many = device->accepted_features & FEATURE(VIRTIO_NET_F_MRG_RXBUF);
	size_t offset = 0;
	uint16_t used_buffers = 0;
	uint8_t *buffer_count = NULL; // in the header, filled in once the number is known
	while (offset < network_link.frame_length) {
		if (used_buffers == ring->size) { // the frame will never fit
			network_link.frame_length = 0;
			return FRAME_DONE;
		}
		if (!ring_has_chain(ring, used_buffers))
			return NEEDS_BUFFERS;
		struct chain chain;
		ring_read_chain(ring, used_buffers, QUEUE_SIZE, &chain);
		if (used_buffers == 0) {
			if (chain.count < 1 || chain.segments[0].iov_len < NET_HEADER_SIZE) {
				ring_finish_chain(ring, &chain, 0);
				network_link.frame_length = 0;
				return FRAME_DONE;
			}
			buffer_count = (uint8_t *)chain.segments[0].iov_base +
				       offsetof(struct virtio_net_hdr_v1, num_buffers);
		}
		size_t copied = fill_chain(&chain, offset);
		offset += copied;
		ring_set_used(ring, used_buffers++, chain.head, copied);
		if (!may_use_many)
			break;
	}
	uint16_t count = offset < network_link.frame_length ? 1 : used_buffers;
	memcpy(buffer_count, &count, sizeof(count));
	ring_publish(ring, used_buffers);
	network_link.frame_length = 0;
	return FRAME_DONE;
}

// Returns true if there may be more. `starved` is set if the guest has to supply buffers first.
static bool receive_frames(struct virtio_device *device, struct ring *ring, bool *starved)
{
	int done = 0;
	ring_silence_guest(ring, true);
	while (done < FRAMES_PER_ROUND && fetch_frame(device)) {
		if (deliver_frame(device, ring) == NEEDS_BUFFERS) {
			// Ask to be notified, then look again: some may have arrived in between
			ring_silence_guest(ring, false);
			if (deliver_frame(device, ring) == NEEDS_BUFFERS) {
				*starved = true;
				break;
			}
			ring_silence_guest(ring, true);
		}
		done++;
	}
	if (done)
		ring_interrupt_guest(ring, device);
	return done == FRAMES_PER_ROUND;
}

// ---- from the guest to the outside

static void send_to_stream(int fd, const uint8_t *data, size_t length)
{
	while (length) {
		ssize_t sent = send(fd, data, length, MSG_NOSIGNAL);
		if (sent >= 0) {
			data += sent;
			length -= sent;
		} else if (errno != EINTR) {
			network_link.is_down = true;
			return;
		}
	}
}

// Copy a frame without its virtio header. Returns its length.
static size_t copy_frame(const struct chain *chain, uint8_t *target)
{
	size_t to_skip = NET_HEADER_SIZE, copied = 0;
	for (int i = 0; i < chain->count; i++) {
		size_t length = chain->segments[i].iov_len;
		size_t skipped = to_skip < length ? to_skip : length;
		to_skip -= skipped;
		length -= skipped;
		memcpy(target + copied, (uint8_t *)chain->segments[i].iov_base + skipped, length);
		copied += length;
	}
	return copied;
}

static void send_frame(struct virtio_device *device, const struct chain *chain)
{
	static uint8_t message[LENGTH_SIZE + MAX_FRAME_SIZE];
	uint64_t length = chain_length(chain);
	if (network_link.is_down)
		return;
	if (length < NET_HEADER_SIZE + ETH_HLEN || length > NET_HEADER_SIZE + MAX_FRAME_SIZE)
		return;
	if (!device->network.is_stream) {
		if (writev(device->fd, chain->segments, chain->count) < 0) {
			// a tap that is full or down drops frames, like a wire
		}
		return;
	}
	uint8_t *frame = message + LENGTH_SIZE;
	size_t frame_length = copy_frame(chain, frame);
	uint32_t length_field = __builtin_bswap32(frame_length);
	memcpy(message, &length_field, LENGTH_SIZE);
	// This looks at our copy of the frame, which the guest cannot change any more
	if (egress_filter.enabled && !egress_allows(frame, frame_length))
		return;
	send_to_stream(device->fd, message, LENGTH_SIZE + frame_length);
}

// Returns true if there is more to send.
static bool transmit_frames(struct virtio_device *device, struct ring *ring)
{
	// passt acknowledges TCP data when it sees traffic, or else on a 10 ms timer. If it gets
	// bursts (or jumbo frames), it is left waiting for the timer whenever the receiver is the
	// bottleneck. So feed it one frame at a time.
	const int burst = device->network.is_stream ? 1 : FRAMES_PER_ROUND;
	int done = 0;
	ring_silence_guest(ring, true);
	for (; done < burst && ring_has_chain(ring, 0); done++) {
		struct chain chain;
		ring_read_chain(ring, 0, QUEUE_SIZE, &chain);
		if (chain.count > 0)
			send_frame(device, &chain);
		ring_finish_chain(ring, &chain, 0);
	}
	if (done)
		ring_interrupt_guest(ring, device);
	ring_silence_guest(ring, false);
	return ring_has_chain(ring, 0);
}

// ---- both

bool virtio_net_process(struct virtio_device *device, bool *wants_input)
{
	bool more = false;
	struct ring ring;
	*wants_input = false;
	pthread_mutex_lock(&device->lock);
	if (device->status & VIRTIO_CONFIG_S_DRIVER_OK) {
		if (ring_open(&ring, &device->queues[TRANSMIT_QUEUE]))
			more = transmit_frames(device, &ring);
		if (ring_open(&ring, &device->queues[RECEIVE_QUEUE])) {
			bool starved = false;
			more |= receive_frames(device, &ring, &starved);
			*wants_input = !starved;
		}
	} else {
		network_link.frame_length = 0;
	}
	pthread_mutex_unlock(&device->lock);
	return more;
}

void *virtio_net_thread(void *argument)
{
	struct virtio_device *device = argument;
	bool wants_input;
	for (;;) {
		if (virtio_net_process(device, &wants_input))
			continue;
		struct pollfd events[2] = {
		    {.fd = device->wake_fd, .events = POLLIN},
		    {.fd = network_link.is_down ? -1 : device->fd,
		     .events = wants_input ? POLLIN : 0},
		};
		if (poll(events, 2, -1) <= 0)
			continue;
		if (events[0].revents) {
			eventfd_t count;
			eventfd_read(device->wake_fd, &count);
		}
		if (events[1].revents & (POLLHUP | POLLERR | POLLNVAL) &&
		    !(events[1].revents & POLLIN))
			network_link.is_down = true;
	}
	return NULL;
}
