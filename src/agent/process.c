// SPDX-License-Identifier: GPL-2.0-only
// Starting commands, with pipes or in a terminal.
#include "process.h"
#include "nolibc.h"

#define PIPE_SIZE (1 << 20)
#define DEFAULT_PATH "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"

void close_fd(int *fd)
{
	if (*fd >= 0)
		close(*fd);
	*fd = -1;
}

int set_fd(int fd, int operation, long argument)
{
	return syscall(__NR_fcntl, fd, operation, argument); // nolibc has no fcntl()
}

// nolibc has no signal(). This is how the kernel wants it.
static void set_signal_handler(int signal, unsigned long handler)
{
	struct {
		unsigned long handler, flags, restorer, mask;
	} action = {.handler = handler};
	syscall(__NR_rt_sigaction, signal, &action, 0, sizeof(action.mask));
}

void survive_broken_pipes(void)
{
	set_signal_handler(SIGPIPE, 1); // SIG_IGN
}

void allow_killing_for_memory(int allow)
{
	const char *score = allow ? "0" : "-1000";
	int fd = open("/proc/self/oom_score_adj", O_WRONLY, 0);
	if (fd >= 0) {
		write(fd, score, strlen(score));
		close(fd);
	}
}

void forget_children(void)
{
	set_signal_handler(SIGCHLD, 1);
}

void remember_children(void)
{
	set_signal_handler(SIGCHLD, 0);
}

int exit_code(int wait_status)
{
	int signal = wait_status & 127;
	return signal ? 128 + signal : (wait_status >> 8) & 255;
}

static const char *search_path(char **variables)
{
	const char *path = DEFAULT_PATH;
	for (; *variables; variables++) {
		if (!strncmp(*variables, "PATH=", 5))
			path = *variables + 5;
	}
	return path;
}

// What execvp() does in a C library. Returns only on failure, with the reason in errno.
static void execute(const struct command *command)
{
	const char *name = command->arguments[0];
	if (strchr(name, '/')) {
		execve(name, command->arguments, command->variables);
		return;
	}

	unsigned int name_size = strlen(name) + 1;
	const char *path = search_path(command->variables);
	while (*path) {
		static char candidate[4096];
		const char *colon = strchr(path, ':');
		unsigned int length = colon ? (unsigned int)(colon - path) : strlen(path);
		if (length + 1 + name_size <= sizeof(candidate)) {
			memcpy(candidate, path, length);
			candidate[length] = '/';
			memcpy(candidate + length + 1, name, name_size);
			execve(candidate, command->arguments, command->variables);
			if (errno != ENOENT && errno != ENOTDIR)
				return;
		}
		path += length;
		if (colon)
			path++;
	}
}

// The new process: becomes the command, or explains why not.
static void __attribute__((noreturn)) become_command(const struct command *command, int input,
						     int output, int errors)
{
	set_signal_handler(SIGPIPE, 0); // SIG_DFL
	allow_killing_for_memory(1);
	setsid(); // a process group of its own, so that we can kill all of it
	if (command->terminal.theirs >= 0)
		adopt_terminal(command->terminal.theirs);
	dup2(input, 0);
	dup2(output, 1);
	dup2(errors, 2);
	syscall(__NR_close_range, 3, ~0U, 0);

	if (command->directory && chdir(command->directory)) {
		dprintf(2, "fvm: cannot enter %s\n", command->directory);
		_exit(126);
	}
	execute(command);
	int reason = errno;
	dprintf(2, "fvm: cannot run %s: error %d\n", command->arguments[0], reason);
	_exit(reason == ENOENT ? 127 : 126);
}

static struct process start_in_terminal(const struct command *command)
{
	const struct terminal *terminal = &command->terminal;
	int pid = fork();
	if (pid == 0)
		become_command(command, terminal->theirs, terminal->theirs, terminal->theirs);
	set_fd(terminal->ours, F_SETFL, O_RDWR | O_NONBLOCK);
	return (struct process){
	    .pid = pid,
	    .exit_fd = pid > 0 ? syscall(__NR_pidfd_open, pid, 0) : -1,
	    .input = dup(terminal->ours),
	    .output = dup(terminal->ours),
	    .errors = -1,
	};
}

struct process start_process(const struct command *command)
{
	if (command->terminal.theirs >= 0)
		return start_in_terminal(command);
	int input[2] = {-1, -1}, output[2] = {-1, -1}, errors[2] = {-1, -1};
	int pid = -1;
	if (!pipe(input) && !pipe(output) && !pipe(errors))
		pid = fork();
	if (pid == 0)
		become_command(command, input[0], output[1], errors[1]);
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
