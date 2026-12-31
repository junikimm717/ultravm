// SPDX-License-Identifier: GPL-2.0-only
// fvm fork and fvm checkpoint: save a VM while it goes on, and start others from that.
//
// fastvm does the saving, into a file that we give it, when the agent in the VM asks for it. See
// src/vmm/fork_control.h. Both may be controlled by a hostile guest, so all that they get to decide
// is the content of the new file. Which files belong to it is decided here: fastvm may only choose
// among those that we have given to this VM before.
#define _GNU_SOURCE
#include "fork.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../vmm/snapshot_start.h"
#include "fvm.h"
#include "home.h"
#include "kept.h"
#include "launch_time.h"
#include "layers.h"
#include "remembered.h"
#include "start.h"
#include "vm_files.h"

#define SAVE_TIME_LIMIT 60 // seconds
#define MAX_REPORT (MAX_LAYERS * (PATH_MAX + 1) + 1000)

// ---- talking to fastvm

static int connect_for_saving(const char *name)
{
	struct sockaddr_un address = vm_socket_address(name, "fork");
	int connection = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (connect(connection, (struct sockaddr *)&address, sizeof(address)))
		die("the VM %s cannot be copied while it runs: %s", name,
		    errno == ECONNREFUSED ? "its disk is too big, or it is ending"
					  : strerror(errno));
	return connection;
}

static bool send_layer(int connection, const struct new_layer *layer)
{
	const int fds[] = {layer->writing, layer->reading};
	struct iovec data = {(void *)layer->path, strlen(layer->path)};
	union {
		char space[CMSG_SPACE(sizeof(fds))];
		struct cmsghdr aligned;
	} control = {0};
	struct msghdr message = {.msg_iov = &data,
				 .msg_iovlen = 1,
				 .msg_control = control.space,
				 .msg_controllen = sizeof(control.space)};
	struct cmsghdr *header = CMSG_FIRSTHDR(&message);
	header->cmsg_level = SOL_SOCKET;
	header->cmsg_type = SCM_RIGHTS;
	header->cmsg_len = CMSG_LEN(sizeof(fds));
	memcpy(CMSG_DATA(header), fds, sizeof(fds));
	return sendmsg(connection, &message, MSG_NOSIGNAL) == (ssize_t)data.iov_len;
}

// Reads until the end, or this many bytes. Returns false if that does not come in time.
static bool read_text(int connection, char *text, size_t size, double deadline)
{
	size_t length = 0;
	while (length < size) {
		struct pollfd readable = {connection, POLLIN, 0};
		double left = deadline - deadline_after(1e-9);
		if (left <= 0)
			return false;
		if (poll(&readable, 1, left * 1000 + 1) <= 0)
			continue;
		ssize_t count = read(connection, text + length, size - length);
		if (!count || (count < 0 && errno != EAGAIN && errno != EINTR))
			break;
		length += count > 0 ? count : 0;
	}
	text[length] = '\0';
	return true;
}

// Also works if there is no other program in the VM.
static bool ask_agent_to_save(const char *name, const struct options *options, double deadline)
{
	struct guest_command command = {
	    .arguments = (char *[]){"/fastvm/agent", "fork", NULL},
	    .variables = options->command.variables,
	    .deadline = deadline,
	    .input = -1,
	    .output = STDERR_FILENO,
	    .errors = STDERR_FILENO,
	};
	int channel = connect_to_vm(name);
	return channel >= 0 && !run_in_guest(channel, &command);
}

// Returns NULL, or what went wrong.
static const char *exchange(const char *name, struct new_layer *layer, char *report,
			    const struct options *options)
{
	const double deadline =
	    deadline_after(options->time_limit ? options->time_limit : SAVE_TIME_LIMIT);
	char answer[sizeof("ready\n")];
	int connection = connect_for_saving(name);
	bool is_sent = send_layer(connection, layer);
	close(layer->writing); // nobody but fastvm has it now
	// It may have to finish for somebody else first
	if (!is_sent || !read_text(connection, answer, sizeof(answer) - 1, deadline) ||
	    strcmp(answer, "ready\n"))
		return "it does not respond";
	bool has_asked = ask_agent_to_save(name, options, deadline);
	if (!has_asked)
		shutdown(connection, SHUT_WR); // or we would wait for what will not come
	if (!read_text(connection, report, MAX_REPORT, deadline))
		return "it took too long (to allow more: -t SECONDS)";
	close(connection);
	int number;
	if (sscanf(report, "failed %d", &number) == 1)
		return strerror(number);
	return has_asked ? NULL : "the agent in it failed";
}

// ---- checking what it says

// From here on, others trust the content of the file. fastvm could still change it if it had kept
// it open for writing. A lease for reading is only granted if nobody has that.
static bool is_only_read(const char *path)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	bool is_granted = fd >= 0 && !fcntl(fd, F_SETLEASE, F_RDLCK);
	if (fd >= 0)
		close(fd);
	return is_granted;
}

// Sets the files of the layer to those that the report lists, without the new one at its end. That
// of the image has another name there. Returns false if this VM may not use one of them.
static bool take_files(struct origin *layer, char *report, const struct origin *vm,
		       const char *new_path)
{
	char *image_file = layer->files.items[0], *rest;
	char *path = strtok_r(report, "\n", &rest); // the first line is not a path
	layer->files = layer->saved = (struct text_list){0};
	while ((path = strtok_r(NULL, "\n", &rest)) && strcmp(path, new_path)) {
		bool is_first = !layer->files.count;
		if (is_first ? strcmp(path, vm->files.items[0])
			     : !has_text(&vm->files, path) && !has_text(&vm->saved, path))
			return false;
		add_text(&layer->files, "%s", is_first ? image_file : path);
	}
	return path && !strtok_r(NULL, "\n", &rest) && layer->files.count &&
	       layer->files.count < MAX_LAYERS;
}

