// SPDX-License-Identifier: GPL-2.0-only
// Reaching servers in a VM through direct connections, without a network.
#pragma once

// `ports` are texts like "8080" or "9000:80" (here:there), and end with NULL. If there are none,
// this prints the ports that are in use in the VM. Otherwise it forwards them until the VM ends.
// Returns an exit status.
int forward_ports(const char *vm_name, char **ports);
