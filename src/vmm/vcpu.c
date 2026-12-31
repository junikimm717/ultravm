// SPDX-License-Identifier: GPL-2.0-only
// The virtual CPUs: creating them, their state at power-on, and the loop that runs them.
#define _GNU_SOURCE
#include "vcpu.h"
#include "cpuid.h"
#include "exits.h"
#include "fork_control.h"
#include "guest_memory.h"
#include "profiler.h"
#include "snapshot.h"
#include "trace.h"
#include "util.h"
#include "vm.h"

#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PAGE_PRESENT_WRITABLE 0x3
#define PAGE_HUGE 0x80
#define CR0_PG_ET_PE 0x80000011
#define CR4_PAE 0x20
#define EFER_LMA_LME 0x500
#define MAX_FAILED_ENTRIES 2000 // of a vCPU, one after another
#define FAILED_ENTRY_PAUSE_US 1000
#define STOP_SIGNAL_INTERVAL_NS 200000 // send it again, in case it did not arrive

static struct {
	int first_host_cpu;
	atomic_bool stopping;
	int stopped_count;
	pthread_mutex_t lock;
	pthread_cond_t has_stopped, may_continue;
} vcpu_control = {
    .first_host_cpu = -1,
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .has_stopped = PTHREAD_COND_INITIALIZER,
    .may_continue = PTHREAD_COND_INITIALIZER,
};

static _Thread_local struct kvm_run *current_run;
static _Thread_local int failed_entries;

static void pin_current_thread(int id)
{
	if (vcpu_control.first_host_cpu < 0)
		return;
	int host_cpu = vcpu_control.first_host_cpu + id;
	cpu_set_t set;
	CPU_ZERO(&set);
	CPU_SET(host_cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set))
		die_errno("cannot pin vCPU %d to CPU %d", id, host_cpu);
}

void vcpu_pin_to_host(int first_host_cpu)
{
	vcpu_control.first_host_cpu = first_host_cpu;
	pin_current_thread(0);
}

void vcpu_open(int id)
{
	struct vcpu *vcpu = &vm.vcpus[id];
	vcpu->fd = CHECK(ioctl(vm.fd, KVM_CREATE_VCPU, id));
	vcpu->run = mmap(NULL, vm.run_size, PROT_READ | PROT_WRITE, MAP_SHARED, vcpu->fd, 0);
	if (vcpu->run == MAP_FAILED)
		die_errno("cannot map the state of vCPU %d", id);
}

// Page tables that map the first 4 GiB to themselves, with pages of 1 GiB
static void write_page_tables(void)
{
	uint64_t *top_level = (uint64_t *)(guest_memory.base + PAGE_TABLE_ADDRESS);
	uint64_t *second_level = top_level + 512;
	top_level[0] = (PAGE_TABLE_ADDRESS + PAGE_SIZE) | PAGE_PRESENT_WRITABLE;
	for (uint64_t i = 0; i < 4; i++)
		second_level[i] = i << 30 | PAGE_HUGE | PAGE_PRESENT_WRITABLE;
}

// Linux expects to be entered in 64-bit mode, with flat segments and low memory mapped.
static void set_boot_state(uint64_t entry)
{
	int fd = vm.vcpus[0].fd;
	struct kvm_sregs sregs;
	CHECK(ioctl(fd, KVM_GET_SREGS, &sregs));
	write_page_tables();
	uint64_t *gdt = (uint64_t *)(guest_memory.base + GDT_ADDRESS);
	gdt[2] = 0xaf9b000000ffffull; // 64-bit code
	gdt[3] = 0xcf93000000ffffull; // data
	sregs.gdt.base = GDT_ADDRESS;
	sregs.gdt.limit = 4 * sizeof(*gdt) - 1;
	sregs.idt.limit = 0;
	struct kvm_segment code = {.limit = 0xffffffff,
				   .selector = 0x10,
				   .type = 11,
				   .present = 1,
				   .s = 1,
				   .l = 1,
				   .g = 1};
	struct kvm_segment data = {.limit = 0xffffffff,
				   .selector = 0x18,
				   .type = 3,
				   .present = 1,
				   .s = 1,
				   .db = 1,
				   .g = 1};
	sregs.cs = code;
	sregs.ds = sregs.es = sregs.ss = sregs.fs = sregs.gs = data;
	sregs.cr3 = PAGE_TABLE_ADDRESS;
	sregs.cr4 = CR4_PAE;
	sregs.cr0 = CR0_PG_ET_PE;
	sregs.efer = EFER_LMA_LME;
	CHECK(ioctl(fd, KVM_SET_SREGS, &sregs));
	struct kvm_regs regs = {
	    .rip = entry,
	    .rsi = BOOT_PARAMS_ADDRESS,
	    .rsp = BOOT_STACK_TOP,
	    .rflags = 2, // a bit that is always set
	};
	CHECK(ioctl(fd, KVM_SET_REGS, &regs));
}

