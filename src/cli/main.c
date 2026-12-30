// SPDX-License-Identifier: GPL-2.0-only
// fvm: runs commands in virtual machines that start from a snapshot. This is its command line.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "../agent/protocol.h"
#include "files.h"
#include "forward.h"
#include "fvm.h"
#include "guest_channel.h"
#include "help.h"
#include "home.h"
#include "image.h"
#include "kept.h"
#include "launch_time.h"
#include "limits.h"
#include "merge_pages.h"
#include "options.h"
#include "places.h"
#include "save.h"
#include "setup.h"
#include "vm.h"

#define HOME_IN_VM "/root"
#define DEFAULT_UPLOAD_DIRECTORY "/work"
#define DEFAULT_WRITE_BUDGET "4096" // MiB
#define NO_DISK_LIMIT "16777216"    // MiB. 16 TiB is as big as a file on ext4 can be
#define START_TIME_LIMIT 10         // seconds until a new VM has to respond
#define RECORDED_TIME "1000"        // milliseconds of a VM's start at most, see record_start()
#define LAST_MESSAGE_WAIT 300       // milliseconds for a VM that failed to say why

struct subcommand {
	const char *name;
	int min_arguments, max_arguments; // max: -1 for any number
	int (*run)(struct options *options, char **arguments);
	const char *help;
};

static int connect_or_die(const char *name)
{
	int channel = connect_to_vm(name);
	if (channel < 0)
		die("no running VM named %s (to see all: fvm ls)", name);
	return channel;
}

static void choose_shell(struct options *options)
{
	static char *shell[] = {"/bin/sh", "-c",
				"command -v bash >/dev/null && exec bash -l; exec sh -l", NULL};
	options->command.arguments = shell;
	if (!options->command.directory && !options->upload)
		options->command.directory = HOME_IN_VM;
	if (isatty(STDIN_FILENO) && isatty(STDOUT_FILENO))
		use_terminal(options);
}

// The command follows the name of the image or VM, usually after a "--".
static void choose_command(struct options *options, char **arguments)
{
	char **command = arguments + 1;
	if (!*command) {
		choose_shell(options);
		return;
	}
	if (!strcmp(*command, "--"))
		command++;
	if (!*command)
		die("there is no command to run after the --");
	options->command.arguments = command;
}

// Splits VM_DIR=HOST_DIR. Checks what it can before the work is done and would be lost.
static char *split_download(char *text)
{
	char *host_directory = text ? strrchr(text, '=') : NULL;
	if (!text)
		return NULL;
	if (!host_directory || host_directory == text || !host_directory[1])
		die("-o needs a directory in the VM and one here, such as /work/out=./result");
	*host_directory++ = '\0';
	if (!access(host_directory, F_OK))
		die("%s already exists, but -o needs a new directory", host_directory);
	return host_directory;
}

// Also after a failure: then the files may say why. Returns the status for both together.
static int download(int channel, struct options *options, const char *host_directory, int status)
{
	options->command.deadline = deadline_after(options->time_limit);
	options->command.when_started = NULL;
	int copied = pull_directory(channel, &options->command, options->download, host_directory);
	if (copied)
		fprintf(stderr, "fvm: could not copy all of %s out of the VM\n", options->download);
	return status || !copied ? status : EXIT_FVM_FAILED;
}

static int run(struct options *options, char **arguments)
{
	const struct setup *setup = find_setup(arguments[0]);
	const char *image = setup ? setup->image : arguments[0];
	bool has_own_time_limit = options->time_limit;
	if (setup) {
		use_setup(options, setup);
		use_setup_for_command(options, setup);
	}
	if (options->keep)
		die("run always throws the VM away; use fvm start --keep");
	choose_command(options, arguments);
	options->command.when_started = launch_is_done;
	const char *host_directory = split_download(options->download);
	const char *snapshot = find_snapshot(image);
	int channel, status = 0;
	struct vm vm = start_private_vm(snapshot, &options->vm, &channel);
	if (!wait_for_servers(&vm)) {
		show_messages(&vm, LAST_MESSAGE_WAIT);
		die("the VM did not start (to see its console: fvm run -v ...)");
	}
	// Counts for the upload and the command together, but not for preparing the image or
	// waiting for other VMs to end.
	options->command.deadline = deadline_after(options->time_limit);

	if (options->upload) {
		if (!options->command.directory)
			options->command.directory = DEFAULT_UPLOAD_DIRECTORY;
		status = push_directory(channel, &options->command, options->upload,
					options->command.directory);
		if (status == EXIT_FVM_FAILED)
			fprintf(stderr, "fvm: could not copy %s into the VM\n", options->upload);
	}
	bool is_ready = status == 0;
	if (is_ready)
		status = run_in_guest(channel, &options->command);
	// Or the command itself has ended with this
	bool has_failed = is_ready && status == EXIT_FVM_FAILED;
	if (host_directory)
		status = download(channel, options, host_directory, status);

	show_messages(&vm, status == EXIT_FVM_FAILED ? LAST_MESSAGE_WAIT : 0);
	// We do not wait for the VM to be gone: that takes the kernel tens of milliseconds.
	kill(vm.pid, SIGKILL);
	if (vm.blocked_log >= 0) {
		kill(vm.gatekeeper.pid, SIGKILL);
		show_blocked(vm.blocked_log, 0, setup ? setup->name : NULL);
	}
	if (status == EXIT_TIME_LIMIT && setup && setup->time && !has_own_time_limit)
		fprintf(stderr, "fvm: ended after %s (to allow more: fvm set %s time 1h)\n",
			setup->time_text, setup->name);
	if (has_failed)
		fprintf(stderr, "fvm: the VM ended before the command did\n");
	return status;
}

