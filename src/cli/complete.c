// SPDX-License-Identifier: GPL-2.0-only
// Tells the shells what can come next on the command line. See src/completion/.
#define _GNU_SOURCE
#include "complete.h"

#include <ctype.h>
#include <limits.h>
#include <signal.h>
#include <stdbool.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#include "fvm.h"
#include "home.h"
#include "image.h"
#include "kept.h"
#include "layers.h"
#include "setup.h"
#include "vm.h"

#define MAX_LISTING (1 << 20)
#define MAX_LISTING_SECONDS 1

// The shell puts this on the command line of the user. File names in a VM, and names in a fvm.toml
// that came with a project, are made by others. So nothing that could mean something to a shell.
static bool is_harmless(const char *word)
{
	for (; *word; word++)
		if (!isalnum((unsigned char)*word) && !strchr("._-+@%,=:/", *word))
			return false;
	return true;
}

static void offer(const char *name, const char *ending, const char *description)
{
	if (*name && *name != '-' && is_harmless(name))
		printf("%s%s\t%s\n", name, ending, description);
}

// ---- from the help texts

static bool ends_thought(const char *text)
{
	return (strchr(".;:", text[0]) && isspace((unsigned char)text[1])) ||
	       !strncmp(text, " (", 2) || !strncmp(text, "\n\n", 2) ||
	       !strncmp(text, "\n  -", 4); // the next option
}

// The description goes on in the next line, but is only shown up to where one can stop reading.
static void offer_explained(const char *word, size_t length, const char *description)
{
	printf("%.*s\t", (int)length, word);
	for (const char *c = description; *c && !ends_thought(c); c++) {
		if (!isspace((unsigned char)*c))
			putchar(*c);
		else if (c[1] && !isspace((unsigned char)c[1]))
			putchar(' ');
	}
	putchar('\n');
}

// The first sentence below the usage
static void offer_command(const struct completed_command *command)
{
	const char *start = strstr(command->help, "\n\n");
	offer_explained(command->name, strlen(command->name), start ? start + 2 : "");
}

// Goes through the lines that describe an option, such as "  -t SECONDS     give up after ..."
static const char *next_option(const char *help)
{
	const char *line = strstr(help, "\n  -");
	return line ? line + 3 : NULL;
}

static bool has_argument(const char *option)
{
	option += strcspn(option, " \n");
	return option[0] == ' ' && option[1] != ' ';
}

static void offer_options(const char *help)
{
	for (const char *option = help; (option = next_option(option));) {
		const char *description = option + strcspn(option, "\n");
		const char *gap = strstr(option, "  "); // also if it is in the next line
		if (gap)
			description = gap + strspn(gap, " ");
		offer_explained(option, strcspn(option, " \n"), description);
	}
	printf("--help\tshow what this command does\n");
}

static bool expects_argument(const char *help, const char *word)
{
	const size_t length = strlen(word);
	for (const char *option = help; (option = next_option(option));)
		if (strcspn(option, " \n") == length && !strncmp(option, word, length))
			return has_argument(option);
	return false;
}

static void offer_argument_of(const char *option)
{
	if (!strcmp(option, "-i"))
		printf(":directories\n");
	if (!strcmp(option, "-n"))
		printf("user\tthe internet\n"
		       "user,lan\tthe internet, the local network and this computer\n");
}

// ---- names

static void offer_running(const char *name, bool is_running)
{
	if (is_running)
		offer(name, "", "running VM");
}

static void offer_dead(const char *name, bool is_running)
{
	if (!is_running)
		offer(name, "", "dead VM");
}

static void offer_as_place(const char *name, bool is_running)
{
	if (is_running)
		offer(name, ":", "running VM");
}

static void offer_kept(const char *name)
{
	offer(name, "", "stopped VM");
}

static void offer_image(const char *name)
{
	offer(name, "", "image");
}

static void offer_checkpoint(const char *name, const char *layer_path)
{
	(void)layer_path;
	offer(name, "", "checkpoint");
}

static void offer_setup(const char *name)
{
	offer(name, "", "setup");
}

static void offer_setting(const char *name, const char *meaning)
{
	offer(name, "", meaning);
}

// ---- files in a VM

