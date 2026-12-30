// SPDX-License-Identifier: GPL-2.0-only
// Lets programs in the VM reach those servers outside that the host allows, without a network.
#pragma once

// Before the snapshot, because it takes a moment. Nothing in the VM can use it yet.
void prepare_outside(void);

// Both serve a direct connection from the host, see DIRECT_NAMES and DIRECT_OUTSIDE.
void serve_names(int host);
void serve_outside_connection(int host);