// For "start --keep IMAGE NAME", and for "start NAME" with one that was kept before.
static const char *choose_kept_vm(struct options *options, const char *image, const char *name)
{
	int running = connect_to_vm(name);
	if (running >= 0)
		die("a VM named %s is already running", name);
	options->vm.disk_limit =
	    options->has_write_budget ? options->vm.write_budget : NO_DISK_LIMIT;
	options->vm.write_budget = "0"; // for what is kept in memory
	if (image)
		create_kept_vm(image, name);
	return prepare_kept_vm(name, &options->vm);
}

static const char *choose_snapshot(struct options *options, const char *image, const char *name)
{
	if (options->keep && !image)
		die("--keep needs an image and a name: fvm start --keep IMAGE NAME");
	if (options->keep || !image)
		return choose_kept_vm(options, image, name);
	if (is_kept_vm(name))
		die("there already is a VM named %s (to start it: fvm start %s; to delete it: fvm "
		    "rm %s)",
		    name, name, name);
	return find_snapshot(image);
}

static int start(struct options *options, char **arguments)
{
	const char *image = arguments[1] ? arguments[0] : NULL;
	const char *name = arguments[1] ? arguments[1] : arguments[0];
	if (options->upload)
		die("start has no option -i; use fvm push after it");
	if (options->download)
		die("start has no option -o; use fvm pull later");
	if (options->command.in_terminal)
		die("start has no option -T; use fvm exec -T after it");
	const struct setup *setup = image ? find_setup(image) : NULL;
	if (setup) {
		image = setup->image;
		use_setup(options, setup);
		if (setup->copy || setup->time || setup->directory || setup->variables)
			fprintf(stderr, "fvm: copy, directory, time and env of a setup are only "
					"for fvm run\n");
	}
	const char *snapshot = choose_snapshot(options, image, name);
	struct vm vm = start_named_vm(snapshot, &options->vm, name);

	struct guest_command check = options->command;
	check.arguments = (char *[]){"/bin/true", NULL};
	check.deadline = deadline_after(START_TIME_LIMIT);
	check.input = -1;
	check.when_started = launch_is_done;
	check.output = STDERR_FILENO;
	int channel = connect_to_vm(name);
	if (channel < 0 || run_in_guest(channel, &check) || !wait_for_servers(&vm)) {
		show_messages(&vm, LAST_MESSAGE_WAIT);
		kill(vm.pid, SIGKILL);
		stop_vm(name);
		die("the VM did not start (to see its console: fvm start -v ...)");
	}
	show_messages(&vm, 0);
	if (options->vm.own_disk)
		unlink(snapshot); // it was good for this one start, and is big
	return 0;
}

static int exec(struct options *options, char **arguments)
{
	choose_command(options, arguments);
	options->command.deadline = deadline_after(options->time_limit);
	int channel = connect_or_die(arguments[0]);
	int blocked_log = open_blocked_log(arguments[0]);
	off_t seen = lseek(blocked_log, 0, SEEK_END);
	int status = run_in_guest(channel, &options->command);
	if (status == EXIT_FVM_FAILED)
		fprintf(stderr, "fvm: lost the connection to the VM\n");
	if (blocked_log >= 0)
		show_blocked(blocked_log, seen, NULL);
	return status;
}

static int push(struct options *options, char **arguments)
{
	options->command.deadline = deadline_after(options->time_limit);
	return push_directory(connect_or_die(arguments[0]), &options->command, arguments[1],
			      arguments[2]);
}

static int pull(struct options *options, char **arguments)
{
	options->command.deadline = deadline_after(options->time_limit);
	return pull_directory(connect_or_die(arguments[0]), &options->command, arguments[1],
			      arguments[2]);
}

static int save(struct options *options, char **arguments)
{
	options->command.deadline = deadline_after(options->time_limit);
	return save_vm(arguments[0], arguments[1], &options->command);
}

static int forward(struct options *options, char **arguments)
{
	(void)options;
	return forward_ports(arguments[0], arguments + 1);
}

static int stop(struct options *options, char **arguments)
{
	char disk[PATH_MAX];
	if (read_disk_path(disk, sizeof(disk), arguments[0]))
		return stop_kept_vm(arguments[0], disk, &options->command);
	stop_vm(arguments[0]);
	return 0;
}

static int rm(struct options *options, char **arguments)
{
	(void)options;
	remove_kept_vm(arguments[0]);
	return 0;
}

