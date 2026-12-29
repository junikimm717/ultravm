// SPDX-License-Identifier: GPL-2.0-only
// The host's side of the conversation with the agent in the VM.
//
// The guest is untrusted. All it can do here is say that the command has started, and produce
// output and an exit status: every other kind of message, and every message that is too long, ends
// the conversation.
#define _GNU_SOURCE
#include "guest_channel.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "../agent/protocol.h"
#include "fvm.h"
#include "terminal.h"

// How long a command that ran into its time limit has to report back after we asked to kill it.
#define KILL_GRACE_SECONDS 2

#define STILL_RUNNING -1

struct conversation {
	int channel;
	int input, output, errors;
	int size_changes; // of our terminal, or -1 if the command does not use it
	double deadline;  // 0 for none
	void (*when_started)(void);
	bool input_is_waiting; // the command has not taken what we sent last
	bool killed;           // the time limit has passed, and we have asked to kill the command
	size_t outgoing_length, outgoing_sent;
	size_t incoming_length;
	uint8_t outgoing[COMMAND_MAX_SIZE];
	uint8_t incoming[FRAME_MAX_SIZE];
};

static double now(void)
{
	struct timespec time;
	clock_gettime(CLOCK_MONOTONIC, &time);
	return time.tv_sec + time.tv_nsec / 1e9;
}

double deadline_after(double seconds)
{
	return seconds > 0 ? now() + seconds : 0;
}

static bool has_passed(double deadline)
{
	return deadline && now() >= deadline;
}

static int poll_timeout(double deadline)
{
	const double longest = 1e6; // seconds; poll() counts milliseconds in an int
	if (!deadline)
		return -1;
	double left = deadline - now();
	if (left <= 0)
		return 0;
	return (int)((left < longest ? left : longest) * 1000) + 1;
}

