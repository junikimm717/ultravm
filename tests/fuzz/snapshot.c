// SPDX-License-Identifier: GPL-2.0-only
// Starts VMs from damaged snapshots, without KVM. A guest that has taken over fastvm can write
// anything into the file that its branches start from, and that is read before the sandbox is up.
//
// Each case changes some values in a good file, mostly to numbers at the edges, and loads it in a
// process of its own. That may refuse it, or load something odd. But tools must find no wrong
// access to memory, and the VM must not get more than it was given.
//
// usage: snapshot [SECONDS [PROCESSES [CASE]]]     with a CASE, only that one, and in this process
#define _GNU_SOURCE
#include "snapshot.h"
#include "guest_memory.h"
#include "layers.h"
#include "util.h"
#include "virtio_blk.h"
#include "virtio_console.h"
#include "virtio_net.h"
#include "virtio_vsock.h"
#include "vm.h"
#include "working_set.h"

#include <fcntl.h>
#include <linux/virtio_mmio.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define RAM_SIZE (64ul << 20)
#define VCPU_COUNT 2
#define DISK_SIZE (1ul << 20)
#define DISK_BLOCKS (DISK_SIZE / DISK_BLOCK_SIZE)
#define LOOSE_PAGES 100
#define LOOSE_OFFSET (SNAPSHOT_RAM_OFFSET + RAM_SIZE + DISK_SIZE)
#define LOOSE_LIST_OFFSET (LOOSE_OFFSET + LOOSE_PAGES * PAGE_SIZE)
#define FILE_SIZE (LOOSE_LIST_OFFSET + LOOSE_PAGES * sizeof(uint32_t))
#define MAX_CHANGES 3

// Exit statuses. A bad bug can even overwrite the settings of the tools, so that they do not end
// the process with theirs. So everything that is not one of the good ones is a problem.
#define LOADED 42
#define REFUSED 1 // by die()
#define PROBLEM 99

// Settings of the tools. Only what the kernel says about a file that is too short is no problem.
const char *__asan_default_options(void)
{
	return "exitcode=99:handle_sigbus=0:detect_leaks=0";
}

const char *__ubsan_default_options(void)
{
	return "exitcode=99";
}

static struct {
	int base, layer, disk; // files in memory
	char base_path[32], layer_path[32], disk_path[32];
} files;

// ---- a good snapshot

static int create_file(const char *name, char *path, size_t size, uint64_t file_size)
{
	int fd = CHECK(memfd_create(name, 0));
	CHECK(ftruncate(fd, file_size));
	snprintf(path, size, "/proc/self/fd/%d", fd);
	return fd;
}

static void set_up_queues(struct virtio_device *device)
{
	device->status = 15; // the driver is ready
	device->accepted_features = device->offered_features;
	for (int i = 0; i < MAX_QUEUES; i++) {
		uint64_t address = 0x10000 * (1 + MAX_QUEUES * (device - devices.list) + i);
		device->queues[i] = (struct virtqueue){.size = 8,
						       .ready = 1,
						       .descriptors = address,
						       .available = address + 0x1000,
						       .used = address + 0x2000};
	}
}

static void write_header(int fd, bool has_layers)
{
	struct snapshot_header *header = snapshot.header;
	header->has_layers = has_layers;
	header->disk_block_count = has_layers ? DISK_BLOCKS : 0;
	header->loose_offset = LOOSE_OFFSET;
	header->loose_page_count = has_layers ? LOOSE_PAGES : 0;
	header->page_run_count = 50;
	for (int i = 0; i < 50; i++)
		header->page_runs[i] =
		    (struct page_run){.first_page = i * 320, .count = 64, .is_written = i % 2};
	memset(header->chunk_present, 0xff, 1);
	snapshot.fd = fd;
	snapshot_write_header();
}

