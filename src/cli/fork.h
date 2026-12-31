// SPDX-License-Identifier: GPL-2.0-only
// fvm fork and fvm checkpoint: other VMs that go on from where a running one is.
#pragma once

#include "options.h"

// Starts VMs with these names, which ends with NULL. Returns an exit status.
int fork_vm(const char *name, char **branches, struct options *options);

int make_checkpoint(const char *name, const char *checkpoint, const struct options *options);
