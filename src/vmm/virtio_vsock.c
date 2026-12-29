// SPDX-License-Identifier: GPL-2.0-only
// Direct connections from the host to a program in the guest, without a network (-V).
//
// Clients connect to a Unix socket on the host. For each one we open a connection to a fixed port
// in the guest, where the agent listens, and pass bytes on. What they mean is between those two.
// The guest cannot open connections: whatever it tries is answered with a reset.
//
// The guest may send lies in every packet. Each is copied once, and checked against what we know
// ourselves. A connection that breaks the rules ends, and the others go on.
#define _GNU_SOURCE
#include "virtio_vsock.h"
#include "util.h"
#include "vm.h"

#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#define HOST_ADDRESS 2 // fixed by the standard
#define GUEST_ADDRESS 3
#define FIRST_HOST_PORT 0x10000
#define HEADER_SIZE sizeof(struct virtio_vsock_hdr)

enum { TELL_REQUEST = 1, TELL_CREDIT = 2, TELL_DONE = 4 };

// From the guest's point of view. A third queue is for events, of which we have none.
enum { RECEIVE_QUEUE, TRANSMIT_QUEUE };

struct vsock vsock;

static bool must_wait(void)
{
	return errno == EAGAIN || errno == EINTR;
}

uint32_t virtio_vsock_read_config(uint32_t offset)
{
	return offset == offsetof(struct virtio_vsock_config, guest_cid) ? GUEST_ADDRESS : 0;
}

void virtio_vsock_reset(void)
{
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++) {
		if (vsock.connections[i].fd >= 0)
			close(vsock.connections[i].fd);
		vsock.connections[i].fd = -1;
	}
	vsock.reset_count = 0;
}

bool virtio_vsock_add_client(int fd)
{
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++) {
		struct vsock_connection *connection = &vsock.connections[i];
		if (connection->fd >= 0)
			continue;
		memset(connection, 0, offsetof(struct vsock_connection, buffer));
		connection->fd = fd;
		connection->host_port = vsock.next_host_port++;
		connection->to_tell = TELL_REQUEST;
		connection->client_has_input = true; // look once
		return true;
	}
	return false;
}

static struct vsock_connection *find_connection(uint32_t host_port)
{
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++) {
		struct vsock_connection *connection = &vsock.connections[i];
		if (connection->fd >= 0 && connection->host_port == host_port)
			return connection;
	}
	return NULL;
}

static void queue_reset(uint32_t guest_port, uint32_t host_port)
{
	if (vsock.reset_count < VSOCK_MAX_RESETS)
		vsock.resets[vsock.reset_count++] = (struct vsock_reset){guest_port, host_port};
}

static void end_connection(struct vsock_connection *connection, bool tell_guest)
{
	if (tell_guest)
		queue_reset(VSOCK_AGENT_PORT, connection->host_port);
	close(connection->fd);
	connection->fd = -1;
}

// ---- from the guest to the client

static uint32_t waiting_bytes(const struct vsock_connection *connection)
{
	return connection->received - connection->passed_on;
}

// Copies the payload, which starts behind the header, to the buffer. The caller has checked that
// there is that much of it, and room for it.
static void keep_payload(struct vsock_connection *connection, const struct chain *chain,
			 uint32_t length)
{
	size_t to_skip = HEADER_SIZE;
	for (int i = 0; i < chain->count && length; i++) {
		const uint8_t *source = chain->segments[i].iov_base;
		size_t available = chain->segments[i].iov_len;
		size_t skipped = to_skip < available ? to_skip : available;
		to_skip -= skipped;
		source += skipped;
		available -= skipped;
		while (available && length) {
			uint32_t position = connection->received % VSOCK_BUFFER_SIZE;
			uint32_t part = VSOCK_BUFFER_SIZE - position;
			if (part > length)
				part = length;
			if (part > available)
				part = available;
			memcpy(connection->buffer + position, source, part);
			connection->received += part;
			source += part;
			available -= part;
			length -= part;
		}
	}
}