void vcpu_create_all(uint64_t entry)
{
	for (int id = 0; id < vm.vcpu_count; id++) {
		vcpu_open(id);
		cpuid_configure(id);
	}
	trace_mark("vcpus", vm.vcpu_count);
	set_boot_state(entry);
}

// Signals make KVM_RUN return, but one that arrives just before the call would have no effect. This
// makes KVM_RUN return immediately in that case.
static void on_stop_signal(int signal)
{
	(void)signal;
	if (current_run)
		current_run->immediate_exit = 1;
}

void vcpu_prepare_stopping(void)
{
	struct sigaction action = {.sa_handler = on_stop_signal};
	sigaction(SIGUSR2, &action, NULL);
}

static void wait_until_one_stops(void)
{
	struct timespec end;
	clock_gettime(CLOCK_REALTIME, &end);
	end.tv_nsec += STOP_SIGNAL_INTERVAL_NS;
	if (end.tv_nsec >= 1000000000) {
		end.tv_nsec -= 1000000000;
		end.tv_sec++;
	}
	pthread_cond_timedwait(&vcpu_control.has_stopped, &vcpu_control.lock, &end);
}

void vcpu_stop_others(int id)
{
	pthread_mutex_lock(&vcpu_control.lock);
	vcpu_control.stopping = true;
	while (vcpu_control.stopped_count < vm.vcpu_count - 1) {
		for (int other = 0; other < vm.vcpu_count; other++)
			if (other != id)
				pthread_kill(vm.vcpus[other].thread, SIGUSR2);
		wait_until_one_stops();
	}
	pthread_mutex_unlock(&vcpu_control.lock);
}

void vcpu_continue_others(void)
{
	pthread_mutex_lock(&vcpu_control.lock);
	vcpu_control.stopping = false;
	pthread_cond_broadcast(&vcpu_control.may_continue);
	pthread_mutex_unlock(&vcpu_control.lock);
}

static void stay_stopped(void)
{
	pthread_mutex_lock(&vcpu_control.lock);
	vcpu_control.stopped_count++;
	pthread_cond_signal(&vcpu_control.has_stopped);
	while (vcpu_control.stopping)
		pthread_cond_wait(&vcpu_control.may_continue, &vcpu_control.lock);
	vcpu_control.stopped_count--;
	pthread_mutex_unlock(&vcpu_control.lock);
}

static void handle_interrupted_run(int id)
{
	if (errno == EAGAIN)
		return;
	if (errno != EINTR)
		die_errno("KVM cannot run vCPU %d", id);
	current_run->immediate_exit = 0; // before looking, so that no later signal is lost
	if (vcpu_control.stopping)
		stay_stopped();
	if (id == 0 && profiler.interval_us)
		profiler_take_sample();
}

// The processor has refused to run the vCPU, so nothing has changed in the VM. If this computer is
// a VM itself, one of its processors may do that to all VMs for a while (seen on AWS). So wait.
static void handle_failed_entry(int id, struct kvm_run *run)
{
	unsigned long long reason = run->fail_entry.hardware_entry_failure_reason;
	if (++failed_entries > MAX_FAILED_ENTRIES)
		die("KVM cannot enter vCPU %d (hardware reason %#llx)", id, reason);
	usleep(FAILED_ENTRY_PAUSE_US);
}

static void handle_exit(int id, struct kvm_run *run)
{
	if (run->exit_reason == KVM_EXIT_FAIL_ENTRY) {
		handle_failed_entry(id, run);
		return;
	}
	failed_entries = 0;
	struct kvm_regs regs = {0};
	switch (run->exit_reason) {
	case KVM_EXIT_IO:
		handle_port_access(run);
		// Several vCPUs may get here at once
		if (snapshot.requested && !atomic_exchange(&snapshot.is_saving, true)) {
			if (fork_control.listen_fd >= 0)
				snapshot_save_and_continue(id);
			else
				snapshot_save(id);
		}
		break;
	case KVM_EXIT_MMIO:
		handle_mmio_access(run);
		break;
	case KVM_EXIT_SHUTDOWN: // a triple fault, which is how Linux reboots with reboot=t
		vm_exit(verbose ? 3 : 0);
	case KVM_EXIT_SYSTEM_EVENT:
		vm_exit(0);
	case KVM_EXIT_INTR:
		break;
	default:
		ioctl(vm.vcpus[id].fd, KVM_GET_REGS, &regs);
		die("vCPU %d stopped at %#llx for a reason that fastvm does not handle (%d)", id,
		    regs.rip, run->exit_reason);
	}
}

void vcpu_run(int id)
{
	struct vcpu *vcpu = &vm.vcpus[id];
	current_run = vcpu->run;
	for (;;) {
		if (ioctl(vcpu->fd, KVM_RUN, 0) < 0)
			handle_interrupted_run(id);
		else
			handle_exit(id, vcpu->run);
	}
}

void *vcpu_thread(void *id)
{
	pin_current_thread((int)(intptr_t)id);
	vcpu_run((int)(intptr_t)id);
}
