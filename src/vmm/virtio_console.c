// SPDX-License-Identifier: GPL-2.0-only
// A byte channel between a socket on the host and a program in the guest (-x). It is a virtio
// console with a single port, which appears as /dev/vportNp1 and reads as end-of-file while no
// client is connected.
#define _GNU_SOURCE
#include "virtio_console.h"
#include "util.h"
#include "vm.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define PORT 1       // port 0 would be the console of the guest, which we do not provide
#define PORT_COUNT 2 // including port 0
#define READS_PER_ROUND 16

// Queues 0 and 1 belong to port 0. "Receive" and "transmit" are from the guest's point of view.
enum { CONTROL_RECEIVE_QUEUE = 2, CONTROL_TRANSMIT_QUEUE, DATA_RECEIVE_QUEUE, DATA_TRANSMIT_QUEUE };

struct byte_channel byte_channel = {.listen_fd = -1};

static bool must_wait(void)
{
	return errno == EAGAIN || errno == EINTR;
}

uint32_t virtio_console_read_config(uint32_t offset)
{
	return offset == offsetof(struct virtio_console_config, max_nr_ports) ? PORT_COUNT : 0;
}

void virtio_console_reset(void)
{
	byte_channel.message_count = 0;
	byte_channel.most_control_buffers = 0;
	byte_channel.port_ready = false;
	byte_channel.may_accept = false;
	byte_channel.sent_of_chain = 0;
}

static void queue_message(uint16_t event, uint16_t value)
{
	struct byte_channel *channel = &byte_channel;
	if (channel->message_count < MAX_CONTROL_MESSAGES)
		channel->messages[channel->message_count++] =
		    (struct virtio_console_control){.id = PORT, .event = event, .value = value};
}

void virtio_console_announce_client(bool connected)
{
	queue_message(VIRTIO_CONSOLE_PORT_OPEN, connected);
}

static void client_left(struct virtio_device *device)
{
	if (byte_channel.listen_fd < 0)
		vm_exit(0);
	close(device->fd);
	device->fd = -1;
	byte_channel.sent_of_chain = 0;
	if (byte_channel.client_sent_data)
		byte_channel.may_accept = false;
	byte_channel.client_sent_data = false;
	if (byte_channel.port_ready)
		virtio_console_announce_client(false);
}

static void handle_message(const struct virtio_device *device,
			   const struct virtio_console_control *message)
{
	if (!message->value)
		return;
	if (message->event == VIRTIO_CONSOLE_DEVICE_READY) {
		queue_message(VIRTIO_CONSOLE_PORT_ADD, 1);
	} else if (message->event == VIRTIO_CONSOLE_PORT_READY && message->id == PORT) {
		byte_channel.port_ready = true;
		virtio_console_announce_client(device->fd >= 0);
	} else if (message->event == VIRTIO_CONSOLE_PORT_OPEN && message->id == PORT) {
		byte_channel.may_accept = true;
	}
}

static void receive_messages(struct virtio_device *device)
{
	struct ring ring;
	if (!ring_open(&ring, &device->queues[CONTROL_TRANSMIT_QUEUE]))
		return;
	int done = 0;
	for (; done < QUEUE_SIZE && ring_has_chain(&ring, 0); done++) {
		struct chain chain;
		struct virtio_console_control message;
		ring_read_chain(&ring, 0, QUEUE_SIZE, &chain);
		if (chain.count > 0 && chain.segments[0].iov_len >= sizeof(message)) {
			memcpy(&message, chain.segments[0].iov_base, sizeof(message));
			handle_message(device, &message);
		}
		ring_finish_chain(&ring, &chain, 0);
	}
	if (done)
		ring_interrupt_guest(&ring, device);
}