static void receive_payload(struct vsock_connection *connection, const struct chain *chain,
			    uint32_t length)
{
	bool is_there = length <= chain_length(chain) - HEADER_SIZE;
	bool fits = length <= VSOCK_BUFFER_SIZE - waiting_bytes(connection);
	if (!connection->is_open || connection->guest_is_done || !is_there || !fits) {
		end_connection(connection, true);
		return;
	}
	if (connection->client_is_gone) { // as if it had taken them, so that the guest can go on
		connection->received += length;
		connection->passed_on += length;
		return;
	}
	keep_payload(connection, chain, length);
}

// The guest gives up. But if it had said before that it is done, what it sent until then is
// complete, and a slow client must still get it: Linux does this when we take more than 8 seconds.
static void handle_reset(struct vsock_connection *connection)
{
	if (!connection->guest_is_done || !waiting_bytes(connection)) {
		end_connection(connection, false);
		return;
	}
	connection->guest_is_gone = true;
	connection->guest_has_reset = true;
}

static void handle_packet(const struct virtio_vsock_hdr *header, const struct chain *chain)
{
	if (header->src_cid != GUEST_ADDRESS || header->dst_cid != HOST_ADDRESS)
		return;
	struct vsock_connection *connection = find_connection(header->dst_port);
	if (!connection || header->src_port != VSOCK_AGENT_PORT ||
	    header->type != VIRTIO_VSOCK_TYPE_STREAM) {
		if (header->op != VIRTIO_VSOCK_OP_RST)
			queue_reset(header->src_port, header->dst_port);
		return;
	}
	connection->guest_taken = header->fwd_cnt;
	connection->guest_buffer_size = header->buf_alloc;
	switch (header->op) {
	case VIRTIO_VSOCK_OP_RESPONSE:
		connection->is_open = true;
		break;
	case VIRTIO_VSOCK_OP_RW:
		receive_payload(connection, chain, header->len);
		break;
	case VIRTIO_VSOCK_OP_SHUTDOWN:
		connection->guest_is_done |= !!(header->flags & VIRTIO_VSOCK_SHUTDOWN_SEND);
		connection->guest_is_gone |= !!(header->flags & VIRTIO_VSOCK_SHUTDOWN_RCV);
		break;
	case VIRTIO_VSOCK_OP_CREDIT_UPDATE:
		break;
	case VIRTIO_VSOCK_OP_CREDIT_REQUEST:
		connection->to_tell |= TELL_CREDIT;
		break;
	case VIRTIO_VSOCK_OP_RST:
		handle_reset(connection);
		break;
	default:
		end_connection(connection, true);
	}
}

static void receive_from_guest(struct virtio_device *device)
{
	struct ring ring;
	if (!ring_open(&ring, &device->queues[TRANSMIT_QUEUE]))
		return;
	int done = 0;
	for (; done < QUEUE_SIZE && ring_has_chain(&ring, 0); done++) {
		struct chain chain;
		struct virtio_vsock_hdr header;
		ring_read_chain(&ring, 0, QUEUE_SIZE, &chain);
		if (chain.count > 0 && chain.segments[0].iov_len >= HEADER_SIZE) {
			memcpy(&header, chain.segments[0].iov_base, HEADER_SIZE);
			handle_packet(&header, &chain);
		}
		ring_finish_chain(&ring, &chain, 0);
	}
	if (done)
		ring_interrupt_guest(&ring, device);
	if (done == QUEUE_SIZE)
		eventfd_write(device->wake_fd, 1); // there may be more
}

