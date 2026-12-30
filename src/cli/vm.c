// SPDX-License-Identifier: GPL-2.0-only
// Starts VMs, and keeps track of those that stay running.
//
// Each of those has some files in a private directory:
//   NAME.direct  a socket on which the VM accepts direct connections
//   NAME.pid
//   NAME.from    the path of the snapshot it was started from
//   NAME.disk    the path of its disk, if it writes to a file
//   NAME.blocked what its gatekeeper has blocked, if it has one
#define _GNU_SOURCE
#include "vm.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "../agent/protocol.h"
#include "../vmm/snapshot_start.h"
#include "fvm.h"
#include "guest_channel.h"
#include "image.h"
#include "launch_time.h"
#include "places.h"

#define NAME_CHARACTERS "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-"
#define NAME_MAX_LENGTH 40

// Where fastvm finds its files. list_arguments() tells it.
#define CHANNEL_FD 3
#define PLACE_FD 4
#define DIRECT_FD 5
#define IMAGE_FD 6

// From here on, file descriptors are not in the way of those
#define FIRST_FREE_FD 10

// Refuses a directory that somebody else could have prepared for us, as is possible in /tmp.
static const char *runtime_directory(void)
{
	static char directory[200];
	const char *base = getenv("XDG_RUNTIME_DIR");
	if (base && *base)
		snprintf(directory, sizeof(directory), "%s/fvm", base);
	else
		snprintf(directory, sizeof(directory), "/tmp/fvm-%u", getuid());

	struct stat info;
	mkdir(directory, 0700);
	if (lstat(directory, &info) || !S_ISDIR(info.st_mode) || info.st_uid != getuid() ||
	    info.st_mode & 077)
		die("%s must be a directory that belongs to you and that nobody else can access",
		    directory);
	return directory;
}