// Returns what is in a directory of the VM, one name per line, with a / behind directories.
static char *list_in_vm(const char *vm, const char *directory)
{
	static char listing[MAX_LISTING + 1];
	char *arguments[] = {"sh", "-c", "cd -- \"$1\" && ls -1ApL", "sh", (char *)directory, NULL};
	char *variables[] = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin", NULL};
	const int channel = connect_to_vm(vm);
	const int file = memfd_create("listing", MFD_CLOEXEC);
	if (channel < 0 || file < 0)
		return listing;
	// The VM may send without end
	signal(SIGXFSZ, SIG_IGN);
	setrlimit(RLIMIT_FSIZE, &(struct rlimit){MAX_LISTING, MAX_LISTING});
	const struct guest_command command = {
	    .arguments = arguments,
	    .variables = variables,
	    .deadline = deadline_after(MAX_LISTING_SECONDS),
	    .input = -1,
	    .output = file,
	    .errors = STDERR_FILENO,
	};
	run_in_guest(channel, &command);
	const ssize_t length = pread(file, listing, MAX_LISTING, 0);
	listing[length > 0 ? length : 0] = '\0';
	return listing;
}

// `word` is NAME:PATH, and `path` the part behind the colon.
static void offer_paths_in_vm(const char *word, const char *path)
{
	char vm[NAME_MAX + 1], directory[PATH_MAX], place[PATH_MAX];
	const char *slash = strrchr(path, '/');
	const char *typed = slash ? slash + 1 : path; // of the name in that directory
	const char *start = *path == '/' ? "" : HOME_IN_VM "/";
	snprintf(vm, sizeof(vm), "%.*s", (int)(path - 1 - word), word);
	if (path[0] == '~' && path[1] == '/')
		path += 2;
	snprintf(directory, sizeof(directory), "%s%.*s", start, (int)(typed - path), path);
	char *rest = list_in_vm(vm, directory);
	for (char *name; (name = strsep(&rest, "\n"));) {
		if (!*name || !is_harmless(name) || (*name == '.' && *typed != '.'))
			continue;
		snprintf(place, sizeof(place), "%.*s%s", (int)(typed - word), word, name);
		printf("%s\t\n", place);
	}
}

static void offer_paths(const char *word)
{
	const size_t length = strcspn(word, ":/");
	if (word[length] == ':') {
		offer_paths_in_vm(word, word + length + 1);
		return;
	}
	for_each_vm(offer_as_place);
	printf(":files\n");
}

// ---- all together

static void offer_places(unsigned places, const char *word)
{
	if (places & RUNNING_VMS)
		for_each_vm(offer_running);
	if (places & DEAD_VMS)
		for_each_vm(offer_dead);
	if (places & KEPT_VMS)
		for_each_kept_vm(offer_kept);
	if (places & CHECKPOINTS)
		for_each_checkpoint(fvm_home(), offer_checkpoint);
	if (places & IMAGES)
		for_each_image(offer_image);
	if (places & SETTINGS)
		for_each_setting(offer_setting);
	if (places & LIMITS)
		printf("vms=\thow many VMs may run at once\n"
		       "memory=\thow much memory they may use, in MiB\n");
	if (places & PATHS)
		offer_paths(word);
	if (places & SETUPS) // the last, because it exits if there is a mistake in fvm.toml
		for_each_setup(offer_setup);
}

static void complete_arguments(const struct completed_command *command, char **words)
{
	const char *option = NULL; // whose argument comes next
	int position = 0;
	for (; words[1]; words++) {
		if (option)
			option = NULL;
		else if (!strcmp(*words, "--"))
			return; // what follows is for the VM
		else if (**words != '-')
			position++;
		else if (expects_argument(command->help, *words))
			option = *words;
	}
	if (option)
		offer_argument_of(option);
	else if (**words == '-' && !position)
		offer_options(command->help);
	else if (position < 2)
		offer_places(command->arguments[position], *words);
}

void complete(const struct completed_command *commands, size_t count, char **words)
{
	if (!words[0])
		return;
	if (words[1] && !strcmp(words[0], "image")) {
		words[0] = "complete"; // it is a command of that tool as well
		run_image_tool(words - 1);
	}
	for (size_t i = 0; i < count; i++) {
		if (!words[1])
			offer_command(&commands[i]);
		else if (!strcmp(words[0], commands[i].name))
			complete_arguments(&commands[i], words + 1);
	}
	if (!words[1])
		printf("image\tBuild, import, export, list and remove images\n");
}
