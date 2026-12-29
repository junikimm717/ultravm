// SPDX-License-Identifier: GPL-2.0-only
// What the guest gets to know about its CPUs through the CPUID instruction.
#pragma once
#include <linux/kvm.h>
#include <stdbool.h>

// Give a vCPU the features of the host's CPU, and the VM's own topology: one core per vCPU.
void cpuid_configure(int id);

// Whether a guest that was started on CPU `a` can continue on CPU `b`.
bool cpuid_is_same_cpu(const struct kvm_cpuid2 *a, const struct kvm_cpuid2 *b);
