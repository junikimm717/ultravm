// SPDX-License-Identifier: GPL-2.0-only
// Direct connections from the host to a program in the guest, without a network (-V).
#pragma once
#include "virtio.h"

#include <linux/virtio_vsock.h>

#define VSOCK_QUEUE_COUNT 3
#define VSOCK_MAX_CONNECTIONS 64
#define VSOCK_BUFFER_SIZE (64u << 10)
#define VSOCK_MAX_RESETS 16
#define VSOCK_AGENT_PORT 1024 // where the agent listens, DIRECT_PORT in src/agent/protocol.h

// All counters count bytes and wrap around at 2^32, as those in the packets do.
struct vsock_connection {
	int fd; // the client on the host; -1: this place is free
	uint32_t host_port;
	uint8_t to_tell;       // what the guest has to be told, as TELL_* bits
	bool is_open;          // the guest has accepted
	bool client_has_input; // as far as we know
	bool client_is_done;   // sends nothing more, and we have read everything
	bool client_is_gone;   // takes nothing more either
	bool client_knows_end; // that the guest sends nothing more
	bool guest_is_done;    // sends nothing more
	bool guest_is_gone;    // takes nothing more
	bool guest_has_reset;  // and knows nothing of this connection any more
	// From the client to the guest. The guest says how much it can take, and has taken.
	uint32_t sent, guest_taken, guest_buffer_size;
	// From the guest to the client. What is in between waits in the buffer.
	uint32_t received, passed_on;
	uint32_t passed_on_told; // what the guest knows of passed_on
	uint8_t buffer[VSOCK_BUFFER_SIZE];
};

struct vsock_reset {
	uint32_t guest_port, host_port;
};

struct vsock {
	struct vsock_connection connections[VSOCK_MAX_CONNECTIONS];
	struct vsock_reset resets[VSOCK_MAX_RESETS]; // to be sent; more than fit are dropped
	int reset_count;
	uint32_t forgotten[VSOCK_MAX_CONNECTIONS]; // host ports whose end the guest will be told
	int forgotten_count;
	uint32_t next_host_port; // never used twice, so late packets cannot reach the wrong client
	int next_turn;           // which connection may send first
};
extern struct vsock vsock;

// `specification` is none, or listenfd:N or listen:PATH, where clients connect.
void virtio_vsock_add(const char *specification);
void virtio_vsock_connect(struct virtio_device *device, const char *specification);

// After a restore: tell the guest that these connections of the original have ended.
void virtio_vsock_forget_clients(const uint32_t *host_ports, uint32_t count, uint32_t next_port);

uint32_t virtio_vsock_read_config(uint32_t offset);
void virtio_vsock_reset(void);

// Starts a connection to the guest for this client. Returns false if there is no place.
bool virtio_vsock_add_client(int fd);

// Null if there is none any more.
struct vsock_connection *virtio_vsock_find(uint32_t host_port);

// Moves packets in both directions, as far as possible.
void virtio_vsock_process(struct virtio_device *device);

// Whether to wait for this connection, and for what. False if it could only wake us for nothing.
bool virtio_vsock_wants(const struct vsock_connection *connection, short *events);
void virtio_vsock_note(struct vsock_connection *connection, short events);

void *virtio_vsock_thread(void *device);