static void pass_on_to_client(struct vsock_connection *connection)
{
	while (waiting_bytes(connection)) {
		uint32_t position = connection->passed_on % VSOCK_BUFFER_SIZE;
		uint32_t part = VSOCK_BUFFER_SIZE - position;
		if (part > waiting_bytes(connection))
			part = waiting_bytes(connection);
		ssize_t written = write(connection->fd, connection->buffer + position, part);
		if (written < 0 && must_wait())
			break;
		if (written < 0) {
			connection->client_is_gone = true;
			connection->passed_on = connection->received;
			break;
		}
		connection->passed_on += written;
	}
	if (connection->passed_on - connection->passed_on_told >= VSOCK_BUFFER_SIZE / 2)
		connection->to_tell |= TELL_CREDIT;
	if (connection->guest_is_done && !waiting_bytes(connection) &&
	    !connection->client_knows_end) {
		shutdown(connection->fd, SHUT_WR);
		connection->client_knows_end = true;
	}
}

// ---- from the client to the guest

// How much the guest can take. If its numbers contradict ours, that is nothing.
static uint32_t guest_credit(const struct vsock_connection *connection)
{
	uint32_t on_the_way = connection->sent - connection->guest_taken;
	if (on_the_way >= connection->guest_buffer_size)
		return 0;
	return connection->guest_buffer_size - on_the_way;
}

static bool may_read_client(const struct vsock_connection *connection)
{
	return connection->fd >= 0 && connection->is_open && !connection->client_is_done &&
	       !connection->guest_is_gone && guest_credit(connection);
}

// Reads directly into the guest's buffer, behind the header. Returns the length, or 0 if there was
// nothing.
static uint32_t read_client(struct vsock_connection *connection, const struct chain *chain)
{
	struct iovec space[QUEUE_SIZE];
	uint32_t left = guest_credit(connection), room = 0;
	int count = 0;
	for (int i = 0; i < chain->count && left; i++) {
		struct iovec part = chain->segments[i];
		if (i == 0) {
			part.iov_base = (uint8_t *)part.iov_base + HEADER_SIZE;
			part.iov_len -= HEADER_SIZE;
		}
		if (part.iov_len > left)
			part.iov_len = left;
		left -= part.iov_len;
		room += part.iov_len;
		space[count++] = part;
	}
	if (!room) // reading nothing would look like the end
		return 0;
	ssize_t length = readv(connection->fd, space, count);
	if (length < 0 && must_wait()) {
		connection->client_has_input = false;
		return 0;
	}
	if (length <= 0) {
		connection->client_is_done = true;
		connection->to_tell |= TELL_DONE;
		return 0;
	}
	connection->sent += length;
	return length;
}

static struct virtio_vsock_hdr make_header(uint32_t guest_port, uint32_t host_port, uint16_t op)
{
	return (struct virtio_vsock_hdr){
	    .src_cid = HOST_ADDRESS,
	    .dst_cid = GUEST_ADDRESS,
	    .src_port = host_port,
	    .dst_port = guest_port,
	    .type = VIRTIO_VSOCK_TYPE_STREAM,
	    .op = op,
	};
}

static struct virtio_vsock_hdr take_news(struct vsock_connection *connection)
{
	struct virtio_vsock_hdr header =
	    make_header(VSOCK_AGENT_PORT, connection->host_port, VIRTIO_VSOCK_OP_CREDIT_UPDATE);
	if (connection->to_tell & TELL_REQUEST) {
		header.op = VIRTIO_VSOCK_OP_REQUEST;
		connection->to_tell &= ~TELL_REQUEST;
	} else if (connection->to_tell & TELL_DONE) {
		header.op = VIRTIO_VSOCK_OP_SHUTDOWN;
		header.flags = VIRTIO_VSOCK_SHUTDOWN_SEND;
		connection->to_tell &= ~TELL_DONE;
	}
	connection->to_tell &= ~TELL_CREDIT; // every packet says that
	return header;
}

