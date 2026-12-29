// SPDX-License-Identifier: GPL-2.0-only
// Handles what the guest does to devices: KVM stops the vCPU, and we carry out the access.
#pragma once
#include <linux/kvm.h>

void handle_port_access(struct kvm_run *run);
void handle_mmio_access(struct kvm_run *run);
