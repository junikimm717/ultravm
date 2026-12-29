// SPDX-License-Identifier: GPL-2.0-only
// Makes KVM refuse to enter vCPUs now and then, as Intel processors on AWS do. refused.py boots a
// VM with a fastvm whose calls of ioctl() come here first.
#include <linux/kvm.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "vm.h"

#define ENTRIES_BETWEEN_PHASES 300

int __real_ioctl(int fd, unsigned long request, ...);

static int refusals_per_phase;
static atomic_int entries;

__attribute__((constructor)) static void read_settings(void)
{
	const char *text = getenv("REFUSALS");
	refusals_per_phase = text ? atoi(text) : 0;
}

static void refuse(int fd)
{
	for (int i = 0; i < vm.vcpu_count; i++) {
		if (vm.vcpus[i].fd != fd)
			continue;
		vm.vcpus[i].run->exit_reason = KVM_EXIT_FAIL_ENTRY;
		vm.vcpus[i].run->fail_entry.hardware_entry_failure_reason = 7;
	}
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
	va_list arguments;
	va_start(arguments, request);
	void *argument = va_arg(arguments, void *);
	va_end(arguments);
	if (request == KVM_RUN) {
		int position = entries++ % (ENTRIES_BETWEEN_PHASES + refusals_per_phase);
		if (position == ENTRIES_BETWEEN_PHASES)
			dprintf(STDOUT_FILENO, "refused\n");
		if (position >= ENTRIES_BETWEEN_PHASES) {
			refuse(fd);
			return 0;
		}
	}
	return __real_ioctl(fd, request, argument);
}