// Makes the next packet, with its payload already in the chain. Returns false if there is none.
static bool next_packet(const struct chain *chain, struct virtio_vsock_hdr *header)
{
	if (vsock.reset_count) {
		const struct vsock_reset *reset = &vsock.resets[--vsock.reset_count];
		*header = make_header(reset->guest_port, reset->host_port, VIRTIO_VSOCK_OP_RST);
		return true;
	}
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++) {
		int turn = (vsock.next_turn + i) % VSOCK_MAX_CONNECTIONS;
		struct vsock_connection *connection = &vsock.connections[turn];
		uint32_t length = 0;
		if (connection->fd < 0 || connection->guest_has_reset)
			continue;
		if (!connection->to_tell && connection->client_has_input &&
		    may_read_client(connection))
			length = read_client(connection, chain);
		if (!length && !connection->to_tell)
			continue;
		if (length) {
			*header = make_header(VSOCK_AGENT_PORT, connection->host_port,
					      VIRTIO_VSOCK_OP_RW);
			header->len = length;
		} else {
			*header = take_news(connection);
		}
		header->buf_alloc = VSOCK_BUFFER_SIZE;
		header->fwd_cnt = connection->passed_on;
		connection->passed_on_told = connection->passed_on;
		vsock.next_turn = turn + 1;
		return true;
	}
	return false;
}

static void send_to_guest(struct virtio_device *device)
{
	struct ring ring;
	if (!ring_open(&ring, &device->queues[RECEIVE_QUEUE]))
		return;
	int done = 0;
	for (; done < QUEUE_SIZE && ring_has_chain(&ring, 0); done++) {
		struct chain chain;
		struct virtio_vsock_hdr header;
		ring_read_chain(&ring, 0, QUEUE_SIZE, &chain);
		if (chain.count < 1 || chain.segments[0].iov_len < HEADER_SIZE) {
			ring_finish_chain(&ring, &chain, 0);
			continue;
		}
		if (!next_packet(&chain, &header))
			break;
		memcpy(chain.segments[0].iov_base, &header, HEADER_SIZE);
		ring_finish_chain(&ring, &chain, HEADER_SIZE + header.len);
	}
	if (done)
		ring_interrupt_guest(&ring, device);
	if (done == QUEUE_SIZE)
		eventfd_write(device->wake_fd, 1); // there may be more
}

// ---- both

// Once nothing can flow in either direction any more
static bool is_over(const struct vsock_connection *connection)
{
	if (connection->client_is_gone && !connection->is_open)
		return true; // or a guest that never accepts could use up all places
	if (connection->guest_has_reset)
		return !waiting_bytes(connection);
	bool nothing_to_client = connection->guest_is_done || connection->client_is_gone;
	bool nothing_to_guest = connection->client_is_done || connection->guest_is_gone;
	return nothing_to_client && nothing_to_guest && !connection->to_tell &&
	       !waiting_bytes(connection);
}

// Only as many as we can tell the guest about. The others have to wait for the next time.
static void end_finished_connections(void)
{
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++) {
		struct vsock_connection *connection = &vsock.connections[i];
		if (vsock.reset_count == VSOCK_MAX_RESETS)
			return;
		if (connection->fd >= 0 && is_over(connection))
			end_connection(connection, !connection->guest_has_reset);
	}
}

void virtio_vsock_process(struct virtio_device *device)
{
	pthread_mutex_lock(&device->lock);
	if (device->status & VIRTIO_CONFIG_S_DRIVER_OK) {
		receive_from_guest(device);
		for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++) {
			if (vsock.connections[i].fd >= 0)
				pass_on_to_client(&vsock.connections[i]);
		}
		send_to_guest(device);
		end_finished_connections();
		if (vsock.reset_count) {
			bool may_be_more = vsock.reset_count == VSOCK_MAX_RESETS;
			send_to_guest(device);
			if (may_be_more && vsock.reset_count < VSOCK_MAX_RESETS)
				eventfd_write(device->wake_fd, 1);
		}
	}
	pthread_mutex_unlock(&device->lock);
}