static int list(struct options *options, char **arguments)
{
	(void)options;
	(void)arguments;
	list_vms();
	list_kept_vms();
	return 0;
}

static int limits(struct options *options, char **arguments)
{
	(void)options;
	if (*arguments)
		change_limits(arguments);
	show_places();
	return 0;
}

static int new(struct options *options, char **arguments)
{
	(void)options;
	return new_setup(arguments);
}

static int allow(struct options *options, char **arguments)
{
	(void)options;
	return allow_servers(arguments);
}

static int set(struct options *options, char **arguments)
{
	(void)options;
	return change_setup(arguments);
}

static int show(struct options *options, char **arguments)
{
	(void)options;
	return show_setups(arguments);
}

static int init(struct options *options, char **arguments)
{
	(void)options;
	(void)arguments;
	init_project();
	return 0;
}

static int version(struct options *options, char **arguments)
{
	(void)options;
	(void)arguments;
	puts(FVM_ID);
	return 0;
}

static const struct subcommand subcommands[] = {
    {"run", 1, -1, run, help_run},       {"start", 1, 2, start, help_start},
    {"exec", 1, -1, exec, help_exec},    {"push", 3, 3, push, help_push},
    {"pull", 3, 3, pull, help_pull},     {"stop", 1, 1, stop, help_stop},
    {"save", 2, 2, save, help_save},     {"forward", 1, 17, forward, help_forward},
    {"ls", 0, 0, list, help_ls},         {"limits", 0, 2, limits, help_limits},
    {"init", 0, 0, init, help_init},     {"version", 0, 0, version, help_version},
    {"rm", 1, 1, rm, help_rm},           {"new", 2, 2, new, help_new},
    {"allow", 2, -1, allow, help_allow}, {"set", 3, -1, set, help_set},
    {"show", 0, 1, show, help_show},
};

static const struct subcommand *find_subcommand(const char *name)
{
	for (size_t i = 0; i < sizeof(subcommands) / sizeof(*subcommands); i++) {
		if (!strcmp(subcommands[i].name, name))
			return &subcommands[i];
	}
	die("there is no command '%s' (to see all: fvm --help)", name);
}

// If our caller has closed stdin, stdout or stderr, the next file we open would take its place, and
// we would mistake one for the other.
static void ensure_standard_files(void)
{
	int fd;
	do {
		fd = open("/dev/null", O_RDWR);
	} while (fd >= 0 && fd <= STDERR_FILENO);
	close(fd);
}

// Starts a copy that runs a shell, which most commands need, and then `command`. When that is done,
// fastvm records which part of the snapshot was used. Returns the exit status of the command.
static int record_start(struct options *options, const char *snapshot, const char *command)
{
	char script[4096];
	if (snprintf(script, sizeof(script), "command -v bash >/dev/null && bash -lc true\n%s",
		     command) >= (int)sizeof(script))
		die("the command to record is too long");
	int channel, nowhere = open("/dev/null", O_RDWR | O_CLOEXEC);
	options->vm.record_ms = RECORDED_TIME;
	options->command.arguments = (char *[]){"/bin/sh", "-c", script, NULL};
	options->command.input = options->command.output = options->command.errors = nowhere;
	struct vm vm = start_private_vm(snapshot, &options->vm, &channel);
	int status = run_in_guest(channel, &options->command);
	close(channel);
	waitpid(vm.pid, NULL, 0); // it writes to the snapshot until then
	merge_cached_pages(snapshot);
	return status;
}

// Commands that are not in the help, because only fvm-image needs them.
static void help_fvm_image(struct options *options, int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "key")) {
		print_snapshot_key(argv[2]);
		exit(0);
	}
	if (argc == 4 && !strcmp(argv[1], "record"))
		exit(record_start(options, argv[2], argv[3]));
}

int main(int argc, char **argv)
{
	ensure_standard_files();
	if (argc < 2) {
		fputs(help_overview, stderr);
		return EXIT_FVM_FAILED;
	}
	if (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h") || !strcmp(argv[1], "help")) {
		fputs(help_overview, stdout);
		return 0;
	}
	if (!strcmp(argv[1], "image"))
		run_image_tool(argv + 1);
	static char *variables[COMMAND_MAX_VARIABLES + 1] = {
	    "HOME=" HOME_IN_VM,
	    "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin",
	    "LANG=C.UTF-8",
	};
	struct options options = {
	    .vm = {.write_budget = DEFAULT_WRITE_BUDGET},
	    .command = {.variables = variables,
			.input = STDIN_FILENO,
			.output = STDOUT_FILENO,
			.errors = STDERR_FILENO},
	};
	help_fvm_image(&options, argc, argv);
	const struct subcommand *subcommand = find_subcommand(argv[1]);
	char **arguments = parse_options(&options, subcommand->name, subcommand->help, argc, argv);
	int count = argc - (int)(arguments - argv);
	if (count < subcommand->min_arguments ||
	    (subcommand->max_arguments >= 0 && count > subcommand->max_arguments))
		explain_usage(subcommand->name, subcommand->help);
	return subcommand->run(&options, arguments);
}
