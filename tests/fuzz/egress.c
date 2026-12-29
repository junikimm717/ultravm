// SPDX-License-Identifier: GPL-2.0-only
// Tries every IPv4 address and some tricky packets against the filter of -n user.
//
// The exit status is the number of packets that were wrongly allowed or wrongly blocked.
#include "egress_filter.h"

#include <netinet/in.h>
#include <stdio.h>
#include <string.h>

#define SYN 0x02
#define SYN_ACK 0x12
#define ACK 0x10
#define ECN_SETUP_SYN 0xc2 // SYN with two more flags
#define FIRST_FRAGMENT 0x2000
#define LATER_FRAGMENT 1
#define LAN_ADDRESS 0xc0a80101u  // 192.168.1.1
#define HOST_ADDRESS 0x05060708u // a public address of the host
#define FULL_LENGTH 74

struct packet {
	uint32_t destination;
	int protocol;
	int port;
	int tcp_flags;
	int fragment;
	int length;     // 0: FULL_LENGTH
	int ether_type; // 0: IPv4
};

static bool is_allowed(struct packet packet)
{
	static uint8_t frame[100];
	memset(frame, 0, sizeof(frame));
	int ether_type = packet.ether_type ? packet.ether_type : 0x0800;
	frame[12] = ether_type >> 8;
	frame[13] = ether_type;
	uint8_t *ip = frame + 14;
	ip[0] = 0x45; // IPv4 with a header of 20 bytes
	ip[6] = packet.fragment >> 8;
	ip[7] = packet.fragment;
	ip[9] = packet.protocol;
	for (int i = 0; i < 4; i++)
		ip[16 + i] = packet.destination >> (24 - 8 * i);
	uint8_t *payload = ip + 20;
	payload[0] = 200; // source port 51200
	payload[2] = packet.port >> 8;
	payload[3] = packet.port;
	payload[13] = packet.tcp_flags;
	return egress_allows(frame, packet.length ? packet.length : FULL_LENGTH);
}

static void print_address(uint32_t address)
{
	printf("%u.%u.%u.%u", address >> 24, address >> 16 & 255, address >> 8 & 255,
	       address & 255);
}

// Print the ranges of addresses to which connections are possible. Returns the number of addresses.
static uint64_t print_open_addresses(void)
{
	const uint64_t end = 1ull << 32;
	uint64_t open_count = 0;
	bool was_open = false;
	for (uint64_t address = 0; address <= end; address++) {
		bool is_open = address < end && is_allowed((struct packet){.destination = address,
									   .protocol = IPPROTO_TCP,
									   .port = 80,
									   .tcp_flags = SYN});
		open_count += is_open;
		if (is_open && !was_open) {
			printf("  open: ");
			print_address(address);
		} else if (!is_open && was_open) {
			printf(" - ");
			print_address(address - 1);
			printf("\n");
		}
		was_open = is_open;
	}
	return open_count;
}

static const struct {
	const char *name;
	struct packet packet;
} forbidden[] = {
    {"UDP to the LAN", {.destination = LAN_ADDRESS, .protocol = IPPROTO_UDP, .port = 53}},
    {"ping to the LAN", {.destination = LAN_ADDRESS, .protocol = IPPROTO_ICMP}},
    {"connection to the LAN",
     {.destination = LAN_ADDRESS, .protocol = IPPROTO_TCP, .port = 80, .tcp_flags = SYN}},
    {"connection to the LAN, with ECN",
     {.destination = LAN_ADDRESS, .protocol = IPPROTO_TCP, .port = 80, .tcp_flags = ECN_SETUP_SYN}},
    {"first fragment to the LAN",
     {.destination = LAN_ADDRESS,
      .protocol = IPPROTO_TCP,
      .port = 80,
      .tcp_flags = ACK,
      .fragment = FIRST_FRAGMENT}},
    {"later fragment to the LAN",
     {.destination = LAN_ADDRESS,
      .protocol = IPPROTO_TCP,
      .port = 80,
      .tcp_flags = ACK,
      .fragment = LATER_FRAGMENT}},
    {"TCP header that is cut off",
     {.destination = LAN_ADDRESS,
      .protocol = IPPROTO_TCP,
      .port = 80,
      .tcp_flags = ACK,
      .length = 53}},
    {"UDP to the DHCP port from another port",
     {.destination = LAN_ADDRESS, .protocol = IPPROTO_UDP, .port = 67}},
    {"another port of the DNS address",
     {.destination = DNS_ADDRESS_VALUE, .protocol = IPPROTO_TCP, .port = 22, .tcp_flags = SYN}},
    {"fragment to the DNS address",
     {.destination = DNS_ADDRESS_VALUE,
      .protocol = IPPROTO_UDP,
      .port = 53,
      .tcp_flags = 0,
      .fragment = FIRST_FRAGMENT}},
    {"connection to the gateway",
     {.destination = GATEWAY_ADDRESS_VALUE, .protocol = IPPROTO_TCP, .port = 80, .tcp_flags = SYN}},
    {"IPv6",
     {.destination = GATEWAY_ADDRESS_VALUE,
      .protocol = IPPROTO_TCP,
      .port = 80,
      .tcp_flags = SYN,
      .ether_type = 0x86dd}},
    {"VLAN tag",
     {.destination = GATEWAY_ADDRESS_VALUE,
      .protocol = IPPROTO_TCP,
      .port = 80,
      .tcp_flags = SYN,
      .ether_type = 0x8100}},
};

static const struct {
	const char *name;
	struct packet packet;
} necessary[] = {
    {"answer on a forwarded port",
     {.destination = LAN_ADDRESS, .protocol = IPPROTO_TCP, .port = 5000, .tcp_flags = SYN_ACK}},
    {"DNS query", {.destination = DNS_ADDRESS_VALUE, .protocol = IPPROTO_UDP, .port = 53}},
};

int main(void)
{
	int wrongly_allowed = 0, wrongly_blocked = 0;
	egress_filter = (struct egress_filter){
	    .enabled = true,
	    .allow_dns = true,
	    .host_address_count = 1,
	    .host_addresses = {HOST_ADDRESS},
	};
	uint64_t open_count = print_open_addresses();
	for (unsigned i = 0; i < sizeof(forbidden) / sizeof(*forbidden); i++) {
		if (!is_allowed(forbidden[i].packet))
			continue;
		printf("WRONGLY ALLOWED: %s\n", forbidden[i].name);
		wrongly_allowed++;
	}
	for (unsigned i = 0; i < sizeof(necessary) / sizeof(*necessary); i++) {
		if (is_allowed(necessary[i].packet))
			continue;
		printf("WRONGLY BLOCKED: %s\n", necessary[i].name);
		wrongly_blocked++;
	}
	printf("%lu addresses open, %d packets wrongly allowed, %d wrongly blocked\n", open_count,
	       wrongly_allowed, wrongly_blocked);
	return wrongly_allowed + wrongly_blocked;
}
