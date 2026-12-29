// SPDX-License-Identifier: GPL-2.0-only
// The agent's end of direct connections from the host. protocol.h says what goes over them.
#pragma once

// Starts a process that waits for them. Without a device for it (fastvm -V) this does nothing.
void start_direct_service(void);