// Returns whether the guest has dealt with everything we told it.
//
// The guest handles control messages in a worker, but data right away. Data that overtakes "client
// connected" looks to it like the last words of a client that is gone. It gives control buffers
// back once they have been dealt with, so data has to wait until it has as many of them queued as
// it ever had.
static bool send_messages(struct virtio_device *device)
{
	struct byte_channel *channel = &byte_channel;
	struct ring ring;
	if (!ring_open(&ring, &device->queues[CONTROL_RECEIVE_QUEUE]))
		return false;
	uint16_t buffers = __atomic_load_n(&ring.available[1], __ATOMIC_ACQUIRE) - ring.queue->next;
	if (buffers > channel->most_control_buffers && buffers <= ring.size)
		channel->most_control_buffers = buffers;
	bool settled = !channel->message_count && buffers >= channel->most_control_buffers;

	int done = 0;
	for (; done < channel->message_count && ring_has_chain(&ring, 0); done++) {
		struct chain chain;
		const size_t size = sizeof(channel->messages[done]);
		ring_read_chain(&ring, 0, QUEUE_SIZE, &chain);
		bool fits = chain.count > 0 && chain.segments[0].iov_len >= size;
		if (fits)
			memcpy(chain.segments[0].iov_base, &channel->messages[done], size);
		ring_finish_chain(&ring, &chain, fits ? size : 0);
	}
	if (done) {
		channel->message_count -= done;
		memmove(channel->messages, channel->messages + done,
			channel->message_count * sizeof(channel->messages[0]));
		ring_interrupt_guest(&ring, device);
	}
	return settled;
}

// Send what the client does not have yet of a chain. Returns false if it cannot take all of it now.
static bool send_chain_to_client(struct virtio_device *device, struct chain *chain)
{
	size_t skip = byte_channel.sent_of_chain;
	int first = 0;
	while (first < chain->count && skip >= chain->segments[first].iov_len)
		skip -= chain->segments[first++].iov_len;
	if (first >= chain->count || device->fd < 0)
		return true;
	struct iovec *rest = &chain->segments[first];
	rest->iov_base = (uint8_t *)rest->iov_base + skip;
	rest->iov_len -= skip;
	size_t length = 0;
	for (int i = first; i < chain->count; i++)
		length += chain->segments[i].iov_len;

	ssize_t sent = writev(device->fd, rest, chain->count - first);
	if (sent < 0 && must_wait())
		return false;
	if (sent < 0) {
		client_left(device);
		return true;
	}
	if ((size_t)sent < length) {
		byte_channel.sent_of_chain += sent;
		return false;
	}
	return true;
}

// Returns whether the client has to read before there can be more.
static bool send_to_client(struct virtio_device *device)
{
	struct ring ring;
	if (!ring_open(&ring, &device->queues[DATA_TRANSMIT_QUEUE]))
		return false;
	bool client_is_full = false;
	int done = 0;
	for (; done < QUEUE_SIZE && ring_has_chain(&ring, 0); done++) {
		struct chain chain;
		ring_read_chain(&ring, 0, QUEUE_SIZE, &chain);
		if (!send_chain_to_client(device, &chain)) {
			client_is_full = true;
			break;
		}
		byte_channel.sent_of_chain = 0;
		ring_finish_chain(&ring, &chain, 0);
	}
	if (done)
		ring_interrupt_guest(&ring, device);
	return client_is_full;
}

// Returns whether to wait for more from the client. If not, the guest has to supply buffers first,
// and will notify us.
static bool receive_from_client(struct virtio_device *device)
{
	struct ring ring;
	if (!ring_open(&ring, &device->queues[DATA_RECEIVE_QUEUE]))
		return false;
	bool client_is_silent = false;
	int done = 0;
	for (; done < READS_PER_ROUND && ring_has_chain(&ring, 0); done++) {
		struct chain chain;
		ssize_t received = 0;
		ring_read_chain(&ring, 0, QUEUE_SIZE, &chain);
		if (chain_length(&chain)) {
			received = readv(device->fd, chain.segments, chain.count);
			if (received < 0 && must_wait()) {
				client_is_silent = true;
				break;
			}
			if (received <= 0) {
				client_left(device);
				break;
			}
			byte_channel.client_sent_data = true;
		}
		ring_finish_chain(&ring, &chain, received);
	}
	if (done)
		ring_interrupt_guest(&ring, device);
	return device->fd >= 0 && (client_is_silent || done == READS_PER_ROUND);
}

