// SPDX-License-Identifier: GPL-2.0-only
// Decides which packets of the guest may leave with -n user: those to the internet, but not to the
// host or to private networks, unless ",lan" is given.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// These are the same everywhere, so that the network configuration in a snapshot fits any host.
#define GUEST_ADDRESS "10.0.2.15"
#define GATEWAY_ADDRESS "10.0.2.2"
#define GATEWAY_ADDRESS_VALUE 0x0a000202u
// passt answers here for the host's resolver, which is often on the unreachable loopback.
#define DNS_ADDRESS "169.254.1.1"
#define DNS_ADDRESS_VALUE 0xa9fe0101u

#define MAX_HOST_ADDRESSES 64

struct egress_filter {
	bool enabled;
	bool allow_dns;     // DNS queries to DNS_ADDRESS
	bool allow_gateway; // everything to the gateway, which stands for the host's loopback
	int host_address_count;
	uint32_t host_addresses[MAX_HOST_ADDRESSES];
};
extern struct egress_filter egress_filter;

void egress_find_host_addresses(void);

// `frame` must be a copy that the guest cannot change after it was checked.
bool egress_allows(const uint8_t *frame, size_t length);
