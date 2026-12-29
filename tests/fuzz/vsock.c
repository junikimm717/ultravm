// SPDX-License-Identifier: GPL-2.0-only
// Checks what the device for direct connections promises, but where nothing crashes if it is wrong:
// that data arrives unchanged, that both sides keep to the limits, that a connection which breaks
// the rules ends without harming others, and that the thread does not wake up for nothing.
#include "guest_memory.h"
#include "virtio_vsock.h"
#include "vm.h"

#include <linux/virtio_mmio.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#define ENTRIES 128
#define BUFFER_SIZE 0x11000 // a header and 64 KiB
#define RAM_SIZE (0x10000 + 2 * ENTRIES * BUFFER_SIZE)
#define HEADER_SIZE sizeof(struct virtio_vsock_hdr)
#define FIRST_PORT 0x10000

// The queues are named as the guest sees them.
enum { IN, OUT };

static struct virtio_device *const device = &devices.list[0];
static struct virtio_vsock_hdr answer; // the last packet that the guest got
static uint8_t *answer_data;
static uint16_t seen; // how many it has looked at

static struct vring_desc *descriptors(int queue)
{
	return (struct vring_desc *)(guest_memory.base + 0x1000 * (queue + 1));
}

static uint16_t *available_ring(int queue)
{
	return (uint16_t *)(descriptors(queue) + ENTRIES);
}

static uint16_t *used_ring(int queue)
{
	return available_ring(queue) + 4 + ENTRIES;
}

static uint8_t *buffer(int queue, int index)
{
	return guest_memory.base + 0x10000 + (queue * ENTRIES + index) * BUFFER_SIZE;
}

static uint8_t *offer(int queue, uint32_t length)
{
	uint16_t *available = available_ring(queue);
	uint16_t index = available[1] % ENTRIES;
	descriptors(queue)[index] = (struct vring_desc){
	    .addr = buffer(queue, index) - guest_memory.base,
	    .len = length,
	    .flags = queue == IN ? VRING_DESC_F_WRITE : 0,
	};
	available[2 + index] = index;
	available[1]++;
	return buffer(queue, index);
}

static void start(void)
{
	free(guest_memory.base);
	guest_memory = (struct guest_memory){calloc(1, RAM_SIZE), RAM_SIZE, RAM_SIZE};
	virtio_vsock_connect(device, "none");
	vsock.reset_count = vsock.next_turn = 0;
	seen = 0;
	device->type = VIRTIO_ID_VSOCK;
	device->status = VIRTIO_CONFIG_S_DRIVER_OK;
	device->wake_fd = eventfd(0, EFD_NONBLOCK);
	pthread_mutex_init(&device->lock, NULL);
	for (int queue = IN; queue <= OUT; queue++)
		device->queues[queue] = (struct virtqueue){
		    .size = ENTRIES,
		    .ready = 1,
		    .descriptors = 0x1000 * (queue + 1),
		    .available = 0x1000 * (queue + 1) + 16 * ENTRIES,
		    .used = 0x1000 * (queue + 1) + 18 * ENTRIES + 8,
		};
	for (int i = 0; i < ENTRIES; i++)
		offer(IN, BUFFER_SIZE);
}

static void run_pass(void)
{
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++) {
		struct vsock_connection *connection = &vsock.connections[i];
		struct pollfd waiting = {.fd = connection->fd};
		if (virtio_vsock_wants(connection, &waiting.events) && poll(&waiting, 1, 0) > 0)
			virtio_vsock_note(connection, waiting.revents);
	}
	virtio_vsock_process(device);
}

// Looks at the next packet for the guest, and offers its buffer again.
static bool guest_gets(int op)
{
	run_pass();
	if (used_ring(IN)[1] == seen)
		return false;
	int index = seen++ % ENTRIES;
	memcpy(&answer, buffer(IN, index), HEADER_SIZE);
	answer_data = buffer(IN, index) + HEADER_SIZE;
	offer(IN, BUFFER_SIZE);
	return answer.op == op;
}

static void guest_sends(struct virtio_vsock_hdr header, uint32_t there)
{
	header.src_cid = 3;
	header.dst_cid = 2;
	header.type = VIRTIO_VSOCK_TYPE_STREAM;
	if (!header.src_port)
		header.src_port = VSOCK_AGENT_PORT;
	uint8_t *packet = offer(OUT, HEADER_SIZE + there);
	memcpy(packet, &header, HEADER_SIZE);
	for (uint32_t i = 0; i < there; i++)
		packet[HEADER_SIZE + i] = i * 7;
	run_pass();
}

