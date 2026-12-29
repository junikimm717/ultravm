// SPDX-License-Identifier: GPL-2.0-only
// Runs several commands at the same time over standard input and output. See multiplexer.h.
#include "multiplexer.h"
#include "nolibc.h"
#include "process.h"
#include "protocol.h"
#include "terminal.h"

#define MAX_ARGUMENTS 32
#define ARGUMENTS_SIZE 16384
#define MAX_VARIABLES 256
#define FAILED 125

struct stream {
	int is_running;
	int has_ended; // but some of its output may still have to be sent
	int status;
	struct process process;
	unsigned int may_send;

	unsigned char input[MUX_WINDOW]; // what the command has not taken yet
	unsigned int input_length;
	int input_ends;

	char *arguments[MAX_ARGUMENTS + 1];
	unsigned int argument_count;
	char argument_text[ARGUMENTS_SIZE];
	unsigned int argument_length;
};

static struct stream streams[MUX_STREAMS];
static struct terminal terminal = {-1, -1};
static char *variables[MAX_VARIABLES + 2];

static unsigned char frame[MUX_HEADER_SIZE + MUX_MAX_PAYLOAD];
static unsigned int frame_received;

// Everything is lost if the other side is gone or does not keep to the rules.
static void __attribute__((noreturn)) give_up(void)
{
	for (int i = 0; i < MUX_STREAMS; i++) {
		if (streams[i].is_running && !streams[i].has_ended)
			kill(-streams[i].process.pid, SIGKILL);
	}
	_exit(FAILED);
}

// The payload is MUX_HEADER_SIZE bytes into the buffer. The other side always reads, so this does
// not block for long.
static void send_frame(int type, int number, unsigned char *buffer, unsigned int length)
{
	buffer[0] = type;
	buffer[1] = number;
	memcpy(buffer + 2, &length, sizeof(length));
	length += MUX_HEADER_SIZE;
	while (length) {
		ssize_t count = write(1, buffer, length);
		if (count <= 0)
			give_up();
		buffer += count;
		length -= count;
	}
}

static void send_number(int type, int number, unsigned int value)
{
	unsigned char buffer[MUX_HEADER_SIZE + sizeof(value)];
	memcpy(buffer + MUX_HEADER_SIZE, &value, sizeof(value));
	send_frame(type, number, buffer, sizeof(value));
}

// Returns whether there was something to send.
static int send_output(int number, int *from, int type)
{
	static unsigned char buffer[MUX_HEADER_SIZE + MUX_MAX_PAYLOAD];
	struct stream *stream = &streams[number];
	if (*from < 0 || !stream->may_send)
		return 0;
	unsigned int limit = MUX_MAX_PAYLOAD;
	if (stream->may_send < limit)
		limit = stream->may_send;
	ssize_t count = read(*from, buffer + MUX_HEADER_SIZE, limit);
	if (count == 0 || (count < 0 && errno != EAGAIN)) // a terminal ends with an error
		close_fd(from);
	if (count <= 0)
		return 0;
	stream->may_send -= count;
	send_frame(type, number, buffer, count);
	return 1;
}

static void pass_on_input(int number)
{
	struct stream *stream = &streams[number];
	if (stream->input_length) {
		ssize_t count = write(stream->process.input, stream->input, stream->input_length);
		if (count < 0 && errno == EAGAIN)
			return;
		if (count < 0) { // nobody will read it
			count = stream->input_length;
			close_fd(&stream->process.input);
		}
		stream->input_length -= count;
		memmove(stream->input, stream->input + count, stream->input_length);
		send_number(MUX_PASSED_ON, number, count);
	}
	if (!stream->input_length && stream->input_ends)
		close_fd(&stream->process.input);
}

static void start(int number)
{
	struct stream *stream = &streams[number];
	if (stream->is_running || !stream->argument_count)
		give_up();
	stream->arguments[stream->argument_count] = 0;
	struct command command = {
	    .arguments = stream->arguments,
	    .variables = variables,
	    .terminal = {-1, -1},
	};
	if (number == 0)
		command.terminal = terminal;
	stream->process = start_process(&command);
	stream->is_running = 1;
	stream->has_ended = stream->process.pid < 0;
	stream->status = FAILED;
	stream->may_send = MUX_WINDOW;
	stream->input_length = stream->input_ends = 0;
	stream->argument_count = stream->argument_length = 0;
}

// Sends the exit status once all output has been sent.
static void finish(int number)
{
	struct stream *stream = &streams[number];
	while (send_output(number, &stream->process.output, MUX_OUTPUT) ||
	       send_output(number, &stream->process.errors, MUX_ERRORS)) {
	}
	// It is empty if there was nothing to send although we may
	if (!stream->may_send)
		return;
	close_fd(&stream->process.input);
	close_fd(&stream->process.output);
	close_fd(&stream->process.errors);
	close_fd(&stream->process.exit_fd);
	stream->is_running = 0;
	send_number(MUX_EXIT, number, stream->status);
}

static void add_argument(struct stream *stream, const unsigned char *text, unsigned int length)
{
	if (stream->is_running || stream->argument_count == MAX_ARGUMENTS ||
	    stream->argument_length + length + 1 > ARGUMENTS_SIZE)
		give_up();
	char *copy = stream->argument_text + stream->argument_length;
	memcpy(copy, text, length);
	copy[length] = 0;
	stream->arguments[stream->argument_count++] = copy;
	stream->argument_length += length + 1;
}

