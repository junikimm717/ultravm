// SPDX-License-Identifier: GPL-2.0-only
// Connects the network card of the VM to something on the host, as described by the option -n. All
// of this runs before the guest does.
#define _GNU_SOURCE
#include "network_backend.h"
#include "passt.h"
#include "util.h"
#include "virtio_net.h"

#include <fcntl.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/un.h>

#define OFFLOAD_FEATURES                                                                           \
	(FEATURE(VIRTIO_NET_F_CSUM) | FEATURE(VIRTIO_NET_F_GUEST_CSUM) |                           \
	 FEATURE(VIRTIO_NET_F_GUEST_TSO4) | FEATURE(VIRTIO_NET_F_GUEST_TSO6) |                     \
	 FEATURE(VIRTIO_NET_F_HOST_TSO4) | FEATURE(VIRTIO_NET_F_HOST_TSO6))

struct network_options {
	const char *kind; // user, tap:NAME, unix:PATH or fd:N
	bool tap_offload;
	bool has_mac, has_mtu;
	uint8_t mac[6];
	uint16_t mtu;
	struct passt_options passt;
	const char *passt_only_option; // the last one that was given
};

static void parse_mac(const char *text, uint8_t mac[6])
{
	int end = 0;
	int fields = sscanf(text, "%hhx:%hhx:%hhx:%hhx:%hhx:%hhx%n", &mac[0], &mac[1], &mac[2],
			    &mac[3], &mac[4], &mac[5], &end);
	bool is_multicast = mac[0] & 1;
	if (fields != 6 || text[end] || is_multicast)
		die("bad MAC address '%s'", text);
}

static uint16_t parse_mtu(const char *text)
{
	int mtu = 0, end = 0;
	if (sscanf(text, "%d%n", &mtu, &end) != 1 || text[end] || mtu < 68 || mtu > 65535)
		die("bad MTU '%s', it must be between 68 and 65535", text);
	return mtu;
}

static bool parse_passt_option(const char *option, struct passt_options *passt)
{
	if (!strncmp(option, "fwd=", 4)) {
		if (passt->forward_count == MAX_FORWARDS)
			die("at most %d ports can be forwarded", MAX_FORWARDS);
		passt->forwards[passt->forward_count++] = option + 4;
	} else if (!strcmp(option, "host-loopback")) {
		passt->allow_host_loopback = true;
	} else if (!strcmp(option, "lan")) {
		passt->allow_lan = true;
	} else if (!strcmp(option, "dns=off")) {
		passt->dns = false;
	} else {
		return false;
	}
	return true;
}

static struct network_options parse_options(char *specification)
{
	struct network_options options = {.tap_offload = true, .passt.dns = true};
	char *rest, *option;
	options.kind = strtok_r(specification, ",", &rest);
	if (!options.kind)
		die("-n needs an argument");
	while ((option = strtok_r(NULL, ",", &rest))) {
		if (!strncmp(option, "mac=", 4)) {
			parse_mac(option + 4, options.mac);
			options.has_mac = true;
		} else if (!strncmp(option, "mtu=", 4)) {
			options.mtu = parse_mtu(option + 4);
			options.has_mtu = true;
		} else if (!strcmp(option, "offload=off")) {
			options.tap_offload = false;
		} else if (parse_passt_option(option, &options.passt)) {
			options.passt_only_option = option;
		} else {
			die("unknown option '%s' for -n", option);
		}
	}
	if (options.passt_only_option && strcmp(options.kind, "user"))
		die("%s is only possible with -n user", options.passt_only_option);
	return options;
}

static int connect_unix_socket(const char *path)
{
	struct sockaddr_un address;
	int fd = unix_socket(path, &address);
	if (connect(fd, (struct sockaddr *)&address, sizeof(address)))
		die_errno("cannot connect to %s", path);
	return fd;
}

static int open_tap(const char *name)
{
	struct ifreq request = {.ifr_flags = IFF_TAP | IFF_NO_PI | IFF_VNET_HDR};
	if (!*name || strlen(name) >= IFNAMSIZ)
		die("bad name for a tap device: '%s'", name);
	strcpy(request.ifr_name, name);
	int fd = CHECK(open("/dev/net/tun", O_RDWR | O_CLOEXEC));
	if (ioctl(fd, TUNSETIFF, &request))
		die_errno("cannot attach to tap %s (create it with: ip tuntap add %s mode tap user "
			  "$USER)",
			  name, name);
	return fd;
}

