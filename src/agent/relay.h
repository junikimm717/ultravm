// SPDX-License-Identifier: GPL-2.0-only
// Reading, writing, and passing on what comes over a connection.
#pragma once

// Both return 0 if the connection ends before that.
int write_all(int fd, const void *data, unsigned int length);
int read_exactly(int fd, void *data, unsigned int length);

// Connects the two in both directions, until nothing can come any more.
void relay(int host, int server);
