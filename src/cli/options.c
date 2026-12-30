// SPDX-License-Identifier: GPL-2.0-only
// The options of fvm's commands, from the command line and from setups.
#define _GNU_SOURCE
#include "options.h"

#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <string.h>
#include <unistd.h>

#include "../agent/protocol.h"
#include "fvm.h"

#define KEEP_OPTION 256             // --keep has no short form
#define ALLOW_OPTION 257            // nor has --allow
#define DEFAULT_VARIABLES 3         // see main()
#define MAX_WRITE_BUDGET (1l << 40) // MiB
noreturn void explain_usage(const char *command, const char *help)
{
	int first_line = strcspn(help, "\n");
	fprintf(stderr, "%.*s\nFor more: fvm %s --help\n", first_line, help, command);
	exit(EXIT_FVM_FAILED);
}

static void add_variable(struct options *options, char *variable)
{
	int count = 0;
	while (options->command.variables[count])
		count++;
	if (count == COMMAND_MAX_VARIABLES)
		die("too many -e: the limit is %d environment variables", COMMAND_MAX_VARIABLES);
	options->command.variables[count] = variable;
}

void use_terminal(struct options *options)
{
	static char variable[100]; // tells programs in the VM what our terminal can do
	const char *type = getenv("TERM");
	if (options->command.in_terminal)
		return;
	options->command.in_terminal = true;
	snprintf(variable, sizeof(variable), "TERM=%s", type && *type ? type : "xterm-256color");
	add_variable(options, variable);
}

static double parse_seconds(char option, const char *text)
{
	char *end;
	double seconds = strtod(text, &end);
	if (end == text || *end || !isfinite(seconds) || seconds <= 0)
		die("-%c needs a number of seconds above 0, not '%s'", option, text);
	return seconds;
}

static const char *check_write_budget(const char *text)
{
	char *end;
	errno = 0;
	long mib = strtol(text, &end, 10);
	if (end == text || *end || errno || mib < 0 || mib > MAX_WRITE_BUDGET)
		die("-q needs a whole number of MiB, not '%s'", text);
	return text;
}

char **parse_options(struct options *options, const char *command, const char *help, int argc,
		     char **argv)
{
	static const struct option long_options[] = {
	    {"help", no_argument, NULL, 'h'},
	    {"keep", no_argument, NULL, KEEP_OPTION},
	    {"allow", required_argument, NULL, ALLOW_OPTION},
	    {0}};
	int option;
	optind = 2;
	// The + stops at the first argument that is not an option: the rest is for the command.
	while ((option = getopt_long(argc, argv, "+n:t:Tw:e:q:i:o:W:vh", long_options, NULL)) !=
	       -1) {
		switch (option) {
		case 'n':
			options->vm.network = optarg;
			break;
		case 't':
			options->time_limit = parse_seconds(option, optarg);
			break;
		case 'T':
			use_terminal(options);
			break;
		case 'w':
			options->command.directory = optarg;
			break;
		case 'e':
			add_variable(options, optarg);
			break;
		case 'q':
			options->vm.write_budget = check_write_budget(optarg);
			options->has_write_budget = true;
			break;
		case 'i':
			options->upload = optarg;
			break;
		case 'o':
			options->download = optarg;
			break;
		case 'W':
			options->vm.patience = parse_seconds(option, optarg);
			break;
		case ALLOW_OPTION:
			allow_server(&options->vm.allowed, optarg);
			break;
		case KEEP_OPTION:
			options->keep = true;
			break;
		case 'v':
			options->vm.show_console = true;
			break;
		case 'h':
			fputs(help, stdout);
			exit(0);
		default:
			explain_usage(command, help);
		}
	}
	if (options->vm.network && options->vm.allowed.count)
		die("use either -n or --allow: a VM with a network can reach more than is allowed");
	return argv + optind;
}

static bool has_variable(const struct options *options, const char *variable)
{
	size_t name_length = strcspn(variable, "=") + 1;
	for (char **i = options->command.variables + DEFAULT_VARIABLES; *i; i++) {
		if (!strncmp(*i, variable, name_length))
			return true;
	}
	return false;
}

void use_setup(struct options *options, const struct setup *setup)
{
	options->vm.report_blocked = true;
	if (!options->vm.network && setup->all_servers && !options->vm.allowed.count)
		options->vm.network = "user";
	for (char **server = setup->servers; !options->vm.network && server && *server; server++) {
		if (strcmp(*server, "*"))
			allow_server(&options->vm.allowed, *server);
	}
	if (setup->disk && !options->has_write_budget) {
		options->vm.write_budget = check_write_budget(setup->disk);
		options->has_write_budget = true;
	}
}

void use_setup_for_command(struct options *options, const struct setup *setup)
{
	if (!options->upload)
		options->upload = setup->copy;
	if (!options->command.directory)
		options->command.directory = setup->directory;
	if (!options->time_limit)
		options->time_limit = setup->time;
	for (char **variable = setup->variables; variable && *variable; variable++) {
		if (!has_variable(options, *variable))
			add_variable(options, *variable);
	}
}
