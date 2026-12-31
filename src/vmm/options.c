// SPDX-License-Identifier: GPL-2.0-only
// The command line of fastvm.
#define _GNU_SOURCE
#include "options.h"
#include "util.h"
#include "vm.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MIN_MEMORY_MIB 64
#define MAX_MIB (UINT64_MAX >> 20) // so that it can be converted to bytes

static const char usage_text[] =
    "usage: fastvm -k VMLINUX [options]     boot a Linux kernel\n"
    "       fastvm -r SNAPSHOT [options]    start a copy of a saved VM\n"
    "\n"
    "Booting:\n"
    "  -k FILE        uncompressed kernel image (vmlinux)\n"
    "  -i FILE        initial RAM disk\n"
    "  -a TEXT        kernel command line\n"
    "  -m MIB         memory (default 512)\n"
    "  -p N           number of CPUs (default 1)\n"
    "  -s FILE        let the guest save itself to this snapshot, by writing 1 to\n"
    "                 /sys/kernel/fastvm/snapshot. The VM ends when that is done\n"
    "\n"
    "Starting from a snapshot:\n"
    "  -r FILE        the snapshot. Memory and CPUs are as they were when it was taken\n"
    "  -W MS          only learn which memory copies use in their first MS milliseconds,\n"
    "                 and record it in the snapshot. Later copies then start faster if the\n"
    "                 snapshot has to be read from disk\n"
    "\n"
    "  -L FILE        a snapshot that the one of -r is based on; can be repeated, the oldest\n"
    "                 first. Then -d is needed as well\n"
    "  -F listenfd:N  let programs on this computer save this VM while it goes on, through\n"
    "                 this listening socket. fork_control.h says how\n"
    "\n"
    "Devices:\n"
    "  -d FILE[,ro][,cow]\n"
    "                 disk image; can be repeated. ro: read-only, cow: writes are lost at\n"
    "                 the end. Otherwise the VM writes to the file, which no other VM can use\n"
    "                 then\n"
    "  -d FILE[,rw]   with -r: use these files instead of the original ones. They have to have\n"
    "                 the same content. rw: the VM writes to the file. Without it, writes are\n"
    "                 lost at the end\n"
    "  -q MIB         how much may be written to all disks with cow, and to those of a\n"
    "                 snapshot, before the guest gets I/O errors (default 4096)\n"
    "  -g MIB         let the first disk grow up to this size when the guest needs more, if the\n"
    "                 VM writes to its file and this computer has enough space\n"
    "  -n NETWORK     network card, connected to:\n"
    "       user      the internet, through passt. The guest does not reach this host or\n"
    "                 private networks. More options:\n"
    "                   ,fwd=[ADDRESS/]HOST_PORT:GUEST_PORT\n"
    "                                    forward a port to the guest; can be repeated\n"
    "                   ,lan             allow private networks and this host\n"
    "                   ,host-loopback   the gateway address leads to this host's loopback\n"
    "                   ,dns=off         no name resolution\n"
    "       tap:NAME  a tap device. With ,offload=off, copies of a snapshot of this VM can\n"
    "                 use other kinds of network, too\n"
    "       unix:PATH a Unix socket of passt or a compatible program\n"
    "       fd:N      an open file descriptor: a stream socket or a tap device\n"
    "       none      nothing\n"
    "                 All of them take ,mac=ADDRESS and ,mtu=N when booting\n"
    "  -x CHANNEL     byte channel to /dev/vport*p1 in the guest, connected to:\n"
    "       fd:N      an open stream socket. The VM ends when the other side closes it\n"
    "       listenfd:N, listen:PATH\n"
    "                 clients of a listening socket, one after the other\n"
    "       none      nothing\n"
    "  -V SOCKET      direct connections to a program in the guest that listens on port 1024 of\n"
    "                 its vsock. Every client of the socket gets one. The guest cannot open any\n"
    "       listenfd:N, listen:PATH, none\n"
    "\n"
    "Running many VMs:\n"
    "  -l FD          keep this open file descriptor until the VM has ended and its memory is\n"
    "                 free. A lock on it then shows others that the VM is there. Can\n"
    "                 be given twice\n"
    "\n"
    "Security and debugging:\n"
    "  -S on|no-userns|off\n"
    "                 sandbox for this process (default on). no-userns: for hosts that forbid\n"
    "                 user namespaces\n"
    "  -c N           pin the VM's CPUs to the host's CPUs N, N+1, ...\n"
    "  -v             print timing and statistics at the end\n"
    "  -P US:FILE     record what the guest's kernel is doing every US microseconds\n"
    "\n"
    "On a terminal, Ctrl-A x ends the VM.\n";

// Numbers are checked completely, so that "4G" is an error and not 4.
static uint64_t parse_number(char option, const char *text, uint64_t min, uint64_t max)
{
	char *end;
	errno = 0;
	unsigned long long number = strtoull(text, &end, 10);
	if (!isdigit((unsigned char)*text) || *end || errno || number < min || number > max)
		die("-%c needs a whole number from %lu to %lu, not '%s'", option, min, max, text);
	return number;
}

