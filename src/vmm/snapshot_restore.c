// SPDX-License-Identifier: GPL-2.0-only
// Starts a copy of a VM from a snapshot (-r).
#define _GNU_SOURCE
#include "cpuid.h"
#include "layers.h"
#include "network_backend.h"
#include "snapshot.h"
#include "trace.h"
#include "tsc.h"
#include "util.h"
#include "vcpu.h"
#include "virtio_blk.h"
#include "virtio_console.h"
#include "virtio_vsock.h"
#include "working_set.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <time.h>

#define SECTOR_SIZE 512
#define SEED_WORDS 8
#define TIME_WORDS 3

static struct {
	pthread_mutex_t lock; // all vCPUs can ask
	uint32_t words[SEED_WORDS + TIME_WORDS];
	unsigned next;
} resume_information = {.lock = PTHREAD_MUTEX_INITIALIZER};

static uint32_t next_resume_word_locked(void)
{
	uint32_t *words = resume_information.words;
	if (resume_information.next == SEED_WORDS) {
		struct timespec now;
		clock_gettime(CLOCK_REALTIME, &now);
		words[SEED_WORDS] = now.tv_sec;
		words[SEED_WORDS + 1] = (uint64_t)now.tv_sec >> 32;
		words[SEED_WORDS + 2] = now.tv_nsec;
	}
	if (resume_information.next >= SEED_WORDS + TIME_WORDS)
		return 0;
	volatile uint32_t *word = &words[resume_information.next++];
	uint32_t value = *word;
	*word = 0; // volatile, so that this is not optimized away
	return value;
}

uint32_t snapshot_next_resume_word(void)
{
	pthread_mutex_lock(&resume_information.lock);
	uint32_t word = next_resume_word_locked();
	pthread_mutex_unlock(&resume_information.lock);
	return word;
}

static void create_seed(void)
{
	const size_t size = SEED_WORDS * sizeof(resume_information.words[0]);
	if (getrandom(resume_information.words, size, 0) != (ssize_t)size)
		die_errno("getrandom");
}

void snapshot_renew_resume_information(void)
{
	pthread_mutex_lock(&resume_information.lock);
	create_seed();
	resume_information.next = 0;
	pthread_mutex_unlock(&resume_information.lock);
}

// `replacement` is PATH[,rw], or null for the original disk. Only with rw does the guest write to
// the file.
static void restore_disk(struct virtio_device *device, const struct saved_disk *saved,
			 char *replacement)
{
	bool writes_to_file = replacement && virtio_blk_take_option(replacement, ",rw");
	const char *path = replacement ? replacement : saved->path;
	// Locked before we compare: another VM may have changed it until now
	device->fd =
	    writes_to_file ? virtio_blk_open_for_writing(path) : open(path, O_RDONLY | O_CLOEXEC);
	if (device->fd < 0)
		die_errno("disk %s", path);
	struct file_identity identity = identity_of_file(device->fd);
	if (!is_same_file(&identity, &saved->identity))
		die("disk %s has changed since the snapshot was taken, take the snapshot again",
		    path);
	if (device->disk.sectors > (uint64_t)identity.size / SECTOR_SIZE)
		die("the snapshot is damaged: disk %s is smaller", path);
	if (!writes_to_file)
		virtio_blk_use_private_copy(device);
	layers_map_disk(device);
}

// Returns null for the path in the snapshot. But once there is a -d, that is never used: whoever
// says which files the VM may have must not get others.
static char *choose_disk(const struct restored_connections *connections, int number)
{
	if (!connections->disk_count && !snapshot.header->has_layers)
		return NULL;
	if (number >= connections->disk_count)
		die("the snapshot has more disks than there are options -d");
	return connections->disks[number];
}

static void restore_channel(struct virtio_device *device, const char *specification)
{
	virtio_console_connect(device, specification ? specification : "none");
	if (byte_channel.port_ready)
		virtio_console_announce_client(device->fd >= 0);
}

void snapshot_restore_devices(const struct restored_connections *connections)
{
	const struct snapshot_header *header = snapshot.header;
	bool has_network = false, has_channel = false, has_direct = false;
	int disk_count = 0;
	devices_load(&header->devices);
	for (int i = 0; i < devices.count; i++) {
		struct virtio_device *device = &devices.list[i];
		if (device->type == VIRTIO_ID_BLOCK) {
			restore_disk(device, &header->disks[i],
				     choose_disk(connections, disk_count++));
		} else if (device->type == VIRTIO_ID_CONSOLE) {
			has_channel = true;
			restore_channel(device, connections->channel);
		} else if (device->type == VIRTIO_ID_VSOCK) {
			has_direct = true;
			virtio_vsock_connect(device,
					     connections->direct ? connections->direct : "none");
			virtio_vsock_forget_clients(header->devices.open_ports,
						    header->devices.open_port_count,
						    header->devices.next_host_port);
		} else {
			has_network = true;
			network_reconnect(device, connections->network);
		}
	}
	if (connections->channel && !has_channel)
		die("the snapshot was taken without -x, so it is not possible now");
	if (connections->direct && !has_direct)
		die("the snapshot was taken without -V, so it is not possible now");
	if (connections->disk_count > disk_count)
		die("the snapshot has only %d disks", disk_count);
	if (network_is_wanted(connections->network) && !has_network)
		die("the snapshot was taken without -n, so it is not possible now");
	create_seed();
	trace_mark("devices", 0);
}

void snapshot_check_cpu(void)
{
	if (!cpuid_is_same_cpu(&snapshot.header->host_cpuid.header, vm.host_cpuid))
		die("the snapshot was taken on a different model of CPU, take it again on this "
		    "one");
}

