// SPDX-License-Identifier: GPL-2.0-only
// Snapshots: a running VM saved to a file, to start any number of copies ("clones") from it.
//
// The file is sparse. It contains struct snapshot_header, then a struct saved_vcpu for each vCPU,
// then guest RAM at SNAPSHOT_RAM_OFFSET. Clones map RAM and disks privately, so they share the
// pages that they do not modify. It only works with the build of fastvm that wrote it, on the same
// CPU model.
//
// The guest may have taken over the fastvm that wrote it. So everything in a snapshot is checked
// before use. It also says which files to open as disks. Whoever does not trust it has to name
// them on the command line, with -d.
#pragma once
#include "guest_memory.h"
#include "saved_devices.h"
#include "snapshot_start.h"
#include "virtio.h"
#include "vm.h"

#include <linux/limits.h>
#include <stdatomic.h>

#define SNAPSHOT_RAM_OFFSET (8ul << 20)
#define MAX_CHUNKS (1ul << 19) // a chunk is as big as a huge page, so this is 1 TiB
#define MAX_PAGE_RUNS 65536
#define MAX_MSRS 512
#define MAX_XSAVE_SIZE 16384

struct msr_list {
	struct kvm_msrs header;
	struct kvm_msr_entry entries[MAX_MSRS];
};

struct cpuid_list {
	struct kvm_cpuid2 header;
	struct kvm_cpuid_entry2 entries[MAX_CPUID_ENTRIES];
};

struct saved_vcpu {
	struct kvm_regs regs;
	struct kvm_sregs sregs;
	struct kvm_debugregs debugregs;
	struct kvm_xcrs xcrs;
	struct kvm_lapic_state lapic;
	struct kvm_mp_state mp_state;
	struct kvm_vcpu_events events;
	struct msr_list msrs;
	uint8_t xsave[MAX_XSAVE_SIZE];
	struct cpuid_list cpuid;
};

// To notice when a file is not the same any more
struct file_identity {
	int64_t size, modified_sec, modified_nsec;
};

struct saved_disk {
	char path[PATH_MAX];
	struct file_identity identity;
};

// Consecutive pages that clones use when they start. A run does not cross a multiple of
// MAX_RUN_LENGTH, so that several threads can share the work.
#define MAX_RUN_LENGTH 64
struct page_run {
	uint32_t first_page;
	uint32_t count : 31;
	uint32_t is_written : 1; // so every clone needs a copy; the others can be shared
};

struct snapshot_header {
	struct snapshot_start start;
	uint64_t tsc, tsc_khz;
	struct kvm_clock_data clock;
	struct kvm_irqchip irqchips[3];
	struct saved_devices devices;
	struct saved_disk disks[MAX_DEVICES]; // same index as in the table of devices
	uint32_t has_layers;                  // it only contains changes, see layers.h
	uint64_t disk_block_count;
	uint64_t loose_offset, loose_page_count; // single pages: their contents, then their numbers
	struct cpuid_list host_cpuid;
	uint8_t chunk_present[MAX_CHUNKS / 8]; // one bit each; the others are all zero
	// The working set, filled in by a training run (-W). Last because it is big and usually
	// empty.
	uint32_t page_run_count;
	struct page_run page_runs[MAX_PAGE_RUNS];
};

struct snapshot {
	int fd;                // the file that is being written, or -1
	atomic_bool requested; // the guest has asked for it to be saved
	atomic_bool is_saving; // a vCPU is doing that
	int write_error;       // an error number, or 0
	struct snapshot_header *header;
	struct saved_vcpu *vcpus;
};
extern struct snapshot snapshot;

// ---- the file (snapshot_file.c)

void snapshot_allocate_header(void);
void snapshot_allocate_vcpus(void);

// If this fails, such as when the host's disk is full, it notes that in snapshot.write_error. All
// further calls then do nothing, so it is enough to look at the end.
void snapshot_write(const void *data, size_t size, uint64_t offset);
bool snapshot_has_chunk(uint64_t chunk);
struct file_identity identity_of_file(int fd);
bool is_same_file(const struct file_identity *a, const struct file_identity *b);
void snapshot_open(const char *path, bool writable);
uint64_t ram_chunk_count(void);

// ---- saving (snapshot_save.c)

// Remember the path of a disk for clones.
void snapshot_remember_disk(int device_index, const char *path);

// Create the file, before entering the sandbox.
void snapshot_create_file(const char *path);

// Find out what there is to save, once the VM exists, and while KVM is still open.
void snapshot_prepare_saving(void);

// Save the VM and exit. Runs on the vCPU that asked for it. The guest has parked the others.
__attribute__((noreturn)) void snapshot_save(int requesting_vcpu);

// The same for a VM that was itself started from a snapshot (-F). It goes on afterwards.
void snapshot_save_and_continue(int requesting_vcpu);
void snapshot_prepare_saving_clone(void);
bool snapshot_page_is_zero(const uint8_t *page);
void snapshot_write_header(void);

// ---- restoring (snapshot_restore.c)

struct restored_connections {
	// In the order of the snapshot. Without any, its own paths are used
	char *const *disks;
	int disk_count;
	char *network;       // as for -n, or null
	const char *channel; // as for -x, or null
	const char *direct;  // as for -V, or null
};
void snapshot_restore_devices(const struct restored_connections *connections);
void snapshot_check_cpu(void);
void snapshot_map_ram(void);
void snapshot_restore_vcpus(void);

// What the guest reads after it was resumed, to become different from the other clones: first a
// random seed, then the time. Every word is handed out only once.
uint32_t snapshot_next_resume_word(void);
void snapshot_renew_resume_information(void);
