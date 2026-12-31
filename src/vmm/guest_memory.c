// SPDX-License-Identifier: GPL-2.0-only
// Guest RAM: where things are in it, and the only way to reach it safely.
#define _GNU_SOURCE
#include "guest_memory.h"
#include "trace.h"
#include "util.h"
#include "vm.h"

#include <errno.h>
#include <linux/kvm.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

struct guest_memory guest_memory;

static void set_region(int slot, uint64_t address, uint64_t offset, uint64_t size, uint32_t flags)
{
	struct kvm_userspace_memory_region region = {
	    .slot = slot,
	    .flags = flags,
	    .guest_phys_addr = address,
	    .memory_size = size,
	    .userspace_addr = (uint64_t)guest_memory.base + offset,
	};
	CHECK(ioctl(vm.fd, KVM_SET_USER_MEMORY_REGION, &region));
}

void guest_memory_allocate(uint64_t size)
{
	// Aligned, so that both page tables can use huge pages
	uintptr_t memory = (uintptr_t)allocate_zeroed(size + HUGE_PAGE_SIZE);
	guest_memory.base = (uint8_t *)((memory + HUGE_PAGE_SIZE - 1) & ~(HUGE_PAGE_SIZE - 1));
	madvise(guest_memory.base, size, MADV_HUGEPAGE);
	guest_memory.size = size;
	// Linux initializes its page descriptors lazily only in the highest memory zone. So a big
	// VM gets little memory below 4 GiB, which is a zone of its own.
	guest_memory.low_size = size <= 1ul << 30 ? size : 128ul << 20;
}

static void set_regions(uint32_t flags)
{
	uint64_t low_size = guest_memory.low_size;
	set_region(0, 0, 0, low_size, flags);
	if (guest_memory.size > low_size)
		set_region(1, UPPER_RAM_START, low_size, guest_memory.size - low_size, flags);
}

void guest_memory_start_log(void)
{
	set_regions(KVM_MEM_LOG_DIRTY_PAGES);
}

void guest_memory_stop_log(void)
{
	set_regions(0);
}

static void take_log(int slot, uint64_t *pages)
{
	struct kvm_dirty_log log = {.slot = slot, .dirty_bitmap = pages};
	CHECK(ioctl(vm.fd, KVM_GET_DIRTY_LOG, &log));
}

void guest_memory_take_log(uint64_t *pages)
{
	take_log(0, pages);
	if (guest_memory.size > guest_memory.low_size)
		take_log(1, pages + guest_memory.low_size / PAGE_SIZE / 64);
}

void guest_memory_register(void)
{
	set_regions(0);
	trace_mark("memory registered", 0);
}

void *guest_pointer(uint64_t address, uint64_t length)
{
	uint64_t offset = address;
	uint64_t end = guest_memory.low_size;
	if (address >= UPPER_RAM_START) {
		offset = address - UPPER_RAM_START + guest_memory.low_size;
		end = guest_memory.size;
	}
	return offset < end && length <= end - offset ? guest_memory.base + offset : NULL;
}

uint64_t guest_address(uint64_t offset)
{
	if (offset < guest_memory.low_size)
		return offset;
	return offset - guest_memory.low_size + UPPER_RAM_START;
}

bool guest_memory_map(int vcpu, uint64_t address, uint64_t length)
{
#ifdef KVM_PRE_FAULT_MEMORY
	struct kvm_pre_fault_memory range = {
	    .gpa = address & ~(PAGE_SIZE - 1),
	    .size = (length + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1),
	};
	while (range.size && ioctl(vm.vcpus[vcpu].fd, KVM_PRE_FAULT_MEMORY, &range) < 0) {
		if (errno == EINTR || errno == EAGAIN)
			continue;
		if (verbose)
			perror("fastvm: cannot map memory in bulk");
		return false;
	}
	return true;
#else
	(void)vcpu, (void)address, (void)length;
	return false;
#endif
}

void guest_memory_return(uint64_t address, uint64_t length)
{
	void *memory = guest_pointer(address, length);
	if (memory && length)
		madvise(memory, length, MADV_DONTNEED);
}
