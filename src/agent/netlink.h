// SPDX-License-Identifier: GPL-2.0-only
// Changing the network settings of Linux in the VM, which may have no program for that.
#pragma once

// Creates a pair of connected network interfaces: one here, and one of the same name in another
// network namespace, given as an open file. All of these return 0 if it worked.
int add_interface_pair(const char *name, int index_here, int index_there, int there);

// Switching it off also removes its routes.
int switch_interface(int index, int is_on);
int add_address(int index, unsigned int address, int prefix_length);

// Everything to this network goes through the interface, to the gateway unless that is 0.
int add_route(int index, unsigned int network, int prefix_length, unsigned int gateway);

// The namespace treats all addresses there are as its own, except for one network, which is behind
// the interface.
int own_all_addresses_but(int index, unsigned int network, int prefix_length);