static void guest_sends_data(uint32_t port, uint32_t length)
{
	guest_sends(
	    (struct virtio_vsock_hdr){
		.dst_port = port, .op = VIRTIO_VSOCK_OP_RW, .len = length, .buf_alloc = 1 << 20},
	    length);
}

static int connect_client(void)
{
	int sockets[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sockets))
		abort();
	if (!virtio_vsock_add_client(sockets[0]))
		close(sockets[0]);
	return sockets[1];
}

// A client whose connection the guest has accepted. Its port is FIRST_PORT for the first one.
static int open_client(uint32_t guest_buffer_size)
{
	int client = connect_client();
	if (!guest_gets(VIRTIO_VSOCK_OP_REQUEST))
		abort();
	guest_sends((struct virtio_vsock_hdr){.dst_port = answer.src_port,
					      .op = VIRTIO_VSOCK_OP_RESPONSE,
					      .buf_alloc = guest_buffer_size},
		    0);
	return client;
}

static ssize_t client_reads(int client)
{
	static uint8_t data[1 << 20];
	return recv(client, data, sizeof(data), 0);
}

static bool client_is_cut_off(int client)
{
	return client_reads(client) == 0;
}

// ---- the checks

static bool data_arrives_unchanged(void)
{
	start();
	int client = open_client(1 << 20);
	uint8_t data[50000];
	for (int round = 0; round < 5; round++) { // so that the ring wraps around
		guest_sends_data(FIRST_PORT, sizeof(data));
		if (recv(client, data, sizeof(data), 0) != sizeof(data))
			return false;
		for (uint32_t i = 0; i < sizeof(data); i++)
			if (data[i] != (uint8_t)(i * 7))
				return false;
	}
	while (guest_gets(VIRTIO_VSOCK_OP_CREDIT_UPDATE))
		;
	send(client, "hello", 5, 0);
	return guest_gets(VIRTIO_VSOCK_OP_RW) && answer.len == 5 &&
	       !memcmp(answer_data, "hello", 5) && answer.fwd_cnt == 5 * sizeof(data);
}

static bool guest_gets_no_more_than_it_can_take(void)
{
	static const uint8_t data[1000];
	start();
	int client = open_client(100);
	send(client, data, sizeof(data), 0);
	bool is_good = guest_gets(VIRTIO_VSOCK_OP_RW) && answer.len == 100;
	is_good &= !guest_gets(VIRTIO_VSOCK_OP_RW);
	guest_sends((struct virtio_vsock_hdr){.dst_port = FIRST_PORT,
					      .op = VIRTIO_VSOCK_OP_CREDIT_UPDATE,
					      .buf_alloc = 100,
					      .fwd_cnt = 30},
		    0);
	return is_good && guest_gets(VIRTIO_VSOCK_OP_RW) && answer.len == 30;
}

// It claims to have taken more than it got.
static bool impossible_credit_is_none(void)
{
	start();
	int client = open_client(100);
	guest_sends((struct virtio_vsock_hdr){.dst_port = FIRST_PORT,
					      .op = VIRTIO_VSOCK_OP_CREDIT_UPDATE,
					      .buf_alloc = 100,
					      .fwd_cnt = 5},
		    0);
	send(client, "hello", 5, 0);
	return !guest_gets(VIRTIO_VSOCK_OP_RW);
}

static bool too_much_data_ends_only_that_connection(void)
{
	start();
	int bad = open_client(1000), good = open_client(1000);
	while (send(vsock.connections[0].fd, answer_data, 1000, 0) > 0)
		; // so that nothing can be passed on
	guest_sends_data(FIRST_PORT, 65536);
	bool is_kept = vsock.connections[0].fd >= 0;
	guest_sends_data(FIRST_PORT, 1);
	bool is_ended = vsock.connections[0].fd < 0 && guest_gets(VIRTIO_VSOCK_OP_RST);
	close(bad);
	guest_sends_data(FIRST_PORT + 1, 10);
	return is_kept && is_ended && client_reads(good) == 10;
}

