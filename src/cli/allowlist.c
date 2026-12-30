// SPDX-License-Identifier: GPL-2.0-only
// The servers on the internet that a VM may reach.
#include "allowlist.h"

#include <string.h>

#include "../agent/protocol.h"
#include "fvm.h"

#define NAME_CHARACTERS "abcdefghijklmnopqrstuvwxyz0123456789-_."
#define HTTP_PORT 80
#define HTTPS_PORT 443

static const uint16_t usual_ports[] = {HTTPS_PORT, HTTP_PORT, 22};

_Static_assert(MAX_PORTS_OF_LIST == OUTSIDE_MAX_PORTS, "the agent has to accept them");

struct entry {
	const char *name;
	size_t name_length;
	uint16_t port; // 0: those of web sites
};

static struct entry parse(const char *text)
{
	const char *colon = strchr(text, ':');
	return (struct entry){
	    .name = text,
	    .name_length = colon ? (size_t)(colon - text) : strlen(text),
	    .port = colon ? strtol(colon + 1, NULL, 10) : 0,
	};
}

static bool is_valid_name(const char *name, size_t length)
{
	return length && length <= NAME_MAX_BYTES && strspn(name, NAME_CHARACTERS) >= length &&
	       name[0] != '.' && name[length - 1] != '.' && memchr(name, '.', length);
}

bool is_server_name(const char *name)
{
	return is_valid_name(name, strlen(name));
}

static bool is_valid_port(const char *text)
{
	char *end;
	long port = strtol(text, &end, 10);
	return *text >= '0' && *text <= '9' && !*end && port > 0 && port < 65536;
}

void allow_server(struct allowlist *list, const char *text)
{
	struct entry entry = parse(text);
	size_t wildcard = strncmp(text, "*.", 2) ? 0 : 2;
	if (strstr(text, "://") || strchr(text, '/'))
		die("'%s' is an address of a page. Allow the server, such as example.com", text);
	if (entry.name_length <= wildcard ||
	    !is_valid_name(text + wildcard, entry.name_length - wildcard))
		die("'%s' is not the name of a server. Use one such as example.com, "
		    "*.example.com for all below it, or example.com:22 for another port than "
		    "80 and 443",
		    text);
	if (text[entry.name_length] && !is_valid_port(text + entry.name_length + 1))
		die("'%s' does not end with a port, a number from 1 to 65535", text);
	if (list->count == MAX_ALLOWED)
		die("at most %d servers can be allowed", MAX_ALLOWED);
	list->entries[list->count++] = text;
	uint16_t ports[MAX_PORTS_OF_LIST];
	if (ports_of_list(list, ports) < 0)
		die("the allowed servers use too many different ports: the limit is %d",
		    MAX_PORTS_OF_LIST);
}

static bool matches_name(const struct entry *entry, const char *name)
{
	size_t length = strlen(name);
	if (entry->name[0] != '*')
		return length == entry->name_length && !memcmp(name, entry->name, length);
	size_t end_length = entry->name_length - 1; // with the dot
	return length > end_length &&
	       !memcmp(name + length - end_length, entry->name + 1, end_length);
}

bool allows_name(const struct allowlist *list, const char *name)
{
	for (int i = 0; i < list->count; i++) {
		struct entry entry = parse(list->entries[i]);
		if (matches_name(&entry, name))
			return true;
	}
	return false;
}

static bool matches_port(const struct entry *entry, uint16_t port)
{
	return entry->port ? port == entry->port : port == HTTP_PORT || port == HTTPS_PORT;
}

bool allows_server(const struct allowlist *list, const char *name, uint16_t port)
{
	for (int i = 0; i < list->count; i++) {
		struct entry entry = parse(list->entries[i]);
		if (matches_name(&entry, name) && matches_port(&entry, port))
			return true;
	}
	return false;
}

// Returns the new number of ports, or -1 if there are too many.
static int add_port(uint16_t *ports, int count, uint16_t port)
{
	for (int i = 0; i < count; i++) {
		if (ports[i] == port)
			return count;
	}
	if (count < 0 || count == MAX_PORTS_OF_LIST)
		return -1;
	ports[count] = port;
	return count + 1;
}

int ports_of_list(const struct allowlist *list, uint16_t ports[MAX_PORTS_OF_LIST])
{
	int count = 0;
	for (size_t i = 0; i < sizeof(usual_ports) / sizeof(*usual_ports); i++)
		count = add_port(ports, count, usual_ports[i]);
	for (int i = 0; i < list->count; i++) {
		struct entry entry = parse(list->entries[i]);
		if (entry.port)
			count = add_port(ports, count, entry.port);
	}
	return count;
}
