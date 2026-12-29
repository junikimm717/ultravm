// SPDX-License-Identifier: GPL-2.0-only
// Decides which packets of the guest may leave with -n user: those to the internet, but not to the
// host or to private networks, unless ",lan" is given.
#include "egress_filter.h"
#include "util.h"

#include <ifaddrs.h>
#include <linux/if_ether.h>
#include <netinet/in.h>

#define MIN_IP_HEADER 20
#define MIN_TCP_HEADER 20
#define PORTS_SIZE 8         // enough of a TCP or UDP header to contain the ports
#define FRAGMENT_MASK 0x3fff // "more fragments", and the offset
#define TCP_FLAGS_OFFSET 13
#define TCP_SYN 0x02
#define TCP_ACK 0x10
#define DNS_PORT 53
#define DHCP_SERVER_PORT 67
#define DHCP_CLIENT_PORT 68

struct egress_filter egress_filter;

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

static uint32_t read_be16(const uint8_t *bytes)
{
	return (uint32_t)bytes[0] << 8 | bytes[1];
}

static uint32_t read_be32(const uint8_t *bytes)
{
	return read_be16(bytes) << 16 | read_be16(bytes + 2);
}

void egress_find_host_addresses(void)
{
	struct ifaddrs *interfaces;
	if (getifaddrs(&interfaces))
		die_errno("cannot list the addresses of this host");
	for (struct ifaddrs *i = interfaces; i; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
			continue;
		if (egress_filter.host_address_count == MAX_HOST_ADDRESSES)
			die("this host has more than %d addresses, too many for -n user without "
			    ",lan",
			    MAX_HOST_ADDRESSES);
		const struct sockaddr_in *address = (const struct sockaddr_in *)i->ifa_addr;
		egress_filter.host_addresses[egress_filter.host_address_count++] =
		    ntohl(address->sin_addr.s_addr);
	}
	freeifaddrs(interfaces);
}

static bool is_internal(uint32_t address)
{
	for (unsigned i = 0; i < ARRAY_SIZE(internal_networks); i++) {
		uint32_t difference = address ^ internal_networks[i].network;
		if (!(difference >> (32 - internal_networks[i].prefix_length)))
			return true;
	}
	for (int i = 0; i < egress_filter.host_address_count; i++)
		if (egress_filter.host_addresses[i] == address)
			return true; // the host may have public addresses, too
	return false;
}

static bool ip_packet_allowed(const uint8_t *packet, size_t length)
{
	if (length < MIN_IP_HEADER)
		return false;
	size_t header_length = (packet[0] & 15) * 4;
	if (packet[0] >> 4 != 4 || header_length < MIN_IP_HEADER || length < header_length)
		return false;
	uint32_t protocol = packet[9];
	uint32_t destination = read_be32(packet + 16);
	bool is_fragment = read_be16(packet + 6) & FRAGMENT_MASK;
	const uint8_t *payload = packet + header_length;
	size_t payload_length = length - header_length;

	if (!is_fragment && payload_length >= PORTS_SIZE) {
		uint32_t source_port = read_be16(payload);
		uint32_t destination_port = read_be16(payload + 2);
		if (protocol == IPPROTO_UDP && source_port == DHCP_CLIENT_PORT &&
		    destination_port == DHCP_SERVER_PORT)
			return true; // answered by passt
		if (egress_filter.allow_dns && destination == DNS_ADDRESS_VALUE &&
		    (protocol == IPPROTO_UDP || protocol == IPPROTO_TCP) &&
		    destination_port == DNS_PORT)
			return true;
	}
	if (egress_filter.allow_gateway && destination == GATEWAY_ADDRESS_VALUE)
		return true;
	if (!is_internal(destination))
		return true;
	// Clients of forwarded ports are internal, and need answers. New connections to them start
	// with a packet that has SYN but not ACK.
	if (protocol != IPPROTO_TCP || is_fragment || payload_length < MIN_TCP_HEADER)
		return false;
	return (payload[TCP_FLAGS_OFFSET] & (TCP_SYN | TCP_ACK)) != TCP_SYN;
}

bool egress_allows(const uint8_t *frame, size_t length)
{
	if (length < ETH_HLEN)
		return false;
	switch (read_be16(frame + 12)) {
	case ETH_P_ARP:
		return true;
	case ETH_P_IP:
		return ip_packet_allowed(frame + ETH_HLEN, length - ETH_HLEN);
	}
	return false; // above all IPv6, which this filter does not understand
}