static void write_lists(int fd)
{
	static struct layer_table table;
	uint32_t pages[LOOSE_PAGES];
	table.count = 1;
	table.identities[0] = identity_of_file(files.base);
	for (unsigned i = 0; i < RAM_SIZE / HUGE_PAGE_SIZE; i++)
		table.chunks[i] = i % 3;
	for (unsigned i = 0; i < DISK_BLOCKS; i++)
		table.disk_blocks[i] = i % 2 ? 2 : 0;
	for (unsigned i = 0; i < LOOSE_PAGES; i++)
		pages[i] = i % 10 ? i * 150 : NO_LOOSE_PAGE;
	snapshot.fd = fd;
	snapshot_write(&table, sizeof(table), LAYER_TABLE_OFFSET);
	snapshot_write(pages, sizeof(pages), LOOSE_LIST_OFFSET);
	for (unsigned i = 0; i < LOOSE_PAGES; i++) // anything but zeros
		snapshot_write("page", 5, LOOSE_OFFSET + i * PAGE_SIZE);
}

static void create_files(void)
{
	files.base = create_file("base", files.base_path, sizeof(files.base_path),
				 SNAPSHOT_RAM_OFFSET + RAM_SIZE);
	files.layer = create_file("layer", files.layer_path, sizeof(files.layer_path), FILE_SIZE);
	files.disk = create_file("disk", files.disk_path, sizeof(files.disk_path), DISK_SIZE);
	snapshot_allocate_header();
	vm.vcpu_count = VCPU_COUNT;
	guest_memory.size = guest_memory.low_size = RAM_SIZE;
	snapshot_allocate_vcpus();
	virtio_add_device(VIRTIO_ID_BLOCK, DISK_FEATURES)->disk.sectors = DISK_SIZE / 512;
	virtio_add_device(VIRTIO_ID_NET, NETWORK_FEATURES);
	virtio_add_device(VIRTIO_ID_CONSOLE, CONSOLE_FEATURES);
	virtio_add_device(VIRTIO_ID_VSOCK, 0);
	for (int i = 0; i < devices.count; i++)
		set_up_queues(&devices.list[i]);
	devices_save(&snapshot.header->devices);
	snapshot.header->devices.open_port_count = 3;
	snapshot.header->disks[0].identity = identity_of_file(files.disk);
	write_header(files.base, false);
	write_header(files.layer, true);
	write_lists(files.layer);
}

// ---- damaging it

static uint64_t random_number(uint64_t *state)
{
	*state ^= *state << 13;
	*state ^= *state >> 7;
	*state ^= *state << 17;
	return *state * 0x2545f4914f6cdd1dull;
}

// The parts of the file, with those often that are small and matter
static uint64_t choose_offset(uint64_t *state)
{
	const uint64_t header_size = sizeof(struct snapshot_header);
	const struct {
		uint64_t start, size;
	} parts[] = {
	    {sizeof(SNAPSHOT_MAGIC), sizeof(struct snapshot_start)},
	    {offsetof(struct snapshot_header, devices), sizeof(struct saved_devices)},
	    {offsetof(struct snapshot_header, devices), 300}, // the first device, which is a disk
	    {offsetof(struct snapshot_header, disks), sizeof(struct saved_disk)},
	    {offsetof(struct snapshot_header, has_layers), 32},
	    {offsetof(struct snapshot_header, host_cpuid), 8},
	    {offsetof(struct snapshot_header, page_run_count), 20 * sizeof(struct page_run)},
	    {header_size + offsetof(struct saved_vcpu, msrs), 8},
	    {header_size + offsetof(struct saved_vcpu, cpuid), 8},
	    {LAYER_TABLE_OFFSET, 64},
	    {LAYER_TABLE_OFFSET + offsetof(struct layer_table, chunks), 40},
	    {LAYER_TABLE_OFFSET + offsetof(struct layer_table, disk_blocks), DISK_BLOCKS},
	    {LOOSE_LIST_OFFSET, LOOSE_PAGES * sizeof(uint32_t)},
	    {0, header_size},
	};
	uint64_t part = random_number(state) % ARRAY_SIZE(parts);
	return parts[part].start + random_number(state) % parts[part].size;
}