// Chunks that were all zero stay anonymous memory.
void snapshot_map_ram(void)
{
	uint64_t count = ram_chunk_count();
	for (uint64_t first = 0; first < count; first++) {
		uint64_t end = first;
		int layer = layer_of_chunk(first);
		if (!layer)
			continue;
		while (end < count && layer_of_chunk(end) == layer)
			end++;
		uint64_t offset = first * HUGE_PAGE_SIZE;
		uint64_t end_offset = end * HUGE_PAGE_SIZE;
		if (end_offset > guest_memory.size)
			end_offset = guest_memory.size;
		if (mmap(guest_memory.base + offset, end_offset - offset, PROT_READ | PROT_WRITE,
			 MAP_PRIVATE | MAP_FIXED | MAP_NORESERVE, layer_file(layer),
			 SNAPSHOT_RAM_OFFSET + offset) == MAP_FAILED)
			die_errno("cannot map the snapshot");
		// If the file system can do it, VMs then share huge pages. But a training run has
		// to see which small ones are used.
		if (!training.duration_ms)
			madvise(guest_memory.base + offset, end_offset - offset, MADV_HUGEPAGE);
		first = end - 1;
	}
	trace_mark("RAM mapped", 0);
}

static void set_msr(int fd, uint32_t index, uint64_t value)
{
	struct {
		struct kvm_msrs header;
		struct kvm_msr_entry entry;
	} request = {.header.nmsrs = 1, .entry = {.index = index, .data = value}};
	CHECK(ioctl(fd, KVM_SET_MSRS, &request));
}

static void restore_msrs(int id, const struct msr_list *saved)
{
	static struct msr_list remaining;
	uint32_t done = 0;
	while (done < saved->header.nmsrs) {
		const struct kvm_msr_entry *next = &saved->entries[done];
		remaining.header.nmsrs = saved->header.nmsrs - done;
		memcpy(remaining.entries, next, remaining.header.nmsrs * sizeof(*next));
		done += CHECK(ioctl(vm.vcpus[id].fd, KVM_SET_MSRS, &remaining));
		if (done == saved->header.nmsrs)
			break;
		// KVM stops at the first one that it rejects. Go on behind it.
		const struct kvm_msr_entry *rejected = &saved->entries[done++];
		if (verbose)
			fprintf(stderr, "fastvm: vCPU %d: MSR %#x = %#llx not restored\n", id,
				rejected->index, rejected->data);
	}
}

// Take the deadline of the timer out of the list. It only makes sense once the TSC is right.
static uint64_t take_timer_deadline(struct msr_list *msrs)
{
	uint64_t deadline = 0;
	for (uint32_t i = 0; i < msrs->header.nmsrs; i++) {
		if (msrs->entries[i].index != MSR_TSC_DEADLINE)
			continue;
		deadline = msrs->entries[i].data;
		msrs->entries[i].data = 0;
	}
	return deadline;
}

static void restore_tsc(int id)
{
	static uint64_t offset; // the same for all vCPUs, so that their counters agree exactly
	int fd = vm.vcpus[id].fd;
	uint64_t khz = CHECK(ioctl(fd, KVM_GET_TSC_KHZ, 0));
	uint64_t saved_khz = snapshot.header->tsc_khz;
	uint64_t difference = khz > saved_khz ? khz - saved_khz : saved_khz - khz;
	if (difference * 4000 > khz)
		die("the time stamp counter runs at a different speed than on the host that took "
		    "the snapshot");
	if (id == 0)
		offset = snapshot.header->tsc - __builtin_ia32_rdtsc();
	struct kvm_device_attr attribute = tsc_offset_attribute(&offset);
	CHECK(ioctl(fd, KVM_SET_DEVICE_ATTR, &attribute));
}

static void restore_vcpu(int id)
{
	struct saved_vcpu *saved = &snapshot.vcpus[id];
	vcpu_open(id);
	int fd = vm.vcpus[id].fd;
	cpuid_hide_virtualization(&saved->cpuid.header);
	CHECK(ioctl(fd, KVM_SET_CPUID2, &saved->cpuid));
	CHECK(ioctl(fd, KVM_SET_SREGS, &saved->sregs));
	CHECK(ioctl(fd, KVM_SET_XCRS, &saved->xcrs));
	CHECK(ioctl(fd, KVM_SET_XSAVE, saved->xsave));
	CHECK(ioctl(fd, KVM_SET_REGS, &saved->regs));
	CHECK(ioctl(fd, KVM_SET_DEBUGREGS, &saved->debugregs));
	uint64_t deadline = take_timer_deadline(&saved->msrs);
	restore_msrs(id, &saved->msrs);
	CHECK(ioctl(fd, KVM_SET_LAPIC, &saved->lapic));
	restore_tsc(id);
	if (deadline)
		set_msr(fd, MSR_TSC_DEADLINE, deadline);
	CHECK(ioctl(fd, KVM_SET_VCPU_EVENTS, &saved->events));
	CHECK(ioctl(fd, KVM_SET_MP_STATE, &saved->mp_state));
}

void snapshot_restore_vcpus(void)
{
	for (int id = 0; id < vm.vcpu_count; id++)
		restore_vcpu(id);
	for (unsigned i = 0; i < ARRAY_SIZE(snapshot.header->irqchips); i++)
		CHECK(ioctl(vm.fd, KVM_SET_IRQCHIP, &snapshot.header->irqchips[i]));
	struct kvm_clock_data clock = {.clock = snapshot.header->clock.clock};
	CHECK(ioctl(vm.fd, KVM_SET_CLOCK, &clock));
	trace_mark("state loaded", 0);
}
