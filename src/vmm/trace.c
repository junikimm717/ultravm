// SPDX-License-Identifier: GPL-2.0-only
// Timing and statistics for -v. Collected in memory and printed when the VM ends.
#define _GNU_SOURCE
#include "trace.h"
#include "util.h"
#include "vm.h"

#include <linux/kvm.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define MAX_MARKS 4096
#define PORT_COUNT 65536

struct mark {
	uint64_t time;
	const char *label;
	uint32_t value;
};

bool verbose;
static struct {
	uint64_t start_time;
	struct mark marks[MAX_MARKS];
	atomic_int mark_count;
	atomic_ulong port_accesses;
	atomic_ulong mmio_accesses;
	uint32_t accesses_per_port[PORT_COUNT];
	int statistics_fd;
} trace = {.statistics_fd = -1};

void trace_start(void)
{
	trace.start_time = monotonic_ns();
}

void trace_mark(const char *label, uint32_t value)
{
	if (!verbose)
		return;
	int index = atomic_fetch_add(&trace.mark_count, 1);
	if (index < MAX_MARKS)
		trace.marks[index] = (struct mark){monotonic_ns(), label, value};
}

void trace_port_access(uint16_t port)
{
	if (!verbose)
		return;
	trace.port_accesses++;
	trace.accesses_per_port[port]++;
}

void trace_mmio_access(void)
{
	if (verbose)
		trace.mmio_accesses++;
}

// While a vCPU runs, KVM lets nobody else make calls about it. So this cannot wait until the end.
void trace_open_statistics(void)
{
	if (verbose)
		trace.statistics_fd = ioctl(vm.vcpus[0].fd, KVM_GET_STATS_FD, 0);
}

static void print_marks(void)
{
	uint64_t previous = trace.start_time;
	int count = trace.mark_count < MAX_MARKS ? trace.mark_count : MAX_MARKS;
	for (int i = 0; i < count; i++) {
		const struct mark *mark = &trace.marks[i];
		fprintf(stderr, "[%9.3f ms +%8.3f] %s %u\n", (mark->time - trace.start_time) / 1e6,
			(mark->time - previous) / 1e6, mark->label, mark->value);
		previous = mark->time;
	}
}

static void print_accesses(void)
{
	fprintf(stderr, "exits: io=%lu mmio=%lu\n", trace.port_accesses, trace.mmio_accesses);
	for (int port = 0; port < PORT_COUNT; port++)
		if (trace.accesses_per_port[port] > 3)
			fprintf(stderr, "  port %#x: %u\n", port, trace.accesses_per_port[port]);
}

static void print_kvm_statistics(void)
{
	int fd = trace.statistics_fd;
	struct kvm_stats_header header;
	if (fd < 0 || pread(fd, &header, sizeof(header), 0) != sizeof(header))
		return;
	// Not allocated: this may run on a helper thread, for which malloc() needs mprotect() first
	static _Alignas(struct kvm_stats_desc) char buffer[256];
	struct kvm_stats_desc *descriptor = (struct kvm_stats_desc *)buffer;
	size_t descriptor_size = sizeof(*descriptor) + header.name_size;
	if (descriptor_size > sizeof(buffer))
		return;
	for (uint32_t i = 0; i < header.num_desc; i++) {
		uint64_t value = 0;
		off_t position = header.desc_offset + i * descriptor_size;
		if (pread(fd, descriptor, descriptor_size, position) != (ssize_t)descriptor_size)
			return;
		if (descriptor->size != 1) // a histogram
			continue;
		position = header.data_offset + descriptor->offset;
		if (pread(fd, &value, sizeof(value), position) == sizeof(value) && value)
			fprintf(stderr, "  kvm.%s = %lu\n", descriptor->name, value);
	}
}

void trace_print(void)
{
	if (!verbose)
		return;
	print_marks();
	print_accesses();
	print_kvm_statistics();
}
