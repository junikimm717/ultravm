// SPDX-License-Identifier: GPL-2.0-only
// IPv4 networks that are not part of the internet. fvm uses this list as well, for --allow.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

static const struct {
	uint32_t network;
	int prefix_length;
} internal_networks[] = {
    {0x00000000, 8},  // 0.0.0.0/8, this network
    {0x0a000000, 8},  // 10.0.0.0/8, private
    {0x64400000, 10}, // 100.64.0.0/10, shared by customers of a provider
    {0x7f000000, 8},  // 127.0.0.0/8, loopback
    {0xa9fe0000, 16}, // 169.254.0.0/16, link-local, also metadata services of clouds
    {0xac100000, 12}, // 172.16.0.0/12, private
    {0xc0000000, 24}, // 192.0.0.0/24, protocol assignments
    {0xc0a80000, 16}, // 192.168.0.0/16, private
    {0xc6120000, 15}, // 198.18.0.0/15, benchmarks
    {0xe0000000, 3},  // 224.0.0.0 and above, multicast and reserved
};

static inline bool is_in_internal_network(uint32_t address)
{
	for (size_t i = 0; i < sizeof(internal_networks) / sizeof(*internal_networks); i++) {
		uint32_t difference = address ^ internal_networks[i].network;
		if (!(difference >> (32 - internal_networks[i].prefix_length)))
			return true;
	}
	return false;
}