bool write_all(int fd, const void *data, size_t length, double deadline)
{
	const uint8_t *next = data;
	while (length) {
		struct pollfd writable = {fd, POLLOUT, 0};
		int ready = poll(&writable, 1, poll_timeout(deadline));
		if (ready == 0) {
			errno = ETIMEDOUT;
			return false;
		}
		// A pipe that is ready takes this much without blocking, but maybe not more.
		ssize_t count = write(fd, next, length < PIPE_BUF ? length : PIPE_BUF);
		if (count < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (count <= 0)
			return false;
		next += count;
		length -= count;
	}
	return true;
}

static void queue_frame(struct conversation *c, char type, const void *payload, size_t length)
{
	if (length > FRAME_MAX_PAYLOAD)
		die("an argument is too long: %zu bytes, and the limit is %d", length,
		    FRAME_MAX_PAYLOAD);
	if (c->outgoing_length + FRAME_HEADER_SIZE + length > sizeof(c->outgoing))
		die("the command line is too long: the limit is %d bytes", COMMAND_MAX_SIZE);

	uint8_t *frame = c->outgoing + c->outgoing_length;
	uint32_t payload_length = length;
	frame[0] = type;
	memcpy(frame + 1, &payload_length, sizeof(payload_length));
	memcpy(frame + FRAME_HEADER_SIZE, payload, length);
	c->outgoing_length += FRAME_HEADER_SIZE + length;
}

static void queue_strings(struct conversation *c, char type, char **strings, int limit)
{
	for (int i = 0; strings[i]; i++) {
		if (i == limit)
			die("too many arguments or variables: the limit is %d", limit);
		queue_frame(c, type, strings[i], strlen(strings[i]));
	}
}

static void queue_terminal_size(struct conversation *c)
{
	struct terminal_size size = terminal_size();
	_Static_assert(sizeof(size) == TERMINAL_SIZE_BYTES, "see protocol.h");
	queue_frame(c, FRAME_TERMINAL, &size, sizeof(size));
}

static void queue_command(struct conversation *c, const struct guest_command *command)
{
	queue_strings(c, FRAME_VARIABLE, command->variables, COMMAND_MAX_VARIABLES);
	if (command->directory)
		queue_frame(c, FRAME_DIRECTORY, command->directory, strlen(command->directory));
	queue_strings(c, FRAME_ARGUMENT, command->arguments, COMMAND_MAX_ARGUMENTS);
	if (command->in_terminal)
		queue_terminal_size(c);
	queue_frame(c, FRAME_START, "", 0);
	if (command->input < 0)
		queue_frame(c, FRAME_STDIN_END, "", 0);
}

// What is still queued is dropped. If that cuts a frame in half, the agent does not recognise the
// request. Then the grace period passes, we disconnect, and the agent kills the command for that.
static void ask_to_kill(struct conversation *c)
{
	c->killed = true;
	c->deadline = now() + KILL_GRACE_SECONDS;
	c->outgoing_length = c->outgoing_sent = 0;
	queue_frame(c, FRAME_KILL, "", 0);
}

static bool send_queued(struct conversation *c)
{
	ssize_t count = send(c->channel, c->outgoing + c->outgoing_sent,
			     c->outgoing_length - c->outgoing_sent, MSG_NOSIGNAL);
	if (count < 0)
		return errno == EAGAIN;
	c->outgoing_sent += count;
	if (c->outgoing_sent == c->outgoing_length)
		c->outgoing_length = c->outgoing_sent = 0;
	return true;
}

static void queue_input(struct conversation *c)
{
	static uint8_t data[FRAME_MAX_PAYLOAD];
	ssize_t count = read(c->input, data, sizeof(data));
	if (count > 0) {
		queue_frame(c, FRAME_STDIN, data, count);
		c->input_is_waiting = true;
	} else if (count == 0 || errno != EINTR) {
		queue_frame(c, FRAME_STDIN_END, "", 0);
		c->input = -1;
	}
}

// If the deadline passes while nobody takes the output, the rest of it is lost, and converse()
// deals with the deadline. What comes later is dropped as well, or there would be a hole in it.
static int pass_on(struct conversation *c, int *fd, const uint8_t *output, size_t length)
{
	if (*fd < 0 || write_all(*fd, output, length, c->deadline))
		return STILL_RUNNING;
	if (errno == ETIMEDOUT) {
		*fd = -1;
		return STILL_RUNNING;
	}
	return c->killed ? EXIT_TIME_LIMIT : EXIT_FVM_FAILED;
}

// Returns the exit status if the conversation is over, or STILL_RUNNING.
static int handle_frame(struct conversation *c)
{
	const uint8_t *payload = c->incoming + FRAME_HEADER_SIZE;
	size_t length = c->incoming_length - FRAME_HEADER_SIZE;
	c->incoming_length = 0;

	switch (c->incoming[0]) {
	case FRAME_STARTED:
		if (c->when_started)
			c->when_started();
		c->when_started = NULL;
		return STILL_RUNNING;
	case FRAME_TAKEN:
		c->input_is_waiting = false;
		return STILL_RUNNING;
	case FRAME_STDOUT:
		return pass_on(c, &c->output, payload, length);
	case FRAME_STDERR:
		return pass_on(c, &c->errors, payload, length);
	case FRAME_EXIT: {
		uint32_t status;
		if (length != sizeof(status))
			return EXIT_FVM_FAILED;
		memcpy(&status, payload, sizeof(status));
		return c->killed ? EXIT_TIME_LIMIT : (int)(status & 255);
	}
	default:
		return EXIT_FVM_FAILED;
	}
}

// Handles at most one message, so that a guest which never stops sending cannot keep us from
// looking at the deadline and our input. Returns like handle_frame().
static int receive(struct conversation *c)
{
	for (;;) {
		size_t wanted = FRAME_HEADER_SIZE;
		if (c->incoming_length >= FRAME_HEADER_SIZE) {
			uint32_t length;
			memcpy(&length, c->incoming + 1, sizeof(length));
			if (length > FRAME_MAX_PAYLOAD)
				return EXIT_FVM_FAILED;
			wanted += length;
			if (c->incoming_length == wanted)
				return handle_frame(c);
		}
		ssize_t count = recv(c->channel, c->incoming + c->incoming_length,
				     wanted - c->incoming_length, 0);
		if (count < 0 && (errno == EAGAIN || errno == EINTR))
			return STILL_RUNNING;
		if (count <= 0)
			return EXIT_FVM_FAILED;
		c->incoming_length += count;
	}
}

// Waits until something can be done, and does it. Returns like handle_frame().
static int converse(struct conversation *c)
{
	// Input is only read when everything before it has been sent, so that it does not pile up.
	bool sending = c->outgoing_length > 0;
	bool may_queue = !sending && !c->killed;
	bool reading_input = may_queue && !c->input_is_waiting;
	struct pollfd waiting[] = {
	    {c->channel, POLLIN | (sending ? POLLOUT : 0), 0},
	    {reading_input ? c->input : -1, POLLIN, 0},
	    {may_queue ? c->size_changes : -1, POLLIN, 0},
	};
	int ready = poll(waiting, 3, poll_timeout(c->deadline));
	if (ready < 0 && errno != EINTR)
		return EXIT_FVM_FAILED;

	if (has_passed(c->deadline)) {
		if (c->killed)
			return EXIT_TIME_LIMIT;
		ask_to_kill(c);
		return STILL_RUNNING;
	}
	if (ready <= 0)
		return STILL_RUNNING;

	if (waiting[0].revents & POLLOUT && !send_queued(c))
		return EXIT_FVM_FAILED;
	if (waiting[1].revents)
		queue_input(c);
	if (waiting[2].revents) {
		acknowledge_size_change(c->size_changes);
		queue_terminal_size(c);
	}
	if (waiting[0].revents & (POLLIN | POLLHUP | POLLERR))
		return receive(c);
	return STILL_RUNNING;
}

int run_in_guest(int channel, const struct guest_command *command)
{
	static struct conversation c; // too large for the stack
	c.channel = channel;
	c.input = command->input;
	c.output = command->output;
	c.errors = command->errors;
	c.size_changes = command->in_terminal ? take_over_terminal() : -1;
	c.deadline = command->deadline;
	c.when_started = command->when_started;
	c.killed = c.input_is_waiting = false;
	c.outgoing_length = c.outgoing_sent = c.incoming_length = 0;

	queue_command(&c, command);
	fcntl(channel, F_SETFL, O_RDWR | O_NONBLOCK);
	for (;;) {
		int status = converse(&c);
		if (status != STILL_RUNNING)
			return status;
	}
}
