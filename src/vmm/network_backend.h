// SPDX-License-Identifier: GPL-2.0-only
// Connects the network card of the VM to something on the host, as described by the option -n.
#pragma once
#include "virtio.h"

// Add a network card. `specification` is modified.
void network_add(char *specification);

// Connect the network card of a snapshot. Without a specification, it stays unplugged.
void network_reconnect(struct virtio_device *device, char *specification);

// Whether the option asks for a network card at all.
bool network_is_wanted(const char *specification);
