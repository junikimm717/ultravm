// SPDX-License-Identifier: GPL-2.0-only
// fvm-agent: runs commands inside the VM for fvm on the host. protocol.h describes how they talk.
//
// It is statically linked and uses the kernel's nolibc instead of a C library, so that it works in
// any Linux image. It runs as process 1, which signals without a handler (such as SIGPIPE) do not
// kill.
#include "nolibc.h"

#include <linux/eventpoll.h>

#include "protocol.h"
#include "terminal.h"

#define PIPE_SIZE (1 << 20)
#define DEFAULT_PATH "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"

// The connection to the host: a virtio serial port. The hypervisor passes on one client at a time.
static int port = -1;
static int port_changes; // an epoll instance that watches the port
static int client_spoke; // the current client has sent something

static unsigned char frame[FRAME_MAX_SIZE]; // the frame being received
static unsigned int frame_received;

// The command that the client is describing.
static char *arguments[COMMAND_MAX_ARGUMENTS + 1];
static char *variables[COMMAND_MAX_VARIABLES + 1];
static char *directory;
static unsigned int argument_count, variable_count;
static struct terminal terminal = {-1, -1}; // if it wants one
static char strings[COMMAND_MAX_SIZE];      // what the pointers above point to
static unsigned int strings_used;

struct process {
	int pid;
	int exit_fd; // becomes readable when the process has ended
	// Our ends of its pipes, -1 once closed.
	int input, output, errors;
};

// Input that the process has not taken yet.
static unsigned char pending[FRAME_MAX_PAYLOAD];
static unsigned int pending_length, pending_offset;

static void close_fd(int *fd)
{
	if (*fd >= 0)
		close(*fd);
	*fd = -1;
}

static int set_fd(int fd, int operation, long argument)
{
	return syscall(__NR_fcntl, fd, operation, argument); // nolibc has no fcntl()
}

// Returns 0 when the client is gone.
static int send_all(const unsigned char *data, unsigned int length)
{
	while (length) {
		ssize_t sent = write(port, data, length);
		if (sent > 0) {
			data += sent;
			length -= sent;
			continue;
		}
		struct pollfd writable = {port, POLLOUT, 0};
		poll(&writable, 1, 1000);
		if (writable.revents & POLLHUP)
			return 0;
	}
	return 1;
}

// The payload starts FRAME_HEADER_SIZE bytes into the buffer; this fills in the header before it.
// Returns 0 when the client is gone.
static int send_frame(char type, unsigned char *buffer, unsigned int length)
{
	buffer[0] = type;
	memcpy(buffer + 1, &length, sizeof(length));
	return send_all(buffer, FRAME_HEADER_SIZE + length);
}

// Returns 1 when a whole frame is there, 0 when there is nothing more to read yet, and -1 when the
// client is gone or sends nonsense.
static int receive_frame(void)
{
	for (;;) {
		unsigned int wanted = FRAME_HEADER_SIZE;
		if (frame_received >= FRAME_HEADER_SIZE) {
			unsigned int length;
			memcpy(&length, frame + 1, sizeof(length));
			if (length > FRAME_MAX_PAYLOAD)
				return -1;
			wanted += length;
			if (frame_received == wanted)
				return 1;
		}
		ssize_t count = read(port, frame + frame_received, wanted - frame_received);
		if (count == 0)
			return -1;
		if (count < 0)
			return 0;
		frame_received += count;
		client_spoke = 1;
	}
}

// Makes room for the next frame. Returns the length of this one's payload, which stays in place
// until receive_frame() is called again.
static unsigned int finish_frame(void)
{
	unsigned int length = frame_received - FRAME_HEADER_SIZE;
	frame_received = 0;
	return length;
}

// Copies the payload to where it survives the next frame. Returns 0 if there is no space left.
static char *keep_string(unsigned int length)
{
	if (strings_used + length + 1 > sizeof(strings))
		return 0;
	char *copy = strings + strings_used;
	memcpy(copy, frame + FRAME_HEADER_SIZE, length);
	copy[length] = 0;
	strings_used += length + 1;
	return copy;
}