// ---- saving

static struct origin origin_of_vm(const char *name)
{
	char path[PATH_MAX], disk[PATH_MAX];
	struct origin origin;
	int connection = connect_to_vm(name);
	if (connection < 0)
		die("no running VM named %s (to see all: fvm ls)", name);
	close(connection);
	if (read_disk_path(disk, sizeof(disk), name))
		die("%s has a disk of its own (--keep), and others cannot use that. fvm save makes "
		    "an image from it",
		    name);
	vm_file_path(path, sizeof(path), name, "origin");
	if (!read_origin(path, &origin) || !origin.is_of_this_build)
		die("%s was started by another version of fvm", name);
	if (!origin.disk)
		die("%s was not started from an image, but from a snapshot file", name);
	return origin;
}

// fastvm will say later which files it uses. This is one that it may name.
static struct origin allow_layer(const char *name, const char *layer_path)
{
	char path[PATH_MAX];
	struct origin origin;
	vm_file_path(path, sizeof(path), name, "origin");
	FILE *file = fopen(path, "ae");
	if (!file || fprintf(file, "saved %s\n", layer_path) < 0 || fclose(file) ||
	    !read_origin(path, &origin))
		die("cannot write %s: %s", path, strerror(errno));
	return origin;
}

// Saves the VM. The result can be used like that of find_checkpoint(), and keeps the file from
// being deleted.
static struct origin save_running_vm(const char *name, const struct options *options)
{
	static char report[MAX_REPORT + 1];
	struct origin origin = origin_of_vm(name);
	delete_unused_layers(snapshot_of(&origin));
	struct new_layer layer = create_layer(&origin);
	const struct origin vm = allow_layer(name, layer.path);
	const char *problem = exchange(name, &layer, report, options);
	if (!problem && !is_only_read(layer.path))
		problem = "it still has the new file open, which must not happen: stop this VM";
	else if (!problem && !take_files(&origin, report, &vm, layer.path))
		problem = "it named files that it does not have: stop this VM";
	if (problem && *report) {
		delete_layer(layer.path);
	} else if (problem) { // then the VM may still save it, and need it from then on
		close(layer.reading);
		delete_unused_layers(layer.path);
	}
	if (problem)
		die("could not save %s: %s", name, problem);
	finish_layer(layer.path, &origin);
	add_text(&origin.files, "%s", layer.path);
	origin.lock = layer.reading;
	return origin;
}

int make_checkpoint(const char *name, const char *checkpoint, const struct options *options)
{
	char home[PATH_MAX];
	struct stat home_of_vm, our_home;
	check_checkpoint_name(checkpoint);
	const struct origin vm = origin_of_vm(name);
	home_of_file(home, sizeof(home), snapshot_of(&vm));
	if (stat(home, &home_of_vm) || stat(fvm_home(), &our_home) ||
	    home_of_vm.st_ino != our_home.st_ino || home_of_vm.st_dev != our_home.st_dev)
		die("%s was started from an image in %s, but the one for this directory is %s. "
		    "Checkpoints are kept with the image, so set FVM_HOME to that",
		    name, home, fvm_home());
	const struct origin saved = save_running_vm(name, options);
	name_checkpoint(checkpoint, snapshot_of(&saved));
	return 0;
}

// ---- branches

static void check_branch_names(char **branches)
{
	for (char **branch = branches; *branch; branch++) {
		refuse_name_in_use(*branch);
		if (is_kept_vm(*branch))
			die("there already is a VM named %s that keeps its disk", *branch);
		for (char **other = branches; other < branch; other++) {
			if (!strcmp(*other, *branch))
				die("%s is there twice, but each branch needs a name of its own",
				    *branch);
		}
	}
}

static void show_time(const char *name, int count, double begin)
{
	char what[100];
	if (count > 1)
		snprintf(what, sizeof(what), "%d branches of %s", count, name);
	else
		snprintf(what, sizeof(what), "Branch of %s", name);
	show_launch_time(what, (deadline_after(1e-9) - begin) * 1000);
}

int fork_vm(const char *name, char **branches, struct options *options)
{
	int count = 0, failed = 0;
	while (branches[count])
		count++;
	const struct origin vm = origin_of_vm(name);
	check_branch_names(branches);
	use_remembered_options(name, &options->vm, options->has_write_budget);
	int *places = calloc(count, sizeof(*places));
	struct vm *started = calloc(count, sizeof(*started));
	if (!places || !started)
		die("not enough memory");
	// Before saving: what is saved should not be old when they start
	reserve_places(places, count, &vm, &options->vm);
	const double begin = deadline_after(1e-9);
	const struct origin origin = save_running_vm(name, options);
	for (int i = 0; i < count; i++)
		started[i] = start_named_vm(&origin, &options->vm, branches[i], places[i]);
	for (int i = 0; i < count; i++) {
		if (is_ready(&started[i], branches[i], &options->command))
			continue;
		fprintf(stderr, "fvm: %s did not start\n", branches[i]);
		failed++;
	}
	if (!failed)
		show_time(name, count, begin);
	return failed ? EXIT_FVM_FAILED : 0;
}
