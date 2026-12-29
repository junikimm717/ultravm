// SPDX-License-Identifier: GPL-2.0-only
// Starts passt, a program that gives a VM network access without needing any privileges (-n user).
#define _GNU_SOURCE
#include "passt.h"
#include "egress_filter.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define PASST_FD 3 // the number that passt will see

struct argument_list {
	const char *items[64];
	int count;
};

static void add_argument(struct argument_list *arguments, const char *argument)
{
	if (arguments->count == ARRAY_SIZE(arguments->items) - 1)
		die("too many arguments for passt");
	arguments->items[arguments->count++] = argument;
}

static void add_option(struct argument_list *arguments, const char *name, const char *value)
{
	add_argument(arguments, name);
	add_argument(arguments, value);
}

// Find the first nameserver of the host. Only IPv4, like DNS_ADDRESS.
static bool find_host_resolver(char address[64])
{
	FILE *file = fopen("/etc/resolv.conf", "re");
	char line[256];
	bool found = false;
	if (!file)
		return false;
	while (!found && fgets(line, sizeof(line), file))
		found = sscanf(line, "nameserver %63s", address) == 1 && !strchr(address, ':');
	fclose(file);
	return found;
}

static void add_forwards(struct argument_list *arguments, const struct passt_options *options)
{
	if (!options->forward_count)
		add_option(arguments, "-t", "none");
	for (int i = 0; i < options->forward_count; i++) {
		const char *forward = options->forwards[i];
		const char *default_address = strchr(forward, '/') ? "" : "127.0.0.1/";
		char *with_address;
		if (asprintf(&with_address, "%s%s", default_address, forward) < 0)
			die("out of memory");
		add_option(arguments, "-t", with_address);
	}
	add_option(arguments, "-u", "none");
}

static void add_dns(struct argument_list *arguments, const char *resolver)
{
	add_option(arguments, "-D", resolver ? DNS_ADDRESS : "none");
	if (resolver) {
		add_option(arguments, "--dns-forward", DNS_ADDRESS);
		add_option(arguments, "--dns-host", resolver);
	}
}

static void spawn(struct argument_list *arguments, int socket)
{
	posix_spawn_file_actions_t actions;
	posix_spawn_file_actions_init(&actions);
	posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDWR, 0);
	posix_spawn_file_actions_adddup2(&actions, STDERR_FILENO, STDOUT_FILENO);
	posix_spawn_file_actions_adddup2(&actions, socket, PASST_FD);
	// Then dup2() would do nothing, and the socket would stay close-on-exec. Cannot happen, as
	// /dev/kvm is opened before and has a lower number.
	if (socket == PASST_FD)
		die("file descriptor %d is in use", PASST_FD);
	pid_t pid;
	errno = posix_spawnp(&pid, "passt", &actions, NULL, (char **)arguments->items, environ);
	if (errno)
		die_errno("cannot start passt, which -n user needs; is it installed?");
	posix_spawn_file_actions_destroy(&actions);
}

int passt_start(const struct passt_options *options)
{
	int sockets[2];
	CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets));

	char resolver[64];
	bool has_dns = options->dns && find_host_resolver(resolver);
	if (options->dns && !has_dns)
		fprintf(stderr,
			"fastvm: this host has no IPv4 resolver, so the guest gets no DNS\n");

	struct argument_list arguments = {
	    .items = {"passt", "--foreground", "--quiet", "--fd", "3"}, .count = 5};
	add_forwards(&arguments, options);
	if (!options->allow_host_loopback)
		add_argument(&arguments, "--no-map-gw");
	add_option(&arguments, "-a", GUEST_ADDRESS); // some versions take no "/24" here
	add_option(&arguments, "-n", "24");
	add_option(&arguments, "-g", GATEWAY_ADDRESS);
	if (!options->allow_lan)
		add_argument(&arguments, "--ipv4-only");
	add_dns(&arguments, has_dns ? resolver : NULL);
	spawn(&arguments, sockets[1]);
	close(sockets[1]);

	if (!options->allow_lan) {
		egress_find_host_addresses();
		egress_filter.enabled = true;
		egress_filter.allow_dns = has_dns;
		egress_filter.allow_gateway = options->allow_host_loopback;
	}
	return sockets[0];
}
