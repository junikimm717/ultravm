// SPDX-License-Identifier: GPL-2.0-only
// The virtual machine as a whole: its KVM handles, its interrupt lines, and its end.
#define _GNU_SOURCE
#include "vm.h"
#include "profiler.h"
#include "terminal.h"
#include "trace.h"
#include "util.h"

#include <fcntl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

// KVM needs three pages for itself on Intel CPUs, at an address the guest does not use
#define TSS_ADDRESS 0xfffbd000ul

struct vm vm = {.place_fd = -1, .vcpu_count = 1};

void vm_create(void)
{
	vm.kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
	if (vm.kvm_fd < 0)
		die_errno("cannot open /dev/kvm; check that this machine supports virtualization "
			  "and that you may access the device");
	vm.fd = CHECK(ioctl(vm.kvm_fd, KVM_CREATE_VM, 0));
	trace_mark("vm created", 0);
}

void vm_create_interrupt_controller(void)
{
	vm.run_size = CHECK(ioctl(vm.kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0));
	CHECK(ioctl(vm.fd, KVM_SET_TSS_ADDR, TSS_ADDRESS));
	CHECK(ioctl(vm.fd, KVM_CREATE_IRQCHIP, 0));
	trace_mark("irqchip", 0);
}

void vm_read_host_cpuid(void)
{
	struct kvm_cpuid2 *cpuid =
	    calloc(1, sizeof(*cpuid) + MAX_CPUID_ENTRIES * sizeof(cpuid->entries[0]));
	if (!cpuid)
		die("out of memory");
	cpuid->nent = MAX_CPUID_ENTRIES;
	CHECK(ioctl(vm.kvm_fd, KVM_GET_SUPPORTED_CPUID, cpuid));
	vm.host_cpuid = cpuid;
	trace_mark("cpuid", cpuid->nent);
}

void vm_set_irq(int irq, int level)
{
	struct kvm_irq_level line = {.irq = irq, .level = level};
	ioctl(vm.fd, KVM_IRQ_LINE, &line);
}

void vm_pulse_irq(int irq)
{
	vm_set_irq(irq, 1);
	vm_set_irq(irq, 0);
}

void vm_exit(int code)
{
	static atomic_flag exiting = ATOMIC_FLAG_INIT;
	if (atomic_flag_test_and_set(&exiting))
		for (;;)
			pause();
	terminal_restore();
	trace_print();
	profiler_write();
	_exit(code);
}