__attribute__((noreturn)) static void usage_error(const char *problem)
{
	fprintf(stderr, "%sfastvm: %s\n", usage_text, problem);
	exit(2);
}

static enum sandbox_mode parse_sandbox_mode(const char *text)
{
	if (!strcmp(text, "on"))
		return SANDBOX_ON;
	if (!strcmp(text, "no-userns"))
		return SANDBOX_NO_USER_NAMESPACE;
	if (!strcmp(text, "off"))
		return SANDBOX_OFF;
	usage_error("-S must be on, no-userns or off");
}

static void parse_profile(struct options *options, char *text)
{
	char *colon = strchr(text, ':');
	if (!colon)
		usage_error("-P needs an interval in microseconds and a file, like 100:FILE");
	*colon = 0;
	options->profile_interval_us = parse_number('P', text, 1, INT_MAX);
	options->profile_path = colon + 1;
}

static void parse_disk(struct options *options, char *specification)
{
	if (options->disk_count == MAX_DEVICES)
		usage_error("too many disks");
	options->disks[options->disk_count++] = specification;
}

// Other programs that we start must not have it: they can outlive the VM.
static void hold_file(struct options *options, const char *text)
{
	if (options->held_count == MAX_HELD_FDS)
		usage_error("too many options -l");
	int fd = parse_number('l', text, STDERR_FILENO + 1, INT_MAX);
	if (fcntl(fd, F_SETFD, FD_CLOEXEC))
		die_errno("file descriptor %d of -l", fd);
	options->held_fds[options->held_count++] = fd;
}

// Returns whether it is one of those that are only for copies of a snapshot.
static bool parse_option_of_copy(struct options *options, int option, char *value)
{
	switch (option) {
	case 'r':
		options->snapshot_to_restore = value;
		return true;
	case 'L':
		if (options->older_layer_count == MAX_LAYERS - 1)
			usage_error("too many options -L");
		options->older_layers[options->older_layer_count++] = value;
		return true;
	case 'F':
		options->fork_socket = value;
		return true;
	case 'W':
		options->training_ms = parse_number(option, value, 1, INT_MAX);
		return true;
	}
	return false;
}

static void parse_option(struct options *options, int option, char *value)
{
	if (parse_option_of_copy(options, option, value))
		return;
	switch (option) {
	case 'k':
		options->kernel = value;
		break;
	case 'i':
		options->initrd = value;
		break;
	case 'a':
		options->command_line = value;
		break;
	case 'm':
		options->memory_mib = parse_number(option, value, MIN_MEMORY_MIB, MAX_MIB);
		break;
	case 'p':
		options->vcpu_count = parse_number(option, value, 1, MAX_VCPUS);
		break;
	case 'd':
		parse_disk(options, value);
		break;
	case 'n':
		if (options->network)
			usage_error("only one -n is possible");
		options->network = value;
		break;
	case 'x':
		options->channel = value;
		break;
	case 'V':
		options->direct = value;
		break;
	case 'l':
		hold_file(options, value);
		break;
	case 's':
		options->snapshot_to_save = value;
		break;
	case 'q':
		options->disk_write_budget_mib = parse_number(option, value, 0, MAX_MIB);
		break;
	case 'g':
		options->disk_growth_limit_mib = parse_number(option, value, 0, MAX_MIB);
		break;
	case 'S':
		options->sandbox = parse_sandbox_mode(value);
		break;
	case 'c':
		options->first_host_cpu = parse_number(option, value, 0, CPU_SETSIZE - 1);
		break;
	case 'v':
		options->verbose = true;
		break;
	case 'P':
		parse_profile(options, value);
		break;
	default:
		usage_error("see above for the possible options");
	}
}

static void check_combination(const struct options *options)
{
	if (options->snapshot_to_restore) {
		if (options->kernel || options->initrd || options->snapshot_to_save ||
		    *options->command_line)
			usage_error("-r cannot be combined with -k, -i, -a or -s");
		if (options->training_ms && (options->fork_socket || options->older_layer_count))
			usage_error("-W cannot be combined with -F or -L");
		return;
	}
	if (options->training_ms)
		usage_error("-W needs -r");
	if (options->fork_socket || options->older_layer_count)
		usage_error("-F and -L need -r");
	// The guest would go on with connections that do not exist in the copies
	if (options->snapshot_to_save && options->direct && strcmp(options->direct, "none"))
		usage_error("with -s, only -V none is possible");
	if (!options->kernel)
		usage_error("either -k or -r is needed");
}

struct options parse_command_line(int argc, char **argv)
{
	struct options options = {
	    .command_line = "",
	    .memory_mib = 512,
	    .vcpu_count = 1,
	    .first_host_cpu = -1,
	    .disk_write_budget_mib = 4096,
	};
	int option;
	while ((option = getopt(argc, argv, "k:i:a:m:p:d:n:x:V:F:l:s:r:L:W:q:g:S:c:vP:")) != -1)
		parse_option(&options, option, optarg);
	if (optind < argc)
		die("unexpected argument '%s'; fastvm -h shows the options", argv[optind]);
	check_combination(&options);
	return options;
}