static void process_queues(struct virtio_device *device, bool *wants_input, bool *wants_output)
{
	receive_messages(device);
	bool settled = send_messages(device);
	*wants_output = send_to_client(device);
	*wants_input = false;
	if (byte_channel.port_ready && settled && device->fd >= 0)
		*wants_input = receive_from_client(device);
}

void virtio_console_process(struct virtio_device *device, bool *wants_input, bool *wants_output)
{
	*wants_input = false;
	*wants_output = false;
	pthread_mutex_lock(&device->lock);
	if (device->status & VIRTIO_CONFIG_S_DRIVER_OK) {
		bool had_client = device->fd >= 0;
		process_queues(device, wants_input, wants_output);
		// If the client turned out to be gone, the guest has to be told before the thread
		// sleeps. Otherwise it would never reopen the port, and nobody else would be let
		// in. Once is enough: if the guest has no buffer for the message, it notifies us
		// when it has one.
		if (had_client && device->fd < 0)
			process_queues(device, wants_input, wants_output);
	}
	pthread_mutex_unlock(&device->lock);
}

static void accept_client(struct virtio_device *device)
{
	int fd = accept4(byte_channel.listen_fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	if (fd < 0)
		return;
	pthread_mutex_lock(&device->lock);
	device->fd = fd;
	byte_channel.sent_of_chain = 0;
	if (byte_channel.port_ready)
		virtio_console_announce_client(true);
	pthread_mutex_unlock(&device->lock);
}

void *virtio_console_thread(void *argument)
{
	struct virtio_device *device = argument;
	bool wants_input, wants_output;
	for (;;) {
		virtio_console_process(device, &wants_input, &wants_output);
		bool may_accept = device->fd < 0 && byte_channel.may_accept;
		struct pollfd events[3] = {
		    {.fd = device->wake_fd, .events = POLLIN},
		    {.fd = device->fd,
		     .events = (wants_input ? POLLIN : 0) | (wants_output ? POLLOUT : 0)},
		    {.fd = may_accept ? byte_channel.listen_fd : -1, .events = POLLIN},
		};
		if (poll(events, 3, -1) <= 0)
			continue;
		if (events[0].revents) {
			eventfd_t count;
			eventfd_read(device->wake_fd, &count);
		}
		// This is noticed even while the guest is not reading
		if (events[1].revents & (POLLHUP | POLLERR | POLLNVAL)) {
			pthread_mutex_lock(&device->lock);
			client_left(device);
			pthread_mutex_unlock(&device->lock);
		} else if (events[2].revents) {
			accept_client(device);
		}
	}
	return NULL;
}

static int listen_on(const char *path)
{
	struct sockaddr_un address;
	int fd = unix_socket(path, &address);
	mode_t old_mask = umask(077);
	if (bind(fd, (struct sockaddr *)&address, sizeof(address)) || listen(fd, 8))
		die_errno("cannot listen on %s", path);
	umask(old_mask);
	return fd;
}

static int inherited_stream_socket(const char *specification, const char *number)
{
	int fd = parse_inherited_fd(number);
	int type;
	socklen_t length = sizeof(type);
	if (fd < 0 || getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) || type != SOCK_STREAM)
		die("-x %s: this is not an open stream socket", specification);
	CHECK(fcntl(fd, F_SETFL, O_RDWR | O_NONBLOCK));
	return fd;
}

void virtio_console_connect(struct virtio_device *device, const char *specification)
{
	device->fd = -1;
	if (!strcmp(specification, "none"))
		return;
	if (!strncmp(specification, "listen:", 7))
		byte_channel.listen_fd = listen_on(specification + 7);
	else if (!strncmp(specification, "listenfd:", 9))
		byte_channel.listen_fd = inherited_stream_socket(specification, specification + 9);
	else if (!strncmp(specification, "fd:", 3))
		device->fd = inherited_stream_socket(specification, specification + 3);
	else
		die("unknown kind of channel '%s' for -x", specification);
}

void virtio_console_add(const char *specification)
{
	struct virtio_device *device =
	    virtio_add_device(VIRTIO_ID_CONSOLE, FEATURE(VIRTIO_CONSOLE_F_MULTIPORT));
	virtio_console_connect(device, specification);
}