bool virtio_vsock_wants(const struct vsock_connection *connection, short *events)
{
	*events = 0;
	if (connection->fd < 0)
		return false;
	if (waiting_bytes(connection))
		*events |= POLLOUT;
	if (!connection->client_has_input && may_read_client(connection))
		*events |= POLLIN;
	// Even without events, poll() reports a client that has left, and would do so again at once
	return *events || !connection->client_is_gone;
}

void virtio_vsock_note(struct vsock_connection *connection, short events)
{
	if (events & (POLLHUP | POLLERR | POLLNVAL)) {
		connection->client_is_gone = true;
		connection->passed_on = connection->received;
	}
	if (events & (POLLIN | POLLHUP | POLLERR | POLLNVAL))
		connection->client_has_input = true;
}

static bool has_free_place(void)
{
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++) {
		if (vsock.connections[i].fd < 0)
			return true;
	}
	return false;
}

static void accept_client(const struct virtio_device *device)
{
	int fd = accept4(device->fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	if (fd >= 0 && !virtio_vsock_add_client(fd))
		close(fd);
}

// A connection may have been replaced while we were waiting, so remember which one it was.
struct waiting_list {
	struct pollfd events[VSOCK_MAX_CONNECTIONS + 2]; // plus the wake-up and new clients
	uint32_t host_ports[VSOCK_MAX_CONNECTIONS + 2];
	int count;
};

static void add_to_list(struct waiting_list *list, int fd, short events, uint32_t host_port)
{
	list->events[list->count] = (struct pollfd){.fd = fd, .events = events};
	list->host_ports[list->count++] = host_port;
}

static void make_waiting_list(struct virtio_device *device, struct waiting_list *list)
{
	pthread_mutex_lock(&device->lock);
	bool is_ready = device->status & VIRTIO_CONFIG_S_DRIVER_OK;
	list->count = 0;
	add_to_list(list, device->wake_fd, POLLIN, 0);
	add_to_list(list, is_ready && has_free_place() ? device->fd : -1, POLLIN, 0);
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++) {
		const struct vsock_connection *connection = &vsock.connections[i];
		short events;
		if (virtio_vsock_wants(connection, &events))
			add_to_list(list, connection->fd, events, connection->host_port);
	}
	pthread_mutex_unlock(&device->lock);
}

static void note_events(struct virtio_device *device, const struct waiting_list *list)
{
	if (list->events[0].revents) {
		eventfd_t count;
		eventfd_read(device->wake_fd, &count);
	}
	pthread_mutex_lock(&device->lock);
	for (int i = 2; i < list->count; i++) {
		struct vsock_connection *connection = find_connection(list->host_ports[i]);
		if (connection && list->events[i].revents)
			virtio_vsock_note(connection, list->events[i].revents);
	}
	if (list->events[1].revents)
		accept_client(device);
	pthread_mutex_unlock(&device->lock);
}

void *virtio_vsock_thread(void *argument)
{
	static struct waiting_list list;
	struct virtio_device *device = argument;
	for (;;) {
		virtio_vsock_process(device);
		make_waiting_list(device, &list);
		if (poll(list.events, list.count, -1) > 0)
			note_events(device, &list);
	}
	return NULL;
}

void virtio_vsock_connect(struct virtio_device *device, const char *specification)
{
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++)
		vsock.connections[i].fd = -1;
	vsock.next_host_port = FIRST_HOST_PORT;
	device->fd = -1;
	if (!strncmp(specification, "listen:", 7))
		device->fd = listen_on(specification + 7);
	else if (!strncmp(specification, "listenfd:", 9))
		device->fd = inherited_stream_socket('V', specification + 9);
	else if (strcmp(specification, "none"))
		die("unknown kind of socket '%s' for -V", specification);
}

void virtio_vsock_add(const char *specification)
{
	virtio_vsock_connect(virtio_add_device(VIRTIO_ID_VSOCK, 0), specification);
}