static uint64_t choose_value(uint64_t *state)
{
	static const uint64_t edges[] = {
	    0,
	    1,
	    2,
	    3,
	    4,
	    5,
	    8,
	    9,
	    63,
	    64,
	    65,
	    255,
	    256,
	    257,
	    258,
	    512,
	    513,
	    4096,
	    16384,
	    65535,
	    65536,
	    65537,
	    1 << 20,
	    2 << 20,
	    1 << 22,
	    1 << 24,
	    1 << 30,
	    1u << 31,
	    ~0u >> 1,
	    ~0u,
	    1ul << 32,
	    1ul << 40,
	    1ul << 52,
	    1ul << 63,
	    ~0ul >> 1,
	    ~0ul,
	    DISK_SIZE / 512,
	    DISK_SIZE / 512 + 1,
	    RAM_SIZE,
	};
	uint64_t choice = random_number(state);
	if (choice % 4 == 0)
		return random_number(state) >> (choice >> 8) % 64;
	return edges[(choice >> 8) % ARRAY_SIZE(edges)] - (choice >> 32) % 2;
}

static struct {
	uint64_t offset, old_value;
	int size;
} changes_made[MAX_CHANGES];
static int change_count;

static void damage(int fd, uint64_t number, bool is_shown)
{
	uint64_t state = (number + 1) * 0x9e3779b97f4a7c15ull;
	change_count = 1 + random_number(&state) % MAX_CHANGES;
	for (int i = 0; i < change_count; i++) {
		int size = 1 << random_number(&state) % 4;
		uint64_t offset = choose_offset(&state) & ~(uint64_t)(size - 1);
		uint64_t value = choose_value(&state);
		changes_made[i].offset = offset;
		changes_made[i].size = size;
		CHECK(pread(fd, &changes_made[i].old_value, size, offset));
		CHECK(pwrite(fd, &value, size, offset));
		if (is_shown)
			printf("%d bytes at %#lx: %#lx\n", size, offset, value);
	}
}

static void repair(int fd)
{
	while (change_count--)
		CHECK(pwrite(fd, &changes_made[change_count].old_value,
			     changes_made[change_count].size, changes_made[change_count].offset));
}

// ---- loading it

static void must(bool condition, const char *what)
{
	if (condition)
		return;
	fprintf(stderr, "PROBLEM: %s\n", what);
	_exit(PROBLEM);
}

static void check_what_the_vm_got(void)
{
	struct stat wanted, found;
	must(guest_memory.size == RAM_SIZE, "another amount of memory");
	must(vm.vcpu_count == VCPU_COUNT, "another number of CPUs");
	must(!guest_memory.base[RAM_SIZE], "pages behind the end of its memory");
	CHECK(fstat(files.disk, &wanted));
	for (int i = 0; i < devices.count; i++) {
		const struct virtio_device *device = &devices.list[i];
		must(device->type == VIRTIO_ID_BLOCK || device->type == VIRTIO_ID_NET ||
			 device->type == VIRTIO_ID_CONSOLE || device->type == VIRTIO_ID_VSOCK,
		     "a device that does not exist");
		for (int queue = 0; queue < MAX_QUEUES; queue++)
			must(device->queues[queue].size <= QUEUE_SIZE, "too long a queue");
		if (device->type != VIRTIO_ID_BLOCK)
			continue;
		CHECK(fstat(device->fd, &found));
		must(found.st_ino == wanted.st_ino, "a disk that nobody gave it");
		must(device->disk.sectors <= DISK_SIZE / 512, "a disk that is too big");
	}
	for (int i = 0; i < vm.vcpu_count; i++) {
		must(snapshot.vcpus[i].msrs.header.nmsrs <= MAX_MSRS, "too many registers");
		must(snapshot.vcpus[i].cpuid.header.nent <= MAX_CPUID_ENTRIES, "too long a list");
	}
	must(snapshot.header->host_cpuid.header.nent <= MAX_CPUID_ENTRIES, "too long a list");
}

