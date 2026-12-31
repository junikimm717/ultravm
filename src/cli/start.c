// SPDX-License-Identifier: GPL-2.0-only
// fvm start: VMs that stay.
#define _GNU_SOURCE
#include "start.h"

#include <signal.h>
#include <unistd.h>

#include "fvm.h"
#include "image.h"
#include "kept.h"
#include "launch_time.h"
#include "layers.h"
#include "setup.h"

#define NO_DISK_LIMIT "16777216" // MiB. 16 TiB is as big as a file on ext4 can be
#define START_TIME_LIMIT 10      // seconds until a new VM has to respond
#define LAST_MESSAGE_WAIT 300    // milliseconds for a VM that failed to say why

struct origin find_origin(const char *name)
{
	struct origin origin;
	if (find_checkpoint(name, &origin))
		return origin;
	const char *snapshot = find_snapshot(name);
	int lock = image_lock_fd();
	origin = origin_of_snapshot(snapshot, lock < 0 ? NULL : disk_of_snapshot(snapshot), name);
	origin.lock = lock;
	return origin;
}

// For "start --keep IMAGE NAME", and for "start NAME" with one that was kept before.
static struct origin find_kept_origin(struct options *options, const char *image, const char *name)
{
	options->vm.disk_limit =
	    options->has_write_budget ? options->vm.write_budget : NO_DISK_LIMIT;
	options->vm.write_budget = "0"; // for what is kept in memory
	if (image && is_checkpoint(image))
		die("--keep needs an image, and %s is a checkpoint", image);
	if (image && is_checkpoint(name))
		die("there already is a checkpoint named %s", name);
	if (image)
		create_kept_vm(image, name);
	return origin_of_snapshot(prepare_kept_vm(name, &options->vm), NULL, image);
}

static struct origin choose_origin(struct options *options, const char *image, const char *name)
{
	if (options->keep && !image)
		die("--keep needs an image and a name: fvm start --keep IMAGE NAME");
	if (options->keep || !image)
		return find_kept_origin(options, image, name);
	if (is_kept_vm(name))
		die("there already is a VM named %s (to start it: fvm start %s; to delete it: fvm "
		    "rm %s)",
		    name, name, name);
	return find_origin(image);
}

void show_last_messages(const struct vm *vm, bool has_failed)
{
	show_messages(vm, has_failed ? LAST_MESSAGE_WAIT : 0);
}

bool is_ready(const struct vm *vm, const char *name, const struct guest_command *settings)
{
	struct guest_command check = *settings;
	check.arguments = (char *[]){"/bin/true", NULL};
	check.deadline = deadline_after(START_TIME_LIMIT);
	check.input = -1;
	check.when_started = launch_is_done;
	check.output = STDERR_FILENO;
	int channel = connect_to_vm(name);
	bool is_good = channel >= 0 && !run_in_guest(channel, &check) && wait_for_servers(vm);
	show_last_messages(vm, !is_good);
	if (channel >= 0)
		close(channel);
	if (!is_good) {
		kill(vm->pid, SIGKILL);
		stop_vm(name);
	}
	return is_good;
}

int start_vm_to_stay(const char *image, const char *name, struct options *options)
{
	const struct setup *setup = image ? find_setup(image) : NULL;
	if (setup) {
		image = setup->image;
		use_setup(options, setup);
		if (setup->copy || setup->time || setup->directory || setup->variables)
			fprintf(stderr, "fvm: copy, directory, time and env of a setup are only "
					"for fvm run\n");
	}
	refuse_name_in_use(name);
	const struct origin origin = choose_origin(options, image, name);
	int place;
	reserve_places(&place, 1, &origin, &options->vm);
	struct vm vm = start_named_vm(&origin, &options->vm, name, place);
	if (!is_ready(&vm, name, &options->command))
		die("the VM did not start (to see its console: fvm start -v ...)");
	if (options->vm.own_disk)
		unlink(snapshot_of(&origin)); // it was good for this one start, and is big
	return 0;
}
