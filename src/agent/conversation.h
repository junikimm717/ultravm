// SPDX-License-Identifier: GPL-2.0-only
// The agent's side of a conversation with one client. See protocol.h.
#pragma once

// Forgets everything about the previous client. The connection must be non-blocking.
void start_conversation(int new_connection);

// Does what the client wants, until there is nothing more to do for now. While a command runs, this
// does not return. Returns 0 when the client is gone or sends nonsense.
int continue_conversation(void);

// Whether the client has sent anything.
int client_has_spoken(void);
