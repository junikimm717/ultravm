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
#include "complete.h"
#include "copy.h"
#include "files.h"
#include "fork.h"
#include "forward.h"
#include "fvm.h"
#include "guest_channel.h"
#include "help.h"
#include "home.h"
#include "image.h"
#include "kept.h"
#include "launch_time.h"
#include "layers.h"
#include "limits.h"
#include "merge_pages.h"
#include "options.h"
#include "places.h"
#include "save.h"
#include "setup.h"
#include "start.h"
#include "tree.h"
#include "vm.h"

#define DEFAULT_UPLOAD_DIRECTORY "/work"
#define DEFAULT_WRITE_BUDGET "4096" // MiB
#define RECORDED_TIME "1000"        // milliseconds of a VM's start at most, see record_start()
#define MAX_BRANCHES 1000

struct subcommand {
	const char *name;
	int min_arguments, max_arguments; // max: -1 for any number
	int (*run)(struct options *options, char **arguments);
	const char *help;
	unsigned completed[2]; // what the first two arguments can be, for complete()
};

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
	const struct origin origin = find_origin(image);
	int channel, status = 0;
	struct vm vm = start_private_vm(&origin, &options->vm, &channel);
	if (!wait_for_servers(&vm)) {
		show_last_messages(&vm, true);
		die("the VM did not start (to see its console: fvm run -v ...)");
	}
	// Counts for the upload and the command together, but not for preparing the image or
	// waiting for other VMs to end.
	options->command.deadline = deadline_after(options->time_limit);

	if (options->upload) {
		if (!options->command.directory)
			options->command.directory = DEFAULT_UPLOAD_DIRECTORY;
		status = push_directory(channel, &options->command, options->upload,
					options->command.directory, "");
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

	show_last_messages(&vm, status == EXIT_FVM_FAILED);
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

static int start(struct options *options, char **arguments)
{
	const char *image = arguments[1] ? arguments[0] : NULL;
	const char *name = arguments[1] ? arguments[1] : arguments[0];
	if (options->upload)
		die("start has no option -i; use fvm cp after it");
	if (options->download)
		die("start has no option -o; use fvm cp later");
	if (options->command.in_terminal)
		die("start has no option -T; use fvm exec -T after it");
	return start_vm_to_stay(image, name, options);
}

static int fork_command(struct options *options, char **arguments)
{
	return fork_vm(arguments[0], arguments + 1, options);
}

static int checkpoint(struct options *options, char **arguments)
{
	return make_checkpoint(arguments[0], arguments[1], options);
}

static int tree(struct options *options, char **arguments)
{
	(void)options;
	(void)arguments;
	show_tree();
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

static int copy_command(struct options *options, char **arguments)
{
	options->command.deadline = deadline_after(options->time_limit);
	return copy(arguments[0], arguments[1], &options->command);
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
	if (is_checkpoint(arguments[0]))
		remove_checkpoint(arguments[0]);
	else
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
    {"run", 1, -1, run, help_run, {SOURCES}},
    {"start", 1, 2, start, help_start, {SOURCES | KEPT_VMS}},
    {"exec", 1, -1, exec, help_exec, {RUNNING_VMS}},
    {"cp", 2, 2, copy_command, help_cp, {PATHS, PATHS}},
    {"stop", 1, 1, stop, help_stop, {RUNNING_VMS | DEAD_VMS}},
    {"save", 2, 2, save, help_save, {RUNNING_VMS, IMAGES}},
    {"forward", 1, 17, forward, help_forward, {RUNNING_VMS}},
    {"ls", 0, 0, list, help_ls, {0}},
    {"limits", 0, 2, limits, help_limits, {LIMITS, LIMITS}},
    {"init", 0, 0, init, help_init, {0}},
    {"version", 0, 0, version, help_version, {0}},
    {"rm", 1, 1, rm, help_rm, {KEPT_VMS | CHECKPOINTS}},
    {"new", 2, 2, new, help_new, {0, IMAGES}},
    {"allow", 2, -1, allow, help_allow, {SETUPS}},
    {"set", 3, -1, set, help_set, {SETUPS, SETTINGS}},
    {"show", 0, 1, show, help_show, {SETUPS}},
    {"tree", 0, 0, tree, help_tree, {0}},
    {"fork", 2, MAX_BRANCHES, fork_command, help_fork, {RUNNING_VMS}},
    {"checkpoint", 2, 2, checkpoint, help_checkpoint, {RUNNING_VMS}},
};

#define SUBCOMMAND_COUNT (sizeof(subcommands) / sizeof(*subcommands))

static const struct subcommand *find_subcommand(const char *name)
{
	for (size_t i = 0; i < SUBCOMMAND_COUNT; i++) {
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
	const struct origin origin = origin_of_snapshot(snapshot, disk_of_snapshot(snapshot), NULL);
	struct vm vm = start_private_vm(&origin, &options->vm, &channel);
	int status = run_in_guest(channel, &options->command);
	close(channel);
	waitpid(vm.pid, NULL, 0); // it writes to the snapshot until then
	merge_cached_pages(snapshot);
	return status;
}

static void complete_words(char **words)
{
	struct completed_command commands[SUBCOMMAND_COUNT];
	for (size_t i = 0; i < SUBCOMMAND_COUNT; i++)
		commands[i] = (struct completed_command){subcommands[i].name, subcommands[i].help,
							 subcommands[i].completed};
	complete(commands, SUBCOMMAND_COUNT, words);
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
	if (!strcmp(argv[1], "complete")) { // not in the help: for src/completion/
		complete_words(argv + 2);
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
