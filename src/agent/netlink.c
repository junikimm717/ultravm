// SPDX-License-Identifier: GPL-2.0-only
// Changing the network settings of Linux in the VM, which may have no program for that.
#include "netlink.h"
#include "nolibc.h"

#include <linux/rtnetlink.h>
#include <linux/veth.h>

#define AF_INET 2
#define AF_NETLINK 16
#define SOCK_RAW 3
#define INTERFACE_IS_UP 1 // IFF_UP, whose header does not get along with nolibc
#define LOOPBACK_INDEX 1
#define FLAGS_TO_CREATE (NLM_F_CREATE | NLM_F_EXCL)

// A request consists of a header, a struct that depends on its type, and attributes.
static struct {
	struct nlmsghdr header;
	unsigned char rest[512];
} request;

static void *end_of_request(void)
{
	return (unsigned char *)&request + request.header.nlmsg_len;
}

static void append(const void *data, unsigned int length)
{
	memcpy(end_of_request(), data, length);
	request.header.nlmsg_len += NLMSG_ALIGN(length);
}

static void begin_request(int type, int flags, const void *data, unsigned int length)
{
	memset(&request, 0, sizeof(request));
	request.header.nlmsg_len = sizeof(request.header);
	request.header.nlmsg_type = type;
	request.header.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | flags;
	append(data, length);
}

static void add_attribute(int type, const void *data, unsigned int length)
{
	struct rtattr attribute = {.rta_len = RTA_LENGTH(length), .rta_type = type};
	append(&attribute, sizeof(attribute));
	append(data, length);
}

// What is added until end_group() becomes part of this attribute.
static struct rtattr *begin_group(int type)
{
	struct rtattr *group = end_of_request();
	add_attribute(type, 0, 0);
	return group;
}

static void end_group(struct rtattr *group)
{
	group->rta_len = (unsigned char *)end_of_request() - (unsigned char *)group;
}

static int send_request(void)
{
	struct {
		struct nlmsghdr header;
		struct nlmsgerr result;
		unsigned char rest[sizeof(request)]; // it repeats the request after an error
	} answer;
	int fd = syscall(__NR_socket, AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (fd < 0)
		return -1;
	int is_good = write(fd, &request, request.header.nlmsg_len) >= 0 &&
		      read(fd, &answer, sizeof(answer)) >= (ssize_t)NLMSG_LENGTH(sizeof(int)) &&
		      answer.header.nlmsg_type == NLMSG_ERROR;
	close(fd);
	if (is_good && answer.result.error)
		errno = -answer.result.error;
	return is_good && !answer.result.error ? 0 : -1;
}

int add_interface_pair(const char *name, int index_here, int index_there, int there)
{
	struct ifinfomsg here = {.ifi_index = index_here}, other = {.ifi_index = index_there};
	begin_request(RTM_NEWLINK, FLAGS_TO_CREATE, &here, sizeof(here));
	add_attribute(IFLA_IFNAME, name, strlen(name) + 1);
	struct rtattr *info = begin_group(IFLA_LINKINFO);
	add_attribute(IFLA_INFO_KIND, "veth", 4);
	struct rtattr *data = begin_group(IFLA_INFO_DATA);
	struct rtattr *peer = begin_group(VETH_INFO_PEER);
	append(&other, sizeof(other));
	add_attribute(IFLA_IFNAME, name, strlen(name) + 1);
	add_attribute(IFLA_NET_NS_FD, &there, sizeof(there));
	end_group(peer);
	end_group(data);
	end_group(info);
	return send_request();
}

int switch_interface(int index, int is_on)
{
	struct ifinfomsg interface = {.ifi_index = index,
				      .ifi_flags = is_on ? INTERFACE_IS_UP : 0,
				      .ifi_change = INTERFACE_IS_UP};
	begin_request(RTM_NEWLINK, 0, &interface, sizeof(interface));
	return send_request();
}

static unsigned int network_order(unsigned int address)
{
	return __builtin_bswap32(address);
}

int add_address(int index, unsigned int address, int prefix_length)
{
	struct ifaddrmsg settings = {
	    .ifa_family = AF_INET, .ifa_prefixlen = prefix_length, .ifa_index = index};
	address = network_order(address);
	begin_request(RTM_NEWADDR, FLAGS_TO_CREATE, &settings, sizeof(settings));
	add_attribute(IFA_LOCAL, &address, sizeof(address));
	add_attribute(IFA_ADDRESS, &address, sizeof(address));
	return send_request();
}

static int request_route(struct rtmsg route, int index, unsigned int network, unsigned int gateway)
{
	route.rtm_family = AF_INET;
	route.rtm_protocol = RTPROT_STATIC;
	network = network_order(network);
	gateway = network_order(gateway);
	begin_request(RTM_NEWROUTE, FLAGS_TO_CREATE, &route, sizeof(route));
	add_attribute(RTA_DST, &network, sizeof(network));
	add_attribute(RTA_OIF, &index, sizeof(index));
	if (gateway)
		add_attribute(RTA_GATEWAY, &gateway, sizeof(gateway));
	return send_request();
}

int add_route(int index, unsigned int network, int prefix_length, unsigned int gateway)
{
	struct rtmsg route = {
	    .rtm_dst_len = prefix_length,
	    .rtm_table = RT_TABLE_MAIN,
	    .rtm_scope = gateway ? RT_SCOPE_UNIVERSE : RT_SCOPE_LINK,
	    .rtm_type = RTN_UNICAST,
	};
	return request_route(route, index, network, gateway);
}

// Both in the table that Linux looks at first, where the longer prefix wins.
int own_all_addresses_but(int index, unsigned int network, int prefix_length)
{
	struct rtmsg everything = {
	    .rtm_table = RT_TABLE_LOCAL, .rtm_scope = RT_SCOPE_HOST, .rtm_type = RTN_LOCAL};
	struct rtmsg exception = {
	    .rtm_dst_len = prefix_length,
	    .rtm_table = RT_TABLE_LOCAL,
	    .rtm_scope = RT_SCOPE_LINK,
	    .rtm_type = RTN_UNICAST,
	};
	return request_route(exception, index, network, 0) ||
	       request_route(everything, LOOPBACK_INDEX, 0, 0);
}