static void add_string(char **list, unsigned int *count, unsigned int limit, unsigned int length)
{
	if (*count == limit)
		return;
	char *string = keep_string(length);
	if (string)
		list[(*count)++] = string;
}

static void forget_command(void)
{
	argument_count = variable_count = strings_used = 0;
	directory = 0;
	close_fd(&terminal.ours);
	close_fd(&terminal.theirs);
}

static const char *search_path(void)
{
	const char *path = DEFAULT_PATH;
	for (unsigned int i = 0; i < variable_count; i++) {
		if (!strncmp(variables[i], "PATH=", 5))
			path = variables[i] + 5;
	}
	return path;
}

// What execvp() does in a C library. Returns only on failure, with the reason in errno.
static void execute(void)
{
	const char *name = arguments[0];
	if (strchr(name, '/')) {
		execve(name, arguments, variables);
		return;
	}

	unsigned int name_size = strlen(name) + 1;
	const char *path = search_path();
	while (*path) {
		static char candidate[4096];
		const char *colon = strchr(path, ':');
		unsigned int length = colon ? (unsigned int)(colon - path) : strlen(path);
		if (length + 1 + name_size <= sizeof(candidate)) {
			memcpy(candidate, path, length);
			candidate[length] = '/';
			memcpy(candidate + length + 1, name, name_size);
			execve(candidate, arguments, variables);
			if (errno != ENOENT && errno != ENOTDIR)
				return;
		}
		path += length;
		if (colon)
			path++;
	}
}

// The new process: becomes the command, or explains why not.
static void __attribute__((noreturn)) become_command(int input, int output, int errors)
{
	setsid(); // a process group of its own, so that we can kill all of it
	if (terminal.theirs >= 0)
		adopt_terminal(terminal.theirs);
	dup2(input, 0);
	dup2(output, 1);
	dup2(errors, 2);
	syscall(__NR_close_range, 3, ~0U, 0);

	if (directory && chdir(directory)) {
		dprintf(2, "fvm: cannot enter %s\n", directory);
		_exit(126);
	}
	execute();
	int reason = errno;
	dprintf(2, "fvm: cannot run %s: error %d\n", arguments[0], reason);
	_exit(reason == ENOENT ? 127 : 126);
}

static struct process start_in_terminal(void)
{
	int pid = fork();
	if (pid == 0)
		become_command(terminal.theirs, terminal.theirs, terminal.theirs);
	// Once the command and its children have closed theirs too, we learn that nothing will
	// follow
	close_fd(&terminal.theirs);
	set_fd(terminal.ours, F_SETFL, O_RDWR | O_NONBLOCK);
	return (struct process){
	    .pid = pid,
	    .exit_fd = pid > 0 ? syscall(__NR_pidfd_open, pid, 0) : -1,
	    .input = dup(terminal.ours),
	    .output = dup(terminal.ours),
	    .errors = -1,
	};
}

// If this fails, pid is negative.
static struct process start_process(void)
{
	if (terminal.theirs >= 0)
		return start_in_terminal();
	int input[2] = {-1, -1}, output[2] = {-1, -1}, errors[2] = {-1, -1};
	int pid = -1;
	if (!pipe(input) && !pipe(output) && !pipe(errors))
		pid = fork();
	if (pid == 0)
		become_command(input[0], output[1], errors[1]);
	close_fd(&input[0]);
	close_fd(&output[1]);
	close_fd(&errors[1]);

	set_fd(input[1], F_SETFL, O_NONBLOCK);
	set_fd(output[0], F_SETFL, O_NONBLOCK);
	set_fd(errors[0], F_SETFL, O_NONBLOCK);
	set_fd(input[1], F_SETPIPE_SZ, PIPE_SIZE);
	set_fd(output[0], F_SETPIPE_SZ, PIPE_SIZE);

	return (struct process){
	    .pid = pid,
	    .exit_fd = pid > 0 ? syscall(__NR_pidfd_open, pid, 0) : -1,
	    .input = input[1],
	    .output = output[0],
	    .errors = errors[0],
	};
}