static bool data_that_is_not_there_ends_it(void)
{
	start();
	int client = open_client(1000);
	guest_sends(
	    (struct virtio_vsock_hdr){.dst_port = FIRST_PORT, .op = VIRTIO_VSOCK_OP_RW, .len = 11},
	    10);
	return guest_gets(VIRTIO_VSOCK_OP_RST) && client_is_cut_off(client);
}

static bool data_before_accepting_ends_it(void)
{
	start();
	int client = connect_client();
	run_pass();
	guest_sends_data(FIRST_PORT, 10);
	return client_is_cut_off(client);
}

static bool guest_cannot_open_connections(void)
{
	start();
	int client = open_client(1000);
	guest_sends((struct virtio_vsock_hdr){.src_port = 5000,
					      .dst_port = 22,
					      .op = VIRTIO_VSOCK_OP_REQUEST},
		    0);
	bool is_refused =
	    guest_gets(VIRTIO_VSOCK_OP_RST) && answer.dst_port == 5000 && answer.src_port == 22;
	// Nor can another program in the guest take part in ours
	guest_sends(
	    (struct virtio_vsock_hdr){
		.src_port = 5000, .dst_port = FIRST_PORT, .op = VIRTIO_VSOCK_OP_RW, .len = 3},
	    3);
	return is_refused && guest_gets(VIRTIO_VSOCK_OP_RST) && client_reads(client) < 0;
}

static bool late_packets_do_not_reach_the_next_client(void)
{
	start();
	int old = open_client(1000);
	guest_sends((struct virtio_vsock_hdr){.dst_port = FIRST_PORT, .op = VIRTIO_VSOCK_OP_RST},
		    0);
	int next = open_client(1000);
	bool same_place = vsock.connections[0].host_port == FIRST_PORT + 1;
	guest_sends_data(FIRST_PORT, 10);
	return same_place && client_is_cut_off(old) && client_reads(next) < 0;
}

static bool each_end_is_told_separately(void)
{
	start();
	int client = open_client(1000);
	guest_sends((struct virtio_vsock_hdr){.dst_port = FIRST_PORT,
					      .op = VIRTIO_VSOCK_OP_SHUTDOWN,
					      .flags = VIRTIO_VSOCK_SHUTDOWN_SEND,
					      .buf_alloc = 1000},
		    0);
	bool is_told = client_reads(client) == 0;
	send(client, "more", 4, 0); // the other direction still works
	bool still_works = guest_gets(VIRTIO_VSOCK_OP_RW) && answer.len == 4;
	shutdown(client, SHUT_WR);
	return is_told && still_works && guest_gets(VIRTIO_VSOCK_OP_SHUTDOWN) &&
	       guest_gets(VIRTIO_VSOCK_OP_RST) && vsock.connections[0].fd < 0;
}

// The guest must be able to get rid of its data, or it might never read the last words of a client.
static bool a_client_that_left_does_not_block_the_guest(void)
{
	start();
	int client = open_client(10);
	send(client, "0123456789last", 14, 0);
	run_pass();
	close(client);
	for (int i = 0; i < 10; i++) // without making room for the last words
		guest_sends((struct virtio_vsock_hdr){.dst_port = FIRST_PORT,
						      .op = VIRTIO_VSOCK_OP_RW,
						      .len = 60000,
						      .buf_alloc = 10},
			    60000);
	uint32_t told = 0;
	for (int i = 0; i < ENTRIES; i++) {
		if (guest_gets(VIRTIO_VSOCK_OP_CREDIT_UPDATE))
			told = answer.fwd_cnt;
	}
	return told > 9 * 60000;
}

static bool nothing_wakes_us_in_vain(void)
{
	start();
	int client = open_client(0); // takes nothing, so what the client says has to wait
	send(client, "unread", 6, 0);
	close(client);
	run_pass();
	short events;
	bool waits_for_gone_client = virtio_vsock_wants(&vsock.connections[0], &events);
	return vsock.connections[0].fd >= 0 && !waits_for_gone_client;
}

static bool places_are_limited_and_used_again(void)
{
	start();
	int clients[VSOCK_MAX_CONNECTIONS];
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++)
		clients[i] = open_client(1000);
	bool is_full = client_is_cut_off(connect_client());
	guest_sends(
	    (struct virtio_vsock_hdr){.dst_port = FIRST_PORT + 7, .op = VIRTIO_VSOCK_OP_RST}, 0);
	int next = open_client(1000);
	guest_sends_data(FIRST_PORT + VSOCK_MAX_CONNECTIONS, 5);
	bool is_reused = client_reads(next) == 5;
	virtio_vsock_reset(); // the guest starts its driver again
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++)
		is_full &= client_is_cut_off(clients[i]) && !close(clients[i]);
	return is_full && is_reused;
}

