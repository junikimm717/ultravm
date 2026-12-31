// SPDX-License-Identifier: GPL-2.0-only
// Waits until a client or the guest wants something from the direct connections (-V).
#define _GNU_SOURCE
#include "virtio_vsock.h"

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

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
		struct vsock_connection *connection = virtio_vsock_find(list->host_ports[i]);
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
