// SPDX-License-Identifier: GPL-2.0-only
// Connecting to servers on the internet, and to nothing else.
//
// Whoever owns a name decides where it leads, and can change that at any time. So we look it up
// once, check the address, and connect to exactly that one. Only IPv4, as for fastvm -n user.
#define _GNU_SOURCE
#include "internet.h"

#include <errno.h>
#include <ifaddrs.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <nss.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "../vmm/internal_networks.h"

#define CONNECT_TIME_LIMIT 10 // seconds, for each address

// Otherwise the C library may load further parts of itself for this, which a static program cannot,
// and which our sandbox does not allow.
void prepare_name_lookups(void)
{
#ifdef __GLIBC__
	__nss_configure_lookup("hosts", "files dns");
#endif
}

// Also the networks that it is directly connected to: they may have public addresses, too. If we
// cannot find out, everything counts as ours.
static bool belongs_to_this_computer(uint32_t address)
{
	struct ifaddrs *interfaces;
	if (getifaddrs(&interfaces))
		return true;
	bool is_ours = false;
	for (struct ifaddrs *i = interfaces; i; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !i->ifa_netmask)
			continue;
		uint32_t own = ((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr;
		uint32_t mask = ((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr;
		is_ours |= !((own ^ htonl(address)) & mask);
	}
	freeifaddrs(interfaces);
	return is_ours;
}

static int connect_to_address(const struct sockaddr_in *address)
{
	uint32_t number = ntohl(address->sin_addr.s_addr);
	if (is_in_internal_network(number) || belongs_to_this_computer(number)) {
		errno = EACCES;
		return -1;
	}
	int connection = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct timeval limit = {.tv_sec = CONNECT_TIME_LIMIT}, none = {0};
	setsockopt(connection, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof(limit));
	if (connection >= 0 && connect(connection, (void *)address, sizeof(*address))) {
		int reason = errno == EINPROGRESS ? ETIMEDOUT : errno;
		close(connection);
		errno = reason;
		return -1;
	}
	setsockopt(connection, SOL_SOCKET, SO_SNDTIMEO, &none, sizeof(none));
	setsockopt(connection, IPPROTO_TCP, TCP_NODELAY, &(int){1}, sizeof(int));
	return connection;
}

int connect_to_internet(const char *name, uint16_t port)
{
	const struct addrinfo wanted = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM};
	struct addrinfo *addresses;
	if (getaddrinfo(name, NULL, &wanted, &addresses)) {
		errno = EHOSTUNREACH;
		return -1;
	}
	int connection = -1;
	for (struct addrinfo *i = addresses; i && connection < 0; i = i->ai_next) {
		struct sockaddr_in address = *(struct sockaddr_in *)i->ai_addr;
		address.sin_port = htons(port);
		connection = connect_to_address(&address);
	}
	int reason = errno;
	freeaddrinfo(addresses);
	errno = reason;
	return connection;
}