// Use a file descriptor that whoever started us has opened. Returns whether it is a stream socket.
static bool check_inherited_fd(int fd)
{
	int type;
	socklen_t length = sizeof(type);
	if (!getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length)) {
		if (type != SOCK_STREAM)
			die("-n fd:%d: this socket is not a stream socket", fd);
		return true;
	}
	struct ifreq request = {0};
	const int needed = IFF_TAP | IFF_VNET_HDR;
	if (ioctl(fd, TUNGETIFF, &request) || (request.ifr_flags & needed) != needed)
		die("-n fd:%d: need a stream socket, or a tap with IFF_VNET_HDR", fd);
	return false;
}

static void connect_backend(struct virtio_device *device, const struct network_options *options)
{
	const char *kind = options->kind;
	device->network.is_stream = true;
	if (!strcmp(kind, "user")) {
		device->fd = passt_start(&options->passt);
	} else if (!strncmp(kind, "unix:", 5)) {
		device->fd = connect_unix_socket(kind + 5);
	} else if (!strncmp(kind, "tap:", 4)) {
		device->fd = open_tap(kind + 4);
		device->network.is_stream = false;
	} else if (!strncmp(kind, "fd:", 3)) {
		device->fd = parse_inherited_fd(kind + 3);
		if (device->fd < 0)
			die("-n %s: this is not an open file descriptor", kind);
		device->network.is_stream = check_inherited_fd(device->fd);
	} else {
		die("unknown kind of network '%s' for -n", kind);
	}
}

static void configure_tap(int fd)
{
	int header_size = NET_HEADER_SIZE;
	int flags = CHECK(fcntl(fd, F_GETFL));
	CHECK(fcntl(fd, F_SETFL, flags | O_NONBLOCK));
	CHECK(ioctl(fd, TUNSETVNETHDRSZ, &header_size));
	CHECK(ioctl(fd, TUNSETOFFLOAD, 0));
}

static void choose_random_mac(uint8_t mac[6])
{
	if (getrandom(mac, 6, 0) != 6)
		die_errno("getrandom");
	mac[0] = (mac[0] & 0xfc) | 2; // locally administered, unicast
}

bool network_is_wanted(const char *specification)
{
	return specification && strcmp(specification, "none");
}

void network_add(char *specification)
{
	struct network_options options = parse_options(specification);
	struct virtio_device *device = virtio_add_device(
	    VIRTIO_ID_NET, FEATURE(VIRTIO_NET_F_MAC) | FEATURE(VIRTIO_NET_F_MRG_RXBUF));
	if (options.has_mac)
		memcpy(device->network.mac, options.mac, sizeof(options.mac));
	else
		choose_random_mac(device->network.mac);
	if (options.has_mtu) {
		device->network.mtu = options.mtu;
		device->offered_features |= FEATURE(VIRTIO_NET_F_MTU);
	}
	connect_backend(device, &options);
	if (device->network.is_stream)
		return;
	configure_tap(device->fd);
	if (options.tap_offload)
		device->offered_features |= OFFLOAD_FEATURES;
}

void network_reconnect(struct virtio_device *device, char *specification)
{
	if (!network_is_wanted(specification)) {
		device->network.is_stream = true;
		network_link.is_down = true;
		return;
	}
	struct network_options options = parse_options(specification);
	if (options.has_mac || options.has_mtu)
		die("mac= and mtu= are part of the snapshot");
	connect_backend(device, &options);
	if (!device->network.is_stream) {
		configure_tap(device->fd);
		virtio_net_apply_offloads(device);
		return;
	}
	uint64_t checksum_features = FEATURE(VIRTIO_NET_F_CSUM) | FEATURE(VIRTIO_NET_F_GUEST_CSUM);
	if (device->accepted_features & checksum_features)
		die("the snapshot uses features of a tap device, so it needs one "
		    "(or take it with offload=off)");
}
