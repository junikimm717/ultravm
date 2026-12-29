// SPDX-License-Identifier: GPL-2.0-only
// Sampling profiler for the guest kernel (-P): regularly records the call chain of vCPU 0.
#define _GNU_SOURCE
#include "profiler.h"
#include "guest_memory.h"
#include "threads.h"
#include "util.h"
#include "vm.h"

#include <linux/kvm.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <time.h>

#define MAX_DEPTH 24
#define MAX_SAMPLES 100000
#define KERNEL_IMAGE_START 0xffffffff80000000ull // where Linux maps its code
#define KERNEL_HALF_START 0xffff800000000000ull

struct sample {
	uint32_t depth;
	uint64_t addresses[MAX_DEPTH];
};

struct profiler profiler;
static struct sample *samples;
static int sample_count;

void profiler_open(int interval_us, const char *path)
{
	profiler.interval_us = interval_us;
	profiler.output = fopen(path, "we");
	if (!profiler.output)
		die_errno("%s", path);
}

static void ignore_signal(int signal)
{
	(void)signal; // its only purpose is to interrupt KVM_RUN
}

static void *profiler_thread(void *unused)
{
	(void)unused;
	struct timespec interval = {profiler.interval_us / 1000000,
				    profiler.interval_us % 1000000 * 1000};
	for (;;) {
		nanosleep(&interval, NULL);
		pthread_kill(vm.vcpus[0].thread, SIGUSR1);
	}
	return NULL;
}

void profiler_start(void)
{
	if (!profiler.interval_us)
		return;
	samples = allocate_zeroed(MAX_SAMPLES * sizeof(*samples));
	struct sigaction action = {.sa_handler = ignore_signal};
	sigaction(SIGUSR1, &action, NULL);
	threads_add(profiler_thread, NULL, NULL);
}

static const uint64_t *guest_virtual_pointer(uint64_t address)
{
	if (address >= KERNEL_IMAGE_START)
		return guest_pointer(address - KERNEL_IMAGE_START, sizeof(uint64_t));
	struct kvm_translation translation = {.linear_address = address};
	if (ioctl(vm.vcpus[0].fd, KVM_TRANSLATE, &translation) || !translation.valid)
		return NULL;
	return guest_pointer(translation.physical_address, sizeof(uint64_t));
}

void profiler_take_sample(void)
{
	struct kvm_regs registers;
	if (sample_count >= MAX_SAMPLES || ioctl(vm.vcpus[0].fd, KVM_GET_REGS, &registers))
		return;
	struct sample *sample = &samples[sample_count++];
	sample->addresses[sample->depth++] = registers.rip;
	uint64_t frame = registers.rbp;
	while (sample->depth < MAX_DEPTH && frame > KERNEL_HALF_START && !(frame & 7)) {
		const uint64_t *next_frame = guest_virtual_pointer(frame);
		const uint64_t *return_address = guest_virtual_pointer(frame + 8);
		if (!next_frame || !return_address)
			break;
		// Other vCPUs can change both at any time
		uint64_t address = *(const volatile uint64_t *)return_address;
		uint64_t next = *(const volatile uint64_t *)next_frame;
		if (address < KERNEL_IMAGE_START)
			break;
		sample->addresses[sample->depth++] = address;
		if (next <= frame)
			break;
		frame = next;
	}
}

void profiler_write(void)
{
	if (!profiler.output)
		return;
	for (int i = 0; i < sample_count; i++) {
		for (uint32_t depth = 0; depth < samples[i].depth; depth++)
			fprintf(profiler.output, "%lx ", samples[i].addresses[depth]);
		fputc('\n', profiler.output);
	}
	fclose(profiler.output);
}