static void add_input(int number, const unsigned char *data, unsigned int length)
{
	struct stream *stream = &streams[number];
	if (!stream->is_running || stream->process.input < 0) {
		send_number(MUX_PASSED_ON, number, length); // nobody will read it
		return;
	}
	if (stream->input_length + length > MUX_WINDOW)
		give_up();
	memcpy(stream->input + stream->input_length, data, length);
	stream->input_length += length;
}

static unsigned int read_number(const unsigned char *payload, unsigned int length)
{
	unsigned int number;
	if (length != sizeof(number))
		give_up();
	memcpy(&number, payload, sizeof(number));
	return number;
}

static void handle_frame(int type, int number, unsigned char *payload, unsigned int length)
{
	struct stream *stream = &streams[number];
	switch (type) {
	case MUX_ARGUMENT:
		add_argument(stream, payload, length);
		break;
	case MUX_START:
		start(number);
		break;
	case MUX_INPUT:
		add_input(number, payload, length);
		break;
	case MUX_INPUT_END:
		stream->input_ends = 1;
		break;
	case MUX_SIZE:
		set_terminal_size(terminal.ours, payload, length);
		break;
	case MUX_KILL:
		if (stream->is_running && !stream->has_ended)
			kill(-stream->process.pid, SIGKILL);
		break;
	case MUX_PASSED_ON:
		stream->may_send += read_number(payload, length);
		if (stream->may_send > MUX_WINDOW)
			stream->may_send = MUX_WINDOW;
		break;
	default:
		give_up();
	}
}

static void receive(void)
{
	unsigned int length = 0, wanted = MUX_HEADER_SIZE;
	if (frame_received >= MUX_HEADER_SIZE) {
		memcpy(&length, frame + 2, sizeof(length));
		if (length > MUX_MAX_PAYLOAD || frame[1] >= MUX_STREAMS)
			give_up();
		wanted += length;
	}
	if (frame_received < wanted) {
		ssize_t count = read(0, frame + frame_received, wanted - frame_received);
		if (count <= 0)
			give_up();
		frame_received += count;
	}
	if (frame_received < MUX_HEADER_SIZE)
		return;
	memcpy(&length, frame + 2, sizeof(length));
	if (frame_received == MUX_HEADER_SIZE + length) {
		frame_received = 0;
		handle_frame(frame[0], frame[1], frame + MUX_HEADER_SIZE, length);
	}
}

// Four of them for each stream, after the one for our input
enum { OUTPUT, ERRORS, INPUT, EXIT, EVENTS_PER_STREAM };

static void list_events(struct pollfd *events)
{
	for (int i = 0; i < MUX_STREAMS; i++, events += EVENTS_PER_STREAM) {
		struct stream *stream = &streams[i];
		int is_active = stream->is_running && !stream->has_ended;
		int can_send = is_active && stream->may_send;
		int has_input = stream->input_length || stream->input_ends;
		events[OUTPUT] = (struct pollfd){can_send ? stream->process.output : -1, POLLIN, 0};
		events[ERRORS] = (struct pollfd){can_send ? stream->process.errors : -1, POLLIN, 0};
		events[INPUT] = (struct pollfd){is_active && has_input ? stream->process.input : -1,
						POLLOUT, 0};
		events[EXIT] = (struct pollfd){is_active ? stream->process.exit_fd : -1, POLLIN, 0};
	}
}

static void handle_events(int number, const struct pollfd *events)
{
	struct stream *stream = &streams[number];
	if (events[OUTPUT].revents)
		send_output(number, &stream->process.output, MUX_OUTPUT);
	if (events[ERRORS].revents)
		send_output(number, &stream->process.errors, MUX_ERRORS);
	if (events[INPUT].revents)
		pass_on_input(number);
	if (events[EXIT].revents) {
		int wait_status = 0;
		waitpid(stream->process.pid, &wait_status, 0);
		stream->status = exit_code(wait_status);
		stream->has_ended = 1;
	}
	if (stream->is_running && stream->has_ended)
		finish(number);
}

static void set_variables(int terminal_pid)
{
	static char pid[sizeof(MUX_TERMINAL_VARIABLE) + 16];
	int count = 0;
	while (environ[count] && count < MAX_VARIABLES) {
		variables[count] = environ[count];
		count++;
	}
	if (!terminal_pid)
		return;
	snprintf(pid, sizeof(pid), MUX_TERMINAL_VARIABLE "=%d", terminal_pid);
	variables[count] = pid;
}

int multiplex(char **arguments)
{
	struct pollfd events[1 + MUX_STREAMS * EVENTS_PER_STREAM];
	survive_broken_pipes();
	set_variables(0);
	terminal = open_terminal();
	if (terminal.theirs < 0) {
		dprintf(2, "fvm-agent: cannot make a terminal: error %d\n", errno);
		return FAILED;
	}
	// The size comes first, so that the command never sees a wrong one
	do
		receive();
	while (frame_received || frame[0] != MUX_SIZE);
	for (; *arguments; arguments++)
		add_argument(&streams[0], (unsigned char *)*arguments, strlen(*arguments));
	start(0);
	close_fd(&terminal.theirs);
	set_variables(streams[0].process.pid);

	while (streams[0].is_running) {
		events[0] = (struct pollfd){0, POLLIN, 0};
		list_events(events + 1);
		poll(events, sizeof(events) / sizeof(*events), -1);
		if (events[0].revents)
			receive();
		for (int i = 0; i < MUX_STREAMS; i++)
			handle_events(i, events + 1 + i * EVENTS_PER_STREAM);
	}
	return streams[0].status;
}
