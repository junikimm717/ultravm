// SPDX-License-Identifier: GPL-2.0-only
// The time stamp counter of a vCPU, which KVM derives from the host's by adding an offset.
#pragma once
#include <linux/kvm.h>
#include <stdint.h>

#define MSR_TSC 0x10
#define MSR_TSC_DEADLINE 0x6e0

// For KVM_GET_DEVICE_ATTR and KVM_SET_DEVICE_ATTR
static inline struct kvm_device_attr tsc_offset_attribute(uint64_t *offset)
{
	return (struct kvm_device_attr){
	    .group = KVM_VCPU_TSC_CTRL,
	    .attr = KVM_VCPU_TSC_OFFSET,
	    .addr = (uint64_t)offset,
	};
}
