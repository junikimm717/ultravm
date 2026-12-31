// SPDX-License-Identifier: GPL-2.0-only
// Runs the system call filter on every system call number, ioctl command and foreign architecture
// there is, and prints what it allows.
//
// usage: filter [CONFIGURATIONS]     digits from the table below (default 0, the one that allows
// most)
#include "disk_growth.h"
#include "fork_control.h"
#include "seccomp.h"
#include "snapshot.h"
#include "terminal.h"
#include "util.h"
#include "virtio.h"

#include <linux/audit.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>

#define THREAD_COUNT 12
#define MAX_PRINTED 64

enum subject { SYSCALL_NUMBERS, IOCTL_COMMANDS, ARCHITECTURES, SUBJECT_COUNT };

static const char *const subject_names[] = {
    [SYSCALL_NUMBERS] = "syscalls with zero args",
    [IOCTL_COMMANDS] = "ioctl commands",
    [ARCHITECTURES] = "architectures",
};

static const struct configuration {
	const char *name;
	bool has_terminal;
	bool can_save_snapshot;
	bool can_fork;
	bool can_grow;
	int device_count;
	struct virtio_device devices[2];
} configurations[] = {
    {
	.name = "disk that can grow + passt + terminal",
	.has_terminal = true,
	.can_grow = true,
	.device_count = 2,
	.devices = {{.type = VIRTIO_ID_BLOCK}, {.type = VIRTIO_ID_NET, .network.is_stream = true}},
    },
    {.name = "no devices"},
    {
	.name = "read-only disk + tap",
	.device_count = 2,
	.devices = {{.type = VIRTIO_ID_BLOCK, .disk.read_only = true}, {.type = VIRTIO_ID_NET}},
    },
    {
	.name = "only direct connections (-V)",
	.device_count = 1,
	.devices = {{.type = VIRTIO_ID_VSOCK}},
    },
    {
	.name = "while a snapshot can be taken (-s)",
	.can_save_snapshot = true,
	.device_count = 1,
	.devices = {{.type = VIRTIO_ID_BLOCK}},
    },
    {
	.name = "a VM that stays, and that fvm fork can save (-V and -F)",
	.can_fork = true,
	.device_count = 2,
	.devices = {{.type = VIRTIO_ID_BLOCK, .disk.private_copy = (uint8_t *)1},
		    {.type = VIRTIO_ID_VSOCK}},
    },
};

static struct syscall_filter filter;
static struct {
	uint32_t values[MAX_PRINTED];
	atomic_int count;
} allowed;

struct job {
	pthread_t thread;
	uint32_t first_value;
	enum subject subject;
};

// Does what the kernel does with the filter
static uint32_t run_filter(const struct seccomp_data *data)
{
	uint32_t accumulator = 0;
	for (int position = 0; position < filter.length; position++) {
		const struct sock_filter instruction = filter.instructions[position];
		bool condition;
		switch (instruction.code) {
		case BPF_LD | BPF_W | BPF_ABS:
			memcpy(&accumulator, (const char *)data + instruction.k, 4);
			break;
		case BPF_JMP | BPF_JEQ | BPF_K:
			condition = accumulator == instruction.k;
			position += condition ? instruction.jt : instruction.jf;
			break;
		case BPF_JMP | BPF_JSET | BPF_K:
			condition = accumulator & instruction.k;
			position += condition ? instruction.jt : instruction.jf;
			break;
		case BPF_RET | BPF_K:
			return instruction.k;
		default:
			abort();
		}
	}
	abort();
}

static struct seccomp_data make_call(enum subject subject, uint32_t value)
{
	switch (subject) {
	case SYSCALL_NUMBERS:
		return (struct seccomp_data){.arch = AUDIT_ARCH_X86_64, .nr = value};
	case IOCTL_COMMANDS: // the kernel ignores the upper half of the command, and so must the
			     // filter
		return (struct seccomp_data){
		    .arch = AUDIT_ARCH_X86_64, .nr = SYS_ioctl, .args[1] = value | 0xdeadull << 32};
	default:
		return (struct seccomp_data){.arch = value, .nr = SYS_read};
	}
}

static void *try_values(void *argument)
{
	const struct job *job = argument;
	for (uint64_t value = job->first_value; value < 1ull << 32; value += THREAD_COUNT) {
		struct seccomp_data call = make_call(job->subject, value);
		if (run_filter(&call) == SECCOMP_RET_KILL_PROCESS)
			continue;
		int index = atomic_fetch_add(&allowed.count, 1);
		if (index < MAX_PRINTED)
			allowed.values[index] = value;
	}
	return NULL;
}

static int compare_values(const void *a, const void *b)
{
	uint32_t left = *(const uint32_t *)a, right = *(const uint32_t *)b;
	return (left > right) - (left < right);
}

static void print_allowed(enum subject subject)
{
	struct job jobs[THREAD_COUNT];
	allowed.count = 0;
	for (int i = 0; i < THREAD_COUNT; i++) {
		jobs[i] = (struct job){.first_value = i, .subject = subject};
		pthread_create(&jobs[i].thread, NULL, try_values, &jobs[i]);
	}
	for (int i = 0; i < THREAD_COUNT; i++)
		pthread_join(jobs[i].thread, NULL);
	int printed = allowed.count < MAX_PRINTED ? allowed.count : MAX_PRINTED;
	qsort(allowed.values, printed, sizeof(allowed.values[0]), compare_values);
	printf("  allowed %s (%d of 2^32):", subject_names[subject], allowed.count);
	for (int i = 0; i < printed; i++)
		printf(subject == SYSCALL_NUMBERS ? " %u" : " %#x", allowed.values[i]);
	printf("\n");
}

static void apply_configuration(const struct configuration *configuration)
{
	terminal.is_raw = configuration->has_terminal;
	snapshot.fd = configuration->can_save_snapshot ? 5 : -1;
	fork_control.listen_fd = configuration->can_fork ? 6 : -1;
	disk_growth_limit = configuration->can_grow ? 1 << 30 : 0;
	devices.count = configuration->device_count;
	memcpy(devices.list, configuration->devices, sizeof(configuration->devices));
	build_syscall_filter(&filter);
}

int main(int argc, char **argv)
{
	const char *chosen = argc > 1 ? argv[1] : "0";
	for (unsigned i = 0; i < ARRAY_SIZE(configurations); i++) {
		if (!strchr(chosen, '0' + i))
			continue;
		apply_configuration(&configurations[i]);
		printf("== %s\n", configurations[i].name);
		for (enum subject subject = 0; subject < SUBJECT_COUNT; subject++)
			print_allowed(subject);
	}
	return 0;
}
