// SPDX-License-Identifier: GPL-2.0-only
// The options that a running VM was started with, as far as its branches get the same.
#pragma once

#include "vm.h"

void remember_options(const char *name, const struct vm_options *options);

// Fills in what `options` leaves open. A choice of network there replaces all that the VM may
// reach.
void use_remembered_options(const char *name, struct vm_options *options, bool has_write_budget);
