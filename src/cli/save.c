// SPDX-License-Identifier: GPL-2.0-only
// fvm save: the agent in the VM sends the disk, and fvm-image makes an image from it.
#include "save.h"

#include <limits.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

#include "fvm.h"
#include "home.h"
#include "host_program.h"
#include "image.h"
#include "origin.h"
#include "vm.h"
#include "vm_files.h"

int save_vm(const char *vm_name, const char *image_name, const struct guest_command *settings)
{
	char path[PATH_MAX], tool[PATH_MAX];
	struct origin origin;
	int channel = connect_to_vm(vm_name);
	if (channel < 0)
		die("no running VM named %s (to see all: fvm ls)", vm_name);
	vm_file_path(path, sizeof(path), vm_name, "origin");
	if (!read_origin(path, &origin) || !origin.image)
		die("cannot find out which image the VM %s was started from", vm_name);
	path_next_to_fvm(tool, sizeof(tool), "fvm-image");
	setenv("FVM_HOME", fvm_home(), 1);

	char *receive[] = {tool, "receive", (char *)image_name, origin.image, NULL};
	struct host_program receiver = start_host_program(receive, STDIN_FILENO);
	signal(SIGPIPE, SIG_IGN); // if it gives up, writing to it fails, and it has said why
	struct guest_command send = {
	    .arguments = (char *[]){"/fastvm/agent", "send-disk", NULL},
	    .variables = settings->variables,
	    .deadline = settings->deadline,
	    .input = -1,
	    .output = receiver.pipe,
	    .errors = STDERR_FILENO,
	};
	return finish_host_program(receiver, run_in_guest(channel, &send));
}