// What the guest finds in the devices must not lead it out of its memory either. Its memory comes
// from the same file, so make it tempting.
static void use_devices(void)
{
	bool wants_input, wants_output;
	struct vring_desc loop = {.len = PAGE_SIZE,
				  .flags = VRING_DESC_F_NEXT | VRING_DESC_F_WRITE};
	for (uint64_t address = 0; address < 0x200000; address += sizeof(loop))
		memcpy(guest_memory.base + address, &loop, sizeof(loop));
	for (int i = 0; i < devices.count; i++) {
		struct virtio_device *device = &devices.list[i];
		uint8_t data[8];
		for (uint32_t offset = 0; offset < 0x200; offset += 4)
			virtio_read_register(device, offset, data, 4);
		if (device->type == VIRTIO_ID_BLOCK)
			virtio_blk_process(device);
		else if (device->type == VIRTIO_ID_NET)
			virtio_net_process(device, &wants_input);
		else if (device->type == VIRTIO_ID_CONSOLE)
			virtio_console_process(device, &wants_input, &wants_output);
		else
			virtio_vsock_process(device);
	}
}

// Like prepare_clone() in main.c. Ends the process.
static void load(void)
{
	char *older[] = {files.base_path}, *disks[] = {files.disk_path};
	const struct restored_connections connections = {
	    .disks = disks, .disk_count = 1, .direct = "none"};
	devices.count = 0;
	memset(&devices, 0, sizeof(devices));
	signal(SIGBUS, SIG_DFL); // the file may be too short for what it promises
	snapshot_allocate_header();
	snapshot_open(files.layer_path, false);
	layers_open(files.layer_path, older, 1);
	working_set_request();
	guest_memory_allocate(snapshot.header->start.ram_size);
	snapshot_map_ram();
	layers_avoid_huge_pages();
	snapshot_restore_devices(&connections);
	layers_close();
	layers_load_loose_pages();
	check_what_the_vm_got();
	use_devices();
	_exit(LOADED);
}

// ---- many of them

static bool is_problem(int status)
{
	if (WIFSIGNALED(status))
		return WTERMSIG(status) != SIGBUS;
	return WEXITSTATUS(status) != LOADED && WEXITSTATUS(status) != REFUSED;
}

static void load_silently(void)
{
	int nowhere = CHECK(open("/dev/null", O_WRONLY));
	dup2(nowhere, STDOUT_FILENO);
	dup2(nowhere, STDERR_FILENO);
	load();
}

// Of all processes together, also on slow computers. The bugs in mutants.py need up to 2600.
#define MIN_CASES 8000

// Each process has files of its own. Returns its exit status.
static int try_cases(int process, int process_count, int seconds)
{
	uint64_t end = monotonic_ns() + seconds * 1000000000ull, loaded = 0, number = process;
	create_files();
	for (; number < MIN_CASES || monotonic_ns() < end; number += process_count) {
		int status;
		damage(files.layer, number, false);
		pid_t child = CHECK(fork());
		if (!child)
			load_silently();
		CHECK(waitpid(child, &status, 0));
		repair(files.layer);
		if (is_problem(status)) {
			printf("PROBLEM. To see it: build/tests/snapshot 0 1 %lu\n", number);
			return 1;
		}
		loaded += WIFEXITED(status) && WEXITSTATUS(status) == LOADED;
	}
	printf("%lu cases, %lu of them could be loaded\n", number / process_count, loaded);
	return loaded ? 0 : 1; // or all of this was for nothing
}

int main(int argc, char **argv)
{
	int seconds = argc > 1 ? atoi(argv[1]) : 5;
	int process_count = argc > 2 ? atoi(argv[2]) : 6, failed = 0, status;
	if (argc > 3) {
		create_files();
		damage(files.layer, strtoull(argv[3], NULL, 10), true);
		fflush(stdout);
		load();
	}
	for (int i = 0; i < process_count; i++)
		if (!CHECK(fork()))
			exit(try_cases(i, process_count, seconds));
	while (wait(&status) > 0)
		failed |= status;
	return failed ? 1 : 0;
}
