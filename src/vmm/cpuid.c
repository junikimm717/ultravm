// SPDX-License-Identifier: GPL-2.0-only
// What the guest gets to know about its CPUs through the CPUID instruction.
#include "cpuid.h"
#include "util.h"
#include "vm.h"

#include <linux/kvm_para.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>

// Leaf 1
#define ECX_HYPERVISOR (1u << 31)
#define ECX_TSC_DEADLINE_TIMER (1u << 24)
#define ECX_INTEL_VIRTUALIZATION (1u << 5)
#define EDX_MULTIPLE_THREADS (1u << 28)

// Leaf 0x80000001
#define ECX_AMD_VIRTUALIZATION (1u << 2)

// Leaves 0xb and 0x1f: types of topology levels
#define LEVEL_TYPE_THREAD (1u << 8)
#define LEVEL_TYPE_CORE (2u << 8)

static int bits_for(int count)
{
	int bits = 0;
	while ((1 << bits) < count)
		bits++;
	return bits;
}

static void set_features(struct kvm_cpuid_entry2 *entry, int id)
{
	entry->ebx = (entry->ebx & 0xffff) | (uint32_t)vm.vcpu_count << 16 | (uint32_t)id << 24;
	entry->ecx |= ECX_HYPERVISOR | ECX_TSC_DEADLINE_TIMER;
	if (vm.vcpu_count > 1)
		entry->edx |= EDX_MULTIPLE_THREADS;
	else
		entry->edx &= ~EDX_MULTIPLE_THREADS;
}

static void set_topology_level(struct kvm_cpuid_entry2 *entry, int id)
{
	entry->edx = id;
	entry->ecx = entry->index & 0xff;
	entry->eax = entry->ebx = 0;
	if (entry->index == 0) { // one thread per core
		entry->ebx = 1;
		entry->ecx |= LEVEL_TYPE_THREAD;
	} else if (entry->index == 1) {
		entry->eax = bits_for(vm.vcpu_count);
		entry->ebx = vm.vcpu_count;
		entry->ecx |= LEVEL_TYPE_CORE;
	}
}

// Without this, guests could run VMs of their own, and the code in KVM for that is large and has
// had security holes. KVM refuses the instructions to a guest whose CPUID does not offer them.
static void hide_virtualization(struct kvm_cpuid_entry2 *entry)
{
	switch (entry->function) {
	case 1:
		entry->ecx &= ~ECX_INTEL_VIRTUALIZATION;
		break;
	case 0x80000001:
		entry->ecx &= ~ECX_AMD_VIRTUALIZATION;
		break;
	case 0x8000000a: // AMD: details about virtualization
		entry->eax = entry->ebx = entry->ecx = entry->edx = 0;
		break;
	}
}

static void adapt_entry(struct kvm_cpuid_entry2 *entry, int id)
{
	switch (entry->function) {
	case 1:
		set_features(entry, id);
		break;
	case 0xb:
	case 0x1f:
		set_topology_level(entry, id);
		break;
	case 0x80000008: // AMD: number of cores
		entry->ecx = (entry->ecx & ~0xf0ffu) | (uint32_t)bits_for(vm.vcpu_count) << 12 |
			     (vm.vcpu_count - 1);
		break;
	case 0x8000001e: // AMD: IDs of thread, core and node
		entry->eax = id;
		entry->ebx = id;
		entry->ecx = 0;
		break;
	case 0x80000026: // AMD: extended topology, describes the host's
		entry->eax = entry->ebx = entry->ecx = entry->edx = 0;
		break;
	}
}

void cpuid_hide_virtualization(struct kvm_cpuid2 *cpuid)
{
	for (uint32_t i = 0; i < cpuid->nent; i++)
		hide_virtualization(&cpuid->entries[i]);
}

void cpuid_configure(int id)
{
	size_t size =
	    sizeof(*vm.host_cpuid) + vm.host_cpuid->nent * sizeof(vm.host_cpuid->entries[0]);
	struct kvm_cpuid2 *cpuid = __builtin_alloca(size);
	memcpy(cpuid, vm.host_cpuid, size);
	for (uint32_t i = 0; i < cpuid->nent; i++)
		adapt_entry(&cpuid->entries[i], id);
	cpuid_hide_virtualization(cpuid);
	CHECK(ioctl(vm.vcpus[id].fd, KVM_SET_CPUID2, cpuid));
}

static const struct kvm_cpuid_entry2 *find_entry(const struct kvm_cpuid2 *cpuid, uint32_t function,
						 uint32_t index)
{
	const struct kvm_cpuid_entry2 *found = NULL;
	for (uint32_t i = 0; i < cpuid->nent; i++)
		if (cpuid->entries[i].function == function && cpuid->entries[i].index == index)
			found = &cpuid->entries[i];
	return found;
}

static bool is_same_entry(const struct kvm_cpuid_entry2 *a, const struct kvm_cpuid_entry2 *b)
{
	bool ebx_depends_on_core = a->function == 1;
	return a->eax == b->eax && a->ecx == b->ecx && a->edx == b->edx &&
	       (a->ebx == b->ebx || ebx_depends_on_core);
}

// The guest's kernel has patched itself for the exact CPU that it was booted on.
bool cpuid_is_same_cpu(const struct kvm_cpuid2 *a, const struct kvm_cpuid2 *b)
{
	static const uint32_t relevant_functions[] = {
	    0, 1, 7, 0x80000001, 0x80000008, 0x8000000a, 0x80000021, KVM_CPUID_FEATURES,
	};
	if (!a->nent || a->nent != b->nent)
		return false;
	for (uint32_t i = 0; i < a->nent; i++) {
		const struct kvm_cpuid_entry2 *entry = &a->entries[i];
		for (unsigned k = 0; k < ARRAY_SIZE(relevant_functions); k++) {
			if (entry->function != relevant_functions[k])
				continue;
			const struct kvm_cpuid_entry2 *other =
			    find_entry(b, entry->function, entry->index);
			if (!other || !is_same_entry(entry, other))
				return false;
		}
	}
	return true;
}