// Linux gives up 8 seconds after both ends are done, if a slow client keeps us from confirming it.
static bool a_slow_client_gets_the_last_words(void)
{
	start();
	int client = open_client(1000);
	while (send(vsock.connections[0].fd, answer_data, 1000, 0) > 0)
		;
	guest_sends_data(FIRST_PORT, 60000);
	guest_sends((struct virtio_vsock_hdr){.dst_port = FIRST_PORT,
					      .op = VIRTIO_VSOCK_OP_SHUTDOWN,
					      .flags = VIRTIO_VSOCK_SHUTDOWN_SEND |
						       VIRTIO_VSOCK_SHUTDOWN_RCV},
		    0);
	guest_sends((struct virtio_vsock_hdr){.dst_port = FIRST_PORT, .op = VIRTIO_VSOCK_OP_RST},
		    0);
	uint32_t before = 0, after = 0;
	ssize_t length;
	while ((length = client_reads(client)) > 0)
		before += length;
	run_pass();
	while ((length = client_reads(client)) > 0)
		after += length;
	run_pass();
	return before % 1000 == 0 && after == 60000 && length == 0 && vsock.connections[0].fd < 0 &&
	       !guest_gets(VIRTIO_VSOCK_OP_RST);
}

static bool guest_learns_of_every_end(void)
{
	start();
	int clients[VSOCK_MAX_CONNECTIONS];
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++)
		clients[i] = open_client(1000);
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++)
		close(clients[i]);
	int resets = 0;
	for (int i = 0; i < 4 * VSOCK_MAX_CONNECTIONS; i++)
		resets += guest_gets(VIRTIO_VSOCK_OP_RST);
	return resets == VSOCK_MAX_CONNECTIONS;
}

static bool a_guest_that_never_accepts_keeps_no_places(void)
{
	start();
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++)
		close(connect_client());
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS / VSOCK_MAX_RESETS + 1; i++)
		run_pass();
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++)
		if (vsock.connections[i].fd >= 0)
			return false;
	return true;
}

static bool a_driver_reset_wakes_the_thread(void)
{
	start();
	eventfd_t count;
	eventfd_read(device->wake_fd, &count);
	virtio_write_register(device, VIRTIO_MMIO_STATUS, (uint8_t[8]){0}, 4);
	return eventfd_read(device->wake_fd, &count) == 0;
}

static const struct {
	const char *name;
	bool (*run)(void);
} tests[] = {
    {"data arrives unchanged", data_arrives_unchanged},
    {"guest gets no more than it can take", guest_gets_no_more_than_it_can_take},
    {"guest claims to have taken more than it got", impossible_credit_is_none},
    {"guest sends more than allowed", too_much_data_ends_only_that_connection},
    {"guest announces more data than there is", data_that_is_not_there_ends_it},
    {"guest sends before it has accepted", data_before_accepting_ends_it},
    {"guest tries to open a connection", guest_cannot_open_connections},
    {"packet for a client that has left", late_packets_do_not_reach_the_next_client},
    {"each direction ends on its own", each_end_is_told_separately},
    {"client leaves while the guest sends", a_client_that_left_does_not_block_the_guest},
    {"client leaves while the guest does not read", nothing_wakes_us_in_vain},
    {"slow client, and the guest gives up", a_slow_client_gets_the_last_words},
    {"all clients leave at once", guest_learns_of_every_end},
    {"guest never accepts", a_guest_that_never_accepts_keeps_no_places},
    {"driver is reset while the thread waits", a_driver_reset_wakes_the_thread},
    {"more clients than places", places_are_limited_and_used_again},
};

int main(void)
{
	int failures = 0;
	signal(SIGPIPE, SIG_IGN);
	vm.fd = -1;
	devices.count = 1;
	for (unsigned i = 0; i < sizeof(tests) / sizeof(*tests); i++) {
		bool is_good = tests[i].run();
		printf("%-5s %s\n", is_good ? "ok" : "FAIL", tests[i].name);
		failures += !is_good;
	}
	return failures != 0;
}