// Sends the client some of what the process wrote. Returns 1 if there was something, 0 if not (yet,
// or no more), and -1 when the client is gone.
static int forward(int *from, char type)
{
	static unsigned char buffer[FRAME_HEADER_SIZE + 32768];
	if (*from < 0)
		return 0;
	ssize_t count = read(*from, buffer + FRAME_HEADER_SIZE, sizeof(buffer) - FRAME_HEADER_SIZE);
	if (count == 0 || (count < 0 && errno != EAGAIN)) // a terminal ends with an error
		close_fd(from);
	if (count <= 0)
		return 0;
	return send_frame(type, buffer, count) ? 1 : -1;
}

static void write_pending_input(int input)
{
	ssize_t count = write(input, pending + pending_offset, pending_length - pending_offset);
	if (count > 0)
		pending_offset += count;
	int refused = count < 0 && errno != EAGAIN; // the process has closed its input
	if (refused || pending_offset == pending_length)
		pending_length = pending_offset = 0;
}

// Handles what a client may send while its command runs. Returns 0 when the client is gone.
static int receive_while_running(struct process *process)
{
	int received = receive_frame();
	if (received <= 0)
		return received == 0;
	unsigned int length = finish_frame();
	switch (frame[0]) {
	case FRAME_STDIN:
		if (process->input >= 0) {
			memcpy(pending, frame + FRAME_HEADER_SIZE, length);
			pending_length = length;
			pending_offset = 0;
		}
		break;
	case FRAME_STDIN_END:
		close_fd(&process->input);
		break;
	case FRAME_TERMINAL:
		set_terminal_size(terminal.ours, frame + FRAME_HEADER_SIZE, length);
		break;
	case FRAME_KILL:
		kill(-process->pid, SIGKILL);
		break;
	}
	return 1;
}

// Passes input and output on until the process ends. Returns 0 when the client is gone first.
static int serve_process(struct process *process)
{
	pending_length = pending_offset = 0;
	for (;;) {
		// While input is pending we read nothing from the client, so there is never more
		// than one frame of it.
		struct pollfd waiting[] = {
		    {port, pending_length ? 0 : POLLIN, 0},
		    {process->output, POLLIN, 0},
		    {process->errors, POLLIN, 0},
		    {process->exit_fd, POLLIN, 0},
		    {pending_length ? process->input : -1, POLLOUT, 0},
		};
		poll(waiting, 5, -1);
		if (waiting[1].revents && forward(&process->output, FRAME_STDOUT) < 0)
			return 0;
		if (waiting[2].revents && forward(&process->errors, FRAME_STDERR) < 0)
			return 0;
		if (waiting[4].revents)
			write_pending_input(process->input);
		if (waiting[0].revents & POLLHUP)
			return 0;
		if (waiting[0].revents & POLLIN && !receive_while_running(process))
			return 0;
		if (waiting[3].revents)
			return 1;
	}
}

// Sends what is left in the pipes. It does not wait for them to be closed, because processes that
// the command left in the background may keep them open. Returns 0 when the client is gone.
static int forward_rest(struct process *process)
{
	for (;;) {
		int output = forward(&process->output, FRAME_STDOUT);
		int errors = forward(&process->errors, FRAME_STDERR);
		if (output < 0 || errors < 0)
			return 0;
		if (!output && !errors)
			return 1;
	}
}

static int exit_code(int wait_status)
{
	int signal = wait_status & 127;
	return signal ? 128 + signal : (wait_status >> 8) & 255;
}

// Runs the command that the client has described. Returns 0 when the client is gone.
static int run_command(void)
{
	arguments[argument_count] = 0;
	variables[variable_count] = 0;
	struct process process = start_process();
	int code = 126;
	int connected = 1;

	if (process.pid > 0) {
		int wait_status = 0;
		connected = serve_process(&process);
		if (!connected)
			kill(-process.pid, SIGKILL);
		waitpid(process.pid, &wait_status, 0);
		code = exit_code(wait_status);
	}
	if (connected)
		connected = forward_rest(&process);

	close_fd(&process.input);
	close_fd(&process.output);
	close_fd(&process.errors);
	close_fd(&process.exit_fd);
	while (waitpid(-1, 0, WNOHANG) > 0) {
		// As process 1 we inherit orphans, and have to collect them when they end.
	}

	unsigned char report[FRAME_HEADER_SIZE + sizeof(code)];
	memcpy(report + FRAME_HEADER_SIZE, &code, sizeof(code));
	return connected && send_frame(FRAME_EXIT, report, sizeof(code));
}

