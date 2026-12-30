// SPDX-License-Identifier: GPL-2.0-only
// The virtual machine as a whole: its KVM handles, its interrupt lines, and its end.
#pragma once
#include <linux/kvm.h>
#include <pthread.h>
#include <stddef.h>

#define MAX_VCPUS 64
#define MAX_CPUID_ENTRIES 256
#define MAX_HELD_FDS 2

struct vcpu {
	int fd;
	struct kvm_run *run; // shared with KVM: why the vCPU stopped, and what it wants
	pthread_t thread;
};

struct vm {
	int kvm_fd;
	int fd;
	int held_fds[MAX_HELD_FDS]; // never used, only kept open; 0 where there is none
	int vcpu_count;
	size_t run_size;
	struct vcpu vcpus[MAX_VCPUS];
	struct kvm_cpuid2 *host_cpuid; // the CPU features that KVM can offer on this host
};
extern struct vm vm;

// Open KVM, and find out what this host offers.
void vm_open_kvm(void);

// Create the VM, with interrupt controllers but without memory and vCPUs.
void vm_create(void);

void vm_set_irq(int irq, int level);
void vm_pulse_irq(int irq);

// End the VM and the process. Only the first caller gets to do it.
__attribute__((noreturn)) void vm_exit(int code);
