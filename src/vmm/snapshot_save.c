// SPDX-License-Identifier: GPL-2.0-only
// Saves a running VM to a snapshot, when the guest asks for it (-s).
#define _GNU_SOURCE
#include "cmos.h"
#include "fork_control.h"
#include "layers.h"
#include "snapshot.h"
#include "trace.h"
#include "tsc.h"
#include "util.h"
#include "vcpu.h"
#include "virtio_console.h"
#include "virtio_vsock.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

static struct {
	struct kvm_msr_list header;
	uint32_t indices[MAX_MSRS];
} known_msrs;

void snapshot_remember_disk(int device_index, const char *path)
{
	if (devices.list[device_index].disk.private_copy)
		die("a snapshot refers to its disks, so they cannot be ,cow while taking one");
	if (!realpath(path, snapshot.header->disks[device_index].path))
		die_errno("disk %s", path);
}

static void check_xsave_size(void)
{
	if (ioctl(vm.fd, KVM_CHECK_EXTENSION, KVM_CAP_XSAVE2) > MAX_XSAVE_SIZE)
		die("this CPU has more registers than a snapshot can hold");
}

void snapshot_create_file(const char *path)
{
	if (ram_chunk_count() > MAX_CHUNKS)
		die("this VM has too much memory for a snapshot");
	if (unlink(path) && errno != ENOENT) // never write into a file that clones may have mapped
		die_errno("cannot replace the snapshot %s", path);
	snapshot.fd = open(path, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
	if (snapshot.fd < 0)
		die_errno("cannot create the snapshot %s", path);
	snapshot_allocate_vcpus();
}

void snapshot_prepare_saving(void)
{
	memcpy(&snapshot.header->host_cpuid, vm.host_cpuid,
	       sizeof(*vm.host_cpuid) + vm.host_cpuid->nent * sizeof(vm.host_cpuid->entries[0]));
	known_msrs.header.nmsrs = MAX_MSRS;
	CHECK(ioctl(vm.kvm_fd, KVM_GET_MSR_INDEX_LIST, &known_msrs));
	check_xsave_size();
	vcpu_prepare_stopping();
}

// All at once. That works if they are known to be readable, as those of a clone are.
static bool save_all_msrs(int fd, struct msr_list *saved)
{
	saved->header.nmsrs = known_msrs.header.nmsrs;
	for (uint32_t i = 0; i < known_msrs.header.nmsrs; i++)
		saved->entries[i] = (struct kvm_msr_entry){.index = known_msrs.indices[i]};
	return ioctl(fd, KVM_GET_MSRS, saved) == (int)known_msrs.header.nmsrs;
}

static void save_msrs(int fd, struct msr_list *saved)
{
	if (fork_control.listen_fd >= 0 && save_all_msrs(fd, saved))
		return;
	uint32_t count = 0;
	for (uint32_t i = 0; i < known_msrs.header.nmsrs; i++) {
		static struct {
			struct kvm_msrs header;
			struct kvm_msr_entry entry;
		} request;
		if (known_msrs.indices[i] == MSR_TSC) // restored through its offset instead
			continue;
		request.header.nmsrs = 1;
		request.entry = (struct kvm_msr_entry){.index = known_msrs.indices[i]};
		if (ioctl(fd, KVM_GET_MSRS, &request) == 1) // KVM lists some that it cannot read
			saved->entries[count++] = request.entry;
	}
	saved->header.nmsrs = count;
}

static void save_vcpu(int id)
{
	struct saved_vcpu *saved = &snapshot.vcpus[id];
	int fd = vm.vcpus[id].fd;
	// First: this may still change the other parts of the state
	CHECK(ioctl(fd, KVM_GET_MP_STATE, &saved->mp_state));
	CHECK(ioctl(fd, KVM_GET_REGS, &saved->regs));
	CHECK(ioctl(fd, KVM_GET_SREGS, &saved->sregs));
	CHECK(ioctl(fd, KVM_GET_DEBUGREGS, &saved->debugregs));
	CHECK(ioctl(fd, KVM_GET_XCRS, &saved->xcrs));
	CHECK(ioctl(fd, KVM_GET_XSAVE2, saved->xsave));
	CHECK(ioctl(fd, KVM_GET_LAPIC, &saved->lapic));
	CHECK(ioctl(fd, KVM_GET_VCPU_EVENTS, &saved->events));
	saved->cpuid.header.nent = MAX_CPUID_ENTRIES;
	CHECK(ioctl(fd, KVM_GET_CPUID2, &saved->cpuid));
	save_msrs(fd, &saved->msrs);
}

static void save_clocks(struct snapshot_header *header)
{
	uint64_t offset;
	struct kvm_device_attr attribute = tsc_offset_attribute(&offset);
	CHECK(ioctl(vm.vcpus[0].fd, KVM_GET_DEVICE_ATTR, &attribute));
	header->tsc = __builtin_ia32_rdtsc() + offset;
	header->tsc_khz = CHECK(ioctl(vm.vcpus[0].fd, KVM_GET_TSC_KHZ, 0));
	CHECK(ioctl(vm.fd, KVM_GET_CLOCK, &header->clock));
}

static void save_devices(struct snapshot_header *header)
{
	for (unsigned i = 0; i < ARRAY_SIZE(header->irqchips); i++) {
		header->irqchips[i].chip_id = i;
		CHECK(ioctl(vm.fd, KVM_GET_IRQCHIP, &header->irqchips[i]));
	}
	header->devices = devices;
	header->uart = uart.registers;
	header->cmos_index = cmos_index;
	header->channel_port_ready = byte_channel.port_ready;
	header->channel_may_accept = byte_channel.may_accept;
	for (int i = 0; i < devices.count; i++) {
		struct stat status;
		if (devices.list[i].type != VIRTIO_ID_BLOCK || devices.list[i].disk.private_copy)
			continue;
		CHECK(fstat(devices.list[i].fd, &status));
		header->disks[i].size = status.st_size;
		header->disks[i].modified_sec = status.st_mtim.tv_sec;
		header->disks[i].modified_nsec = status.st_mtim.tv_nsec;
	}
}

bool snapshot_page_is_zero(const uint8_t *page)
{
	const uint64_t *words = (const uint64_t *)page;
	for (unsigned i = 0; i < PAGE_SIZE / sizeof(*words); i += 8)
		if (words[i] | words[i + 1] | words[i + 2] | words[i + 3] | words[i + 4] |
		    words[i + 5] | words[i + 6] | words[i + 7])
			return false;
	return true;
}

// Save the pages between two offsets that are not zero. Returns the number of bytes.
static uint64_t save_ram_range(uint64_t start, uint64_t end)
{
	uint64_t saved = 0;
	const uint8_t *ram = guest_memory.base;
	while (start < end) {
		if (snapshot_page_is_zero(ram + start)) {
			start += PAGE_SIZE;
			continue;
		}
		uint64_t used_end = start + PAGE_SIZE;
		while (used_end < end && !snapshot_page_is_zero(ram + used_end))
			used_end += PAGE_SIZE;
		snapshot_write(ram + start, used_end - start, SNAPSHOT_RAM_OFFSET + start);
		saved += used_end - start;
		start = used_end;
	}
	return saved;
}

static uint64_t save_chunk(uint64_t chunk)
{
	uint64_t start = chunk * HUGE_PAGE_SIZE;
	uint64_t end = start + HUGE_PAGE_SIZE;
	return save_ram_range(start, end > guest_memory.size ? guest_memory.size : end);
}

static uint64_t save_ram(struct snapshot_header *header)
{
	uint64_t saved = 0;
	for (uint64_t chunk = 0; chunk < ram_chunk_count(); chunk++) {
		uint64_t saved_of_chunk = save_chunk(chunk);
		if (saved_of_chunk)
			header->chunk_present[chunk / 8] |= 1 << chunk % 8;
		saved += saved_of_chunk;
	}
	if (ftruncate(snapshot.fd, SNAPSHOT_RAM_OFFSET + guest_memory.size))
		die_errno("cannot set the size of the snapshot");
	return saved;
}

// Nothing may change the state of the VM any more, until it is thawed.
static void freeze_vm(int requesting_vcpu)
{
	struct vcpu *vcpu = &vm.vcpus[requesting_vcpu];
	// KVM completes the instruction that led here only on the next KVM_RUN
	vcpu->run->immediate_exit = 1;
	if (ioctl(vcpu->fd, KVM_RUN, 0) != -1 || errno != EINTR)
		die("the vCPU that asked for a snapshot did not stop");
	vcpu_stop_others(requesting_vcpu);
	for (int i = 0; i < devices.count; i++)
		pthread_mutex_lock(&devices.list[i].lock);
	pthread_mutex_lock(&uart.lock);
}

static void thaw_vm(int requesting_vcpu)
{
	pthread_mutex_unlock(&uart.lock);
	for (int i = 0; i < devices.count; i++)
		pthread_mutex_unlock(&devices.list[i].lock);
	vm.vcpus[requesting_vcpu].run->immediate_exit = 0;
	vcpu_continue_others();
}

static void save_open_ports(struct snapshot_header *header)
{
	header->open_port_count = 0;
	for (int i = 0; i < VSOCK_MAX_CONNECTIONS; i++)
		if (vsock.connections[i].fd >= 0)
			header->open_ports[header->open_port_count++] =
			    vsock.connections[i].host_port;
	header->next_host_port = vsock.next_host_port;
}

void snapshot_write_header(void)
{
	struct snapshot_header *header = snapshot.header;
	snapshot_write(snapshot.vcpus, vm.vcpu_count * sizeof(*snapshot.vcpus), sizeof(*header));
	// The magic number goes last, so that a partial file is not taken for a snapshot
	const size_t magic_size = sizeof(header->start.magic);
	snapshot_write((uint8_t *)header + magic_size, sizeof(*header) - magic_size, magic_size);
	snapshot_mark_valid();
}

// The registers that the original had are those that we know as well.
void snapshot_prepare_saving_clone(void)
{
	const struct msr_list *saved = &snapshot.vcpus[0].msrs;
	known_msrs.header.nmsrs = saved->header.nmsrs;
	for (uint32_t i = 0; i < saved->header.nmsrs; i++)
		known_msrs.indices[i] = saved->entries[i].index;
	vcpu_prepare_stopping();
}

static void save_state(void)
{
	for (int id = 0; id < vm.vcpu_count; id++)
		save_vcpu(id);
	save_clocks(snapshot.header);
	save_devices(snapshot.header);
}

void snapshot_save_and_continue(int requesting_vcpu)
{
	uint64_t start_time = monotonic_ns();
	freeze_vm(requesting_vcpu);
	uint64_t frozen_time = monotonic_ns();
	if (fork_control_begin_rest()) {
		save_state();
		save_open_ports(snapshot.header);
		uint64_t state_time = monotonic_ns();
		layers_save_rest();
		fork_control_end_rest((struct pause_times){
		    .freeze_us = (frozen_time - start_time) / 1000,
		    .state_us = (state_time - frozen_time) / 1000,
		    .copy_us = (monotonic_ns() - state_time) / 1000,
		});
	}
	snapshot_renew_resume_information();
	snapshot.requested = false;
	snapshot.is_saving = false;
	thaw_vm(requesting_vcpu);
}

void snapshot_save(int requesting_vcpu)
{
	struct snapshot_header *header = snapshot.header;
	uint64_t start_time = monotonic_ns();
	freeze_vm(requesting_vcpu);
	save_state();
	header->vcpu_count = vm.vcpu_count;
	header->start.ram_size = guest_memory.size;
	uint64_t used = save_ram(header);
	snapshot_write_header();
	fprintf(stderr, "fastvm: snapshot saved, %lu MiB of %lu MiB RAM in use, %.0f ms\n",
		used >> 20, guest_memory.size >> 20, (monotonic_ns() - start_time) / 1e6);
	vm_exit(0);
}