// While somebody holds this, nobody else starts or stops a VM. Ends when the result is closed, also
// by the end of the process.
static int lock_runtime_directory(void)
{
	int directory = open(runtime_directory(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (directory < 0 || flock(directory, LOCK_EX))
		die("cannot lock %s: %s", runtime_directory(), strerror(errno));
	return directory;
}

void check_vm_name(const char *name)
{
	size_t length = strlen(name);
	if (!length || length > NAME_MAX_LENGTH || name[0] == '.' ||
	    strspn(name, NAME_CHARACTERS) != length)
		die("'%s' cannot be the name of a VM: use up to %d letters, digits and _ . - and "
		    "do not start with a dot",
		    name, NAME_MAX_LENGTH);
}

static struct sockaddr_un socket_address(const char *name)
{
	struct sockaddr_un address = {.sun_family = AF_UNIX};
	check_vm_name(name);
	int length = snprintf(address.sun_path, sizeof(address.sun_path), "%s/%s.direct",
			      runtime_directory(), name);
	if (length >= (int)sizeof(address.sun_path))
		die("the path %s/%s.direct is too long: use a shorter name or XDG_RUNTIME_DIR",
		    runtime_directory(), name);
	return address;
}

static void vm_file_path(char *path, size_t size, const char *name, const char *extension)
{
	check_vm_name(name);
	snprintf(path, size, "%s/%s.%s", runtime_directory(), name, extension);
}

static void write_vm_file(const char *name, const char *extension, const char *text)
{
	char path[PATH_MAX];
	vm_file_path(path, sizeof(path), name, extension);
	FILE *file = fopen(path, "we");
	if (!file || fprintf(file, "%s\n", text) < 0 || fclose(file))
		die("cannot write %s: %s", path, strerror(errno));
}

static void forget_vm(const char *name)
{
	static const char *const extensions[] = {"direct", "pid", "from", "disk", "blocked"};
	for (size_t i = 0; i < sizeof(extensions) / sizeof(*extensions); i++) {
		char path[PATH_MAX];
		vm_file_path(path, sizeof(path), name, extensions[i]);
		unlink(path);
	}
}

static void find_hypervisor(char *path, size_t size)
{
	const char *chosen = getenv("FASTVM");
	if (chosen)
		snprintf(path, size, "%s", chosen);
	else
		path_next_to_fvm(path, size, "fastvm");
}

// What a VM gets from us, as open files. -1 for those that it does not get.
struct vm_files {
	int channel; // a socket, connected to the only client. The VM ends when that leaves
	int direct;  // a listening socket. The VM then stays
	int place;
	int image; // see image_lock_fd()
};

// list needs room for 24 pointers. The last one is NULL.
static void list_arguments(char **list, const char *snapshot, const struct vm_files *vm_files,
			   const struct vm_options *options)
{
	static char own_disk[PATH_MAX + 4];
	const char *sandbox = getenv("FVM_SANDBOX");
	if (options->own_disk)
		snprintf(own_disk, sizeof(own_disk), "%s,rw", options->own_disk);
	const char *pairs[][2] = {
	    {"-r", snapshot},
	    {"-d", options->own_disk ? own_disk : NULL},
	    {"-x", vm_files->channel >= 0 ? "fd:3" : NULL},
	    {"-V", vm_files->direct >= 0 ? "listenfd:5" : NULL},
	    {"-g", options->disk_limit},
	    {"-n", options->network},
	    {"-q", options->write_budget},
	    {"-W", options->record_ms},
	    {"-l", vm_files->place >= 0 ? "4" : NULL},
	    {"-l", vm_files->image >= 0 ? "6" : NULL},
	    {"-S", sandbox && *sandbox ? sandbox : NULL},
	};
	*list++ = "fastvm";
	for (size_t i = 0; i < sizeof(pairs) / sizeof(*pairs); i++) {
		if (!pairs[i][1])
			continue;
		*list++ = (char *)pairs[i][0];
		*list++ = (char *)pairs[i][1];
	}
	*list = NULL;
}

// Whoever captures our output waits until nobody can write to it any more. A VM that stays running
// must therefore not have our stdout or stderr. Its messages come through a pipe instead. Once we
// have exited nobody reads that, which fastvm ignores.
static void redirect_files(posix_spawn_file_actions_t *files, const struct vm_files *vm_files,
			   int messages, bool show_console)
{
	posix_spawn_file_actions_addopen(files, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
	if (show_console) {
		posix_spawn_file_actions_adddup2(files, STDERR_FILENO, STDOUT_FILENO);
	} else {
		posix_spawn_file_actions_addopen(files, STDOUT_FILENO, "/dev/null", O_WRONLY, 0);
		posix_spawn_file_actions_adddup2(files, messages, STDERR_FILENO);
	}
	if (vm_files->channel >= 0)
		posix_spawn_file_actions_adddup2(files, vm_files->channel, CHANNEL_FD);
	// The others last, because the channel may have one of these numbers until now
	if (vm_files->place >= 0)
		posix_spawn_file_actions_adddup2(files, vm_files->place, PLACE_FD);
	if (vm_files->direct >= 0)
		posix_spawn_file_actions_adddup2(files, vm_files->direct, DIRECT_FD);
	if (vm_files->image >= 0)
		posix_spawn_file_actions_adddup2(files, vm_files->image, IMAGE_FD);
}

// How much memory the VM may use at most, in MiB. What it writes to its disk is kept in memory,
// too.
static long most_memory(const char *snapshot, const struct vm_options *options)
{
	struct snapshot_start start;
	int fd = open(snapshot, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		die("cannot open %s: %s", snapshot, strerror(errno));
	bool is_complete = read(fd, &start, sizeof(start)) == sizeof(start) &&
			   !memcmp(start.magic, SNAPSHOT_MAGIC, sizeof(SNAPSHOT_MAGIC));
	close(fd);
	if (!is_complete)
		die("%s is not a complete snapshot of this version", snapshot);
	return (start.ram_size >> 20) + strtol(options->write_budget, NULL, 10);
}

// Closes the files here, except for the channel.
static struct vm start_vm(const char *snapshot, const struct vm_options *options,
			  const struct vm_files *vm_files, bool in_background)
{
	char program[PATH_MAX + 16];
	char *arguments[24];
	find_hypervisor(program, sizeof(program));
	list_arguments(arguments, snapshot, vm_files, options);

	int messages[2]; // for reading, for writing
	if (pipe2(messages, O_CLOEXEC))
		die("cannot make a pipe: %s", strerror(errno));
	posix_spawn_file_actions_t files;
	posix_spawn_file_actions_init(&files);
	redirect_files(&files, vm_files, messages[1], options->show_console);
	posix_spawnattr_t attributes;
	posix_spawnattr_init(&attributes);
	if (in_background)
		posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSID);

	struct vm vm = {.messages = messages[0], .blocked_log = -1};
	launch_begins();
	int error = posix_spawn(&vm.pid, program, &files, &attributes, arguments, environ);
	if (error)
		die("cannot run %s: %s", program, strerror(error));
	posix_spawn_file_actions_destroy(&files);
	posix_spawnattr_destroy(&attributes);
	close(messages[1]);
	if (vm_files->place >= 0)
		close(vm_files->place);
	if (vm_files->direct >= 0)
		close(vm_files->direct);
	return vm;
}

static bool needs_gatekeeper(const struct vm_options *options)
{
	return options->allowed.count || (options->report_blocked && !options->network);
}

static int listen_for_clients(const char *name)
{
	struct sockaddr_un address = socket_address(name);
	unlink(address.sun_path);
	int low = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	int listener = fcntl(low, F_DUPFD_CLOEXEC, FIRST_FREE_FD);
	close(low);
	if (bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 64))
		die("cannot listen on %s: %s", address.sun_path, strerror(errno));
	return listener;
}

// A place where only the gatekeeper finds the VM, because the file is gone at once.
static int listen_for_gatekeeper(int *socket_file)
{
	char name[NAME_MAX_LENGTH];
	snprintf(name, sizeof(name), "private-%d", getpid());
	int listener = listen_for_clients(name);
	struct sockaddr_un address = socket_address(name);
	*socket_file = open(address.sun_path, O_PATH | O_CLOEXEC);
	unlink(address.sun_path);
	if (*socket_file < 0)
		die("cannot open %s: %s", address.sun_path, strerror(errno));
	return listener;
}

// Takes over both files, and leaves the log to the VM.
static void add_gatekeeper(struct vm *vm, const struct allowlist *allowed, int socket_file, int log)
{
	if (socket_file < 0 || log < 0)
		die("cannot prepare the connections to allowed servers: %s", strerror(errno));
	fcntl(log, F_SETFL, O_APPEND);
	vm->blocked_log = log;
	vm->gatekeeper = start_gatekeeper(allowed, socket_file, log);
	close(socket_file);
}

bool wait_for_servers(const struct vm *vm)
{
	return vm->blocked_log < 0 || wait_for_gatekeeper(&vm->gatekeeper);
}

struct vm start_private_vm(const char *snapshot, const struct vm_options *options, int *channel)
{
	int place = -1;
	if (!options->record_ms) // while an image is prepared, others may be waiting for that
		place = take_place(most_memory(snapshot, options), options->patience);
	int socket_file = -1;
	int direct = needs_gatekeeper(options) ? listen_for_gatekeeper(&socket_file) : -1;
	int ends[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends))
		die("cannot make a socket: %s", strerror(errno));
	const struct vm_files vm_files = {
	    .channel = ends[1],
	    .direct = direct,
	    .place = place,
	    .image = image_lock_fd(),
	};
	struct vm vm = start_vm(snapshot, options, &vm_files, false);
	close(ends[1]);
	*channel = ends[0];
	if (needs_gatekeeper(options))
		add_gatekeeper(&vm, &options->allowed, socket_file,
			       memfd_create("blocked", MFD_CLOEXEC));
	return vm;
}

static void refuse_name_in_use(const char *name)
{
	if (connect_to_vm(name) >= 0)
		die("a VM named %s is already running (to stop it: fvm stop %s)", name, name);
}

int open_blocked_log(const char *name)
{
	char path[PATH_MAX];
	vm_file_path(path, sizeof(path), name, "blocked");
	return open(path, O_RDWR | O_CLOEXEC);
}

struct vm start_named_vm(const char *snapshot, const struct vm_options *options, const char *name)
{
	refuse_name_in_use(name);
	// Before locking the directory: otherwise nobody could stop a VM while we wait
	int place = take_place(most_memory(snapshot, options), options->patience);
	int lock = lock_runtime_directory();
	refuse_name_in_use(name); // again, because now it stays that way

	umask(077);
	forget_vm(name); // one that has ended may have left files
	const struct vm_files vm_files = {
	    .channel = -1,
	    .direct = listen_for_clients(name),
	    .place = place,
	    .image = options->own_disk ? -1 : image_lock_fd(),
	};
	char *full_path = realpath(snapshot, NULL);
	write_vm_file(name, "from", full_path ? full_path : snapshot);
	free(full_path);
	if (options->own_disk) {
		write_vm_file(name, "disk", options->own_disk);
		invalidate_snapshot(options->own_disk);
	}
	struct vm vm = start_vm(snapshot, options, &vm_files, true);

	char pid[16];
	snprintf(pid, sizeof(pid), "%d", vm.pid);
	write_vm_file(name, "pid", pid);
	if (needs_gatekeeper(options)) {
		write_vm_file(name, "blocked", "");
		add_gatekeeper(&vm, &options->allowed,
			       open(socket_address(name).sun_path, O_PATH | O_CLOEXEC),
			       open_blocked_log(name));
	}
	close(lock);
	return vm;
}

void show_messages(const struct vm *vm, int patience)
{
	char text[4096];
	struct pollfd readable = {vm->messages, POLLIN, 0};
	while (poll(&readable, 1, patience) > 0) {
		ssize_t length = read(vm->messages, text, sizeof(text));
		if (length <= 0)
			return;
		write_all(STDERR_FILENO, text, length, 0);
	}
}

int connect_directly(const char *name)
{
	struct sockaddr_un address = socket_address(name);
	int connection = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (connect(connection, (struct sockaddr *)&address, sizeof(address))) {
		close(connection);
		return -1;
	}
	return connection;
}

int connect_to_vm(const char *name)
{
	int connection = connect_directly(name);
	if (connection >= 0)
		write_all(connection, (char[]){DIRECT_COMMANDS}, 1, 0);
	return connection;
}

// The VM may have ended long ago, and its process number may belong to something else by now.
static bool is_vm_process(pid_t pid)
{
	char path[64], program[64] = "";
	snprintf(path, sizeof(path), "/proc/%d/comm", pid);
	FILE *file = fopen(path, "r");
	if (!file)
		return false;
	bool matches = fgets(program, sizeof(program), file) && !strcmp(program, "fastvm\n");
	fclose(file);
	return matches;
}

static bool read_vm_file(char *text, size_t size, const char *name, const char *extension)
{
	char path[PATH_MAX];
	vm_file_path(path, sizeof(path), name, extension);
	FILE *file = fopen(path, "re");
	if (!file)
		return false;
	bool has_text = fgets(text, size, file);
	fclose(file);
	if (has_text)
		text[strcspn(text, "\n")] = '\0';
	return has_text;
}

void read_snapshot_path(char *path, size_t size, const char *name)
{
	if (!read_vm_file(path, size, name, "from"))
		die("cannot find out which image the VM %s was started from", name);
}

bool read_disk_path(char *path, size_t size, const char *name)
{
	return read_vm_file(path, size, name, "disk");
}

void stop_vm(const char *name)
{
	char text[16];
	int lock = lock_runtime_directory();
	int pid = read_vm_file(text, sizeof(text), name, "pid") ? atoi(text) : 0;
	if (pid < 2)
		die("no running VM named %s (to see all: fvm ls)", name);
	if (is_vm_process(pid))
		kill(pid, SIGKILL);
	forget_vm(name);
	close(lock);
}

void list_vms(void)
{
	DIR *directory = opendir(runtime_directory());
	if (!directory)
		return;
	struct dirent *entry;
	while ((entry = readdir(directory))) {
		char *extension = strrchr(entry->d_name, '.');
		if (!extension || strcmp(extension, ".pid"))
			continue;
		*extension = '\0';
		char disk[PATH_MAX];
		bool has_disk = read_disk_path(disk, sizeof(disk), entry->d_name);
		int connection = connect_to_vm(entry->d_name);
		if (connection >= 0)
			printf("%s\trunning%s\n", entry->d_name, has_disk ? ", kept" : "");
		else if (!has_disk)
			printf("%s\tdead\n", entry->d_name);
		close(connection);
	}
	closedir(directory);
}
