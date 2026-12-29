// SPDX-License-Identifier: GPL-2.0-only
// Checks that the guest learns right away when the client of the byte channel leaves.
//
// The thread of the channel sleeps after each pass over the queues. If it goes to sleep without
// having told the guest, the guest never reopens the port, and no other client is ever let in.
#include "guest_memory.h"
#include "virtio_console.h"
#include "vm.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define RAM_SIZE (1u << 20)
#define QUEUE_ENTRIES 8
#define BUFFER_SIZE 4096
#define UNUSED_FD 1000

// As the guest sees them: it receives with the even ones, and transmits with the odd ones
enum { CONTROL_IN = 2, CONTROL_OUT, DATA_IN, DATA_OUT };

static struct virtio_device *const device = &devices.list[0];

static struct vring_desc *descriptors(int queue)
{
	return (struct vring_desc *)(guest_memory.base + 0x1000 * queue);
}

static uint16_t *available_ring(int queue)
{
	return (uint16_t *)(descriptors(queue) + QUEUE_ENTRIES);
}

static uint16_t *used_ring(int queue)
{
	return available_ring(queue) + 4 + QUEUE_ENTRIES;
}

static uint64_t buffer_address(int queue, int index)
{
	return 0x10000 + (queue * QUEUE_ENTRIES + index) * BUFFER_SIZE;
}

static int used_count(int queue)
{
	return used_ring(queue)[1];
}

static void queue_buffer(int queue)
{
	uint16_t *available = available_ring(queue);
	uint16_t index = available[1] % QUEUE_ENTRIES;
	bool is_for_input = queue == CONTROL_IN || queue == DATA_IN;
	descriptors(queue)[index] = (struct vring_desc){
	    .addr = buffer_address(queue, index),
	    .len = BUFFER_SIZE,
	    .flags = is_for_input ? VRING_DESC_F_WRITE : 0,
	};
	available[2 + index] = index;
	available[1]++;
}

// Returns the other end of the channel, on which a client is connected
static int start_with_client(void)
{
	int sockets[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sockets))
		abort();
	free(guest_memory.base);
	guest_memory = (struct guest_memory){calloc(1, RAM_SIZE), RAM_SIZE, RAM_SIZE};
	memset(&devices, 0, sizeof(devices));
	devices.count = 1;
	device->type = VIRTIO_ID_CONSOLE;
	device->status = VIRTIO_CONFIG_S_DRIVER_OK;
	device->fd = sockets[0];
	pthread_mutex_init(&device->lock, NULL);
	for (int queue = CONTROL_IN; queue <= DATA_OUT; queue++)
		device->queues[queue] = (struct virtqueue){
		    .size = QUEUE_ENTRIES,
		    .ready = 1,
		    .descriptors = 0x1000 * queue,
		    .available = 0x1000 * queue + 16 * QUEUE_ENTRIES,
		    .used = 0x1000 * queue + 18 * QUEUE_ENTRIES + 8,
		};
	byte_channel =
	    (struct byte_channel){.listen_fd = UNUSED_FD, .port_ready = true, .may_accept = true};
	return sockets[1];
}

static void run_pass(void)
{
	bool wants_input, wants_output;
	virtio_console_process(device, &wants_input, &wants_output);
}

static bool guest_knows_that_client_left(void)
{
	struct virtio_console_control message;
	if (used_count(CONTROL_IN) != 1)
		return false;
	memcpy(&message, guest_memory.base + buffer_address(CONTROL_IN, 0), sizeof(message));
	return message.event == VIRTIO_CONSOLE_PORT_OPEN && message.value == 0;
}

static bool noticed_while_writing(void)
{
	int client = start_with_client();
	queue_buffer(CONTROL_IN);
	queue_buffer(DATA_OUT);
	close(client);
	run_pass();
	return guest_knows_that_client_left();
}

static bool noticed_while_reading(void)
{
	int client = start_with_client();
	queue_buffer(CONTROL_IN);
	queue_buffer(DATA_IN);
	close(client);
	run_pass();
	return guest_knows_that_client_left();
}

// The client has stopped reading and then leaves, so the guest's data has nowhere to go
static bool unsent_data_is_given_back(void)
{
	static const uint8_t filler[BUFFER_SIZE];
	int client = start_with_client();
	queue_buffer(CONTROL_IN);
	queue_buffer(DATA_IN);
	queue_buffer(DATA_OUT);
	while (send(device->fd, filler, sizeof(filler), 0) > 0)
		;
	shutdown(client, SHUT_WR);
	run_pass();
	close(client);
	return guest_knows_that_client_left() && used_count(DATA_OUT) == 1;
}

static bool delivered_once_there_is_a_buffer(void)
{
	int client = start_with_client();
	queue_buffer(DATA_OUT);
	close(client);
	run_pass(); // must return, although the message cannot be delivered
	if (used_count(CONTROL_IN) || byte_channel.message_count != 1)
		return false;
	queue_buffer(CONTROL_IN);
	run_pass();
	return guest_knows_that_client_left();
}

static const struct {
	const char *name;
	bool (*run)(void);
} tests[] = {
    {"client leaves while the guest is writing", noticed_while_writing},
    {"client leaves while the guest is reading", noticed_while_reading},
    {"client leaves without taking the guest's data", unsent_data_is_given_back},
    {"guest has no buffer for the message at first", delivered_once_there_is_a_buffer},
};

int main(void)
{
	int failures = 0;
	signal(SIGPIPE, SIG_IGN);
	vm.fd = -1;
	for (unsigned i = 0; i < sizeof(tests) / sizeof(*tests); i++) {
		bool is_good = tests[i].run();
		printf("%-5s %s\n", is_good ? "ok" : "FAIL", tests[i].name);
		failures += !is_good;
	}
	return failures != 0;
}
