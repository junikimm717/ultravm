// SPDX-License-Identifier: GPL-2.0-only
// fastvm runs one Linux virtual machine with KVM, and is built to start it quickly. This file
// contains the order in which everything happens.
//
// There is no firmware, no PCI and no ACPI. For x86-64 hosts and guests only.
#include "cmos.h"
#include "disk_growth.h"
#include "guest_memory.h"
#include "kernel_loader.h"
#include "network_backend.h"
#include "options.h"
#include "profiler.h"
#include "sandbox.h"
#include "snapshot.h"
#include "terminal.h"
#include "threads.h"
#include "trace.h"
#include "vcpu.h"
#include "virtio_blk.h"
#include "virtio_console.h"
#include "virtio_net.h"
#include "virtio_vsock.h"
#include "vm.h"
#include "working_set.h"

#include <signal.h>
#include <string.h>
#include <unistd.h>

// Linux runs from here on; what is below is only touched briefly
#define KERNEL_START (16ul << 20)

static void open_disks(const struct options *options)
{
	for (int i = 0; i < options->disk_count; i++) {
		virtio_blk_add(options->disks[i]);
		if (options->snapshot_to_save)
			snapshot_remember_disk(i, options->disks[i]);
	}
}

static void add_other_devices(const struct options *options)
{
	if (options->channel)
		virtio_console_add(options->channel);
	if (options->direct)
		virtio_vsock_add(options->direct);
	if (network_is_wanted(options->network)) {
		network_add(options->network);
		trace_mark("net backend", 0);
	}
}

static void boot_kernel(const struct options *options)
{
	struct loaded_kernel kernel = load_kernel(options->kernel);
	write_boot_information(&kernel, options->initrd, options->command_line);
	vcpu_create_all(kernel.entry);
	if (kernel.end > KERNEL_START)
		guest_memory_prefault(KERNEL_START, kernel.end - KERNEL_START);
	trace_mark("prefault", 0);
	if (options->snapshot_to_save)
		snapshot_prepare_saving(options->snapshot_to_save);
}

static void restore_devices(const struct options *options)
{
	struct restored_connections connections = {
	    .disks = options->disks,
	    .disk_count = options->disk_count,
	    .network = options->network,
	    .channel = options->channel,
	    .direct = options->direct,
	};
	snapshot_restore_devices(&connections);
}

static void restore_snapshot(void)
{
	snapshot_check_cpu();
	snapshot_map_ram();
	if (training.duration_ms) {
		snapshot_restore_vcpus();
		training_open();
		return;
	}
	snapshot_restore_vcpus();
	close(snapshot.fd);
	snapshot.fd = -1;
}

static void start_threads(void)
{
	vm.vcpus[0].thread = pthread_self();
	profiler_start();
	for (intptr_t id = 1; id < vm.vcpu_count; id++)
		threads_add(vcpu_thread, (void *)id, &vm.vcpus[id].thread);
	for (int i = 0; i < devices.count; i++) {
		struct virtio_device *device = &devices.list[i];
		if (device->type == VIRTIO_ID_NET)
			threads_add(virtio_net_thread, device, NULL);
		else if (device->type == VIRTIO_ID_CONSOLE)
			threads_add(virtio_console_thread, device, NULL);
		else if (device->type == VIRTIO_ID_VSOCK)
			threads_add(virtio_vsock_thread, device, NULL);
	}
	threads_add(terminal_input_thread, NULL, NULL);
	if (training.duration_ms)
		threads_add(training_thread, NULL, NULL);
	threads_start_all();
}

static void apply_settings(const struct options *options)
{
	verbose = options->verbose;
	memcpy(vm.held_fds, options->held_fds, sizeof(vm.held_fds));
	vm.vcpu_count = options->vcpu_count;
	training.duration_ms = options->training_ms;
	disk_write_budget.bytes_left = (uint64_t)options->disk_write_budget_mib << 20;
	disk_growth_limit = (uint64_t)options->disk_growth_limit_mib << 20;
}

int main(int argc, char **argv)
{
	trace_start();
	const struct options options = parse_command_line(argc, argv);
	const bool is_clone = options.snapshot_to_restore;
	apply_settings(&options);
	snapshot_allocate_header();
	if (is_clone) {
		snapshot_open(options.snapshot_to_restore, training.duration_ms);
		working_set_request(); // as early as possible: it continues in the background
	} else {
		open_disks(&options);
	}
	if (options.profile_path)
		profiler_open(options.profile_interval_us, options.profile_path);
	cmos_initialize();
	signal(SIGPIPE, SIG_IGN);
	vcpu_pin_to_host(options.first_host_cpu);

	vm_create();
	if (is_clone)
		restore_devices(&options);
	else
		add_other_devices(&options);
	vm_create_interrupt_controller();
	guest_memory_create(is_clone ? snapshot.header->start.ram_size : options.memory_mib << 20);
	vm_read_host_cpuid();
	if (is_clone)
		restore_snapshot();
	else
		boot_kernel(&options);
	close(vm.kvm_fd);

	// From here on, the order matters for security. See sandbox.h.
	sandbox_enter(options.sandbox);
	terminal_make_raw();
	start_threads();
	sandbox_filter_syscalls(options.sandbox);
	threads_release();
	trace_mark("entering guest", 0);
	vcpu_run(0);
}
