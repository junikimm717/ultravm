// SPDX-License-Identifier: GPL-2.0-only
// Ending the programs in a VM whose disk is kept.
#include "shut_down.h"
#include "nolibc.h"

#include <dirent.h>
#include <linux/fs.h>

#define PATIENCE_MS 10000 // for programs to save their data, as long as docker gives them
#define PAUSE_MS 20
#define PATH_SIZE 256

// The file that a process runs. Fails for threads of the kernel and for processes that have ended,
// which have none.
static int read_program(const char *pid, char *program)
{
	char path[64];
	snprintf(path, sizeof(path), "/proc/%s/exe", pid);
	ssize_t length = readlink(path, program, PATH_SIZE - 1);
	program[length < 0 ? 0 : length] = '\0';
	return length >= 0;
}

// Interactive shells ignore the request to end, but not that their terminal is gone.
static int has_terminal(const char *pid)
{
	char path[64], text[512];
	int terminal = 0;
	snprintf(path, sizeof(path), "/proc/%s/stat", pid);
	int fd = open(path, O_RDONLY, 0);
	ssize_t length = read(fd, text, sizeof(text) - 1);
	close(fd);
	text[length < 0 ? 0 : length] = '\0';
	// The name of the program is in parentheses, and may contain some itself. After it come
	// " STATE PARENT GROUP SESSION TERMINAL"
	const char *field = strrchr(text, ')');
	for (int i = 0; field && i < 5; i++)
		field = strchr(field + 1, ' ');
	if (field)
		terminal = atoi(field + 1);
	return terminal != 0;
}

static void end_process(const char *pid, int signal)
{
	int number = atoi(pid);
	kill(number, signal);
	if (signal == SIGTERM && has_terminal(pid))
		kill(number, SIGHUP);
	kill(number, SIGCONT); // one that is suspended would not react
}

// Sends a signal to all processes except those of the agent, or only counts them if it is 0.
static int for_all_processes(int signal)
{
	char own_program[PATH_SIZE], program[PATH_SIZE];
	struct dirent entry, *result;
	int count = 0;
	DIR *directory = opendir("/proc");
	if (!directory || !read_program("self", own_program))
		return 0;
	while (!readdir_r(directory, &entry, &result) && result) {
		if (entry.d_name[0] < '0' || entry.d_name[0] > '9' ||
		    !read_program(entry.d_name, program) || !strcmp(program, own_program))
			continue;
		count++;
		if (signal)
			end_process(entry.d_name, signal);
	}
	closedir(directory);
	return count;
}

// The space of deleted files is still taken on the computer until the disk is told about it.
static void give_back_space(void)
{
	struct fstrim_range everything = {.len = ~0ull};
	int root = open("/", O_RDONLY, 0);
	ioctl(root, FITRIM, &everything);
	close(root);
}

int shut_down(void)
{
	for_all_processes(SIGTERM);
	for (int waited = 0; waited < PATIENCE_MS && for_all_processes(0); waited += PAUSE_MS)
		msleep(PAUSE_MS);
	for_all_processes(SIGKILL);
	syscall(__NR_sync);
	give_back_space();
	return 0;
}