// The number in the name depends on how many serial devices the VM has.
static int open_port(void)
{
	static char name[] = "/dev/vport0p1";
	static char *const digit = name + sizeof("/dev/vport") - 1;
	static int found;

	if (found)
		return open(name, O_RDWR | O_NONBLOCK, 0);
	for (*digit = '0'; *digit <= '9'; (*digit)++) {
		int fd = open(name, O_RDWR | O_NONBLOCK, 0);
		if (fd >= 0) {
			found = 1;
			return fd;
		}
	}
	return -1;
}

// Gets ready for a new client. Returns 0 if there is no port.
//
// This has to close and reopen the port after every client that has sent something. The hypervisor
// lets the next client in only once it sees that. Without it, we could miss that the client has
// changed, and take the first bytes of the new one for the rest of what the old one was sending.
// The hypervisor decides by the same rule (has the client sent anything?) whether to wait for us,
// so client_spoke must not mean anything else.
static int accept_next_client(void)
{
	close_fd(&port);
	frame_received = 0;
	client_spoke = 0;
	forget_command();

	port = open_port();
	if (port < 0)
		return 0;
	// Edge-triggered: a port without a client reports a hangup all the time, and we would never
	// sleep. We only want to hear about changes.
	struct epoll_event event = {.events = EPOLLIN | EPOLLHUP | EPOLLET};
	syscall(__NR_epoll_ctl, port_changes, EPOLL_CTL_ADD, port, &event);
	return 1;
}

static void wait_for_change(void)
{
	struct epoll_event event;
	syscall(__NR_epoll_wait, port_changes, &event, 1, -1);
}

static void handle_frame(void)
{
	unsigned int length = finish_frame();
	switch (frame[0]) {
	case FRAME_ARGUMENT:
		add_string(arguments, &argument_count, COMMAND_MAX_ARGUMENTS, length);
		break;
	case FRAME_VARIABLE:
		add_string(variables, &variable_count, COMMAND_MAX_VARIABLES, length);
		break;
	case FRAME_DIRECTORY:
		directory = keep_string(length);
		break;
	case FRAME_TERMINAL:
		if (terminal.ours < 0)
			terminal = open_terminal();
		set_terminal_size(terminal.ours, frame + FRAME_HEADER_SIZE, length);
		break;
	case FRAME_START:
		if (argument_count && !run_command())
			accept_next_client();
		forget_command();
		break;
	default:
		break; // input for a command that has already ended
	}
}

static void __attribute__((noreturn)) serve_clients(void)
{
	for (;;) {
		int received = receive_frame();
		if (received > 0)
			handle_frame();
		else if (received < 0 && client_spoke)
			accept_next_client();
		else
			wait_for_change();
	}
}

// Has the hypervisor save the VM as it is now. Every VM started from that snapshot continues with
// the return from this function.
static int take_snapshot(void)
{
	int control = open("/sys/kernel/fastvm/snapshot", O_WRONLY, 0);
	if (control < 0)
		return 0;
	int written = write(control, "1", 1) == 1;
	int reason = errno;
	close(control);
	errno = reason;
	return written;
}

int main(int argc, char **argv)
{
	port_changes = syscall(__NR_epoll_create1, 0);
	if (!accept_next_client()) {
		dprintf(2, "fvm-agent: no channel to the host; start the VM with -x\n");
		return 1;
	}
	if (argc > 1 && !strcmp(argv[1], "snapshot") && !take_snapshot()) {
		dprintf(2, "fvm-agent: taking the snapshot failed: error %d\n", errno);
		return 1;
	}
	serve_clients();
}
