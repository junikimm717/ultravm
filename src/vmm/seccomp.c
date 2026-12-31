// SPDX-License-Identifier: GPL-2.0-only
// Builds the list of system calls that this process may still make while the guest runs.
//
// It is a program for the kernel's BPF interpreter, which looks at the number and the arguments of
// every system call. "Load" puts one of them into its only register, and the instructions after it
// compare that.
#define _GNU_SOURCE
#include "seccomp.h"
#include "disk_growth.h"
#include "fork_control.h"
#include "profiler.h"
#include "snapshot.h"
#include "terminal.h"
#include "trace.h"
#include "util.h"
#include "virtio.h"
#include "virtio_console.h"
#include "working_set.h"

#include <linux/audit.h>
#include <linux/if_tun.h>
#include <linux/kvm.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <termios.h>
#include <unistd.h>

// Their definitions need struct termios2, whose header conflicts with <termios.h>
#undef TCGETS2
#undef TCSETS2
#define TCGETS2 0x802c542a
#define TCSETS2 0x402c542b

#define LOAD_FIELD(filter, field)                                                                  \
	add_instruction(filter, BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, field), 0, \
			0)

struct device_summary {
	bool has_disk_file, has_writable_disk_file; // not counting private copies, which are memory
	bool has_network, has_tap;
	bool has_channel;
	bool has_direct; // connections (-V)
};

// A comparison skips `if_true` or `if_false` instructions.
static void add_instruction(struct syscall_filter *filter, uint16_t code, uint32_t operand,
			    uint8_t if_true, uint8_t if_false)
{
	if (filter->length == MAX_FILTER_LENGTH)
		die("the system call filter is too long");
	filter->instructions[filter->length++] =
	    (struct sock_filter){code, if_true, if_false, operand};
}

static void add_allow(struct syscall_filter *filter)
{
	add_instruction(filter, BPF_RET | BPF_K, SECCOMP_RET_ALLOW, 0, 0);
}

static void add_kill(struct syscall_filter *filter)
{
	add_instruction(filter, BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS, 0, 0);
}

static void allow_if(struct syscall_filter *filter, uint32_t value)
{
	add_instruction(filter, BPF_JMP | BPF_JEQ | BPF_K, value, 0, 1);
	add_allow(filter);
}

#define ALLOW_EACH(filter, ...)                                                                    \
	do {                                                                                       \
		static const uint32_t values_[] = {__VA_ARGS__};                                   \
		for (unsigned i_ = 0; i_ < ARRAY_SIZE(values_); i_++)                              \
			allow_if(filter, values_[i_]);                                             \
	} while (0)

static struct device_summary summarize_devices(void)
{
	struct device_summary summary = {0};
	for (int i = 0; i < devices.count; i++) {
		const struct virtio_device *device = &devices.list[i];
		if (device->type == VIRTIO_ID_BLOCK && !device->disk.private_copy) {
			summary.has_disk_file = true;
			summary.has_writable_disk_file |= !device->disk.read_only;
		} else if (device->type == VIRTIO_ID_CONSOLE) {
			summary.has_channel = true;
		} else if (device->type == VIRTIO_ID_VSOCK) {
			summary.has_direct = true;
		} else if (device->type == VIRTIO_ID_NET) {
			summary.has_network = true;
			summary.has_tap |= !device->network.is_stream;
		}
	}
	return summary;
}

static void allow_ioctls(struct syscall_filter *filter, const struct device_summary *summary)
{
	ALLOW_EACH(filter, KVM_RUN, KVM_IRQ_LINE, KVM_GET_REGS);
	if (summary->has_tap)
		allow_if(filter, TUNSETOFFLOAD);
	if (terminal.is_raw)
		ALLOW_EACH(filter, TCSETS, TCSETS2, TCGETS, TCGETS2);
	if (snapshot.fd >= 0 || fork_control.listen_fd >= 0)
		ALLOW_EACH(filter, KVM_GET_MP_STATE, KVM_GET_SREGS, KVM_GET_DEBUGREGS, KVM_GET_XCRS,
			   KVM_GET_XSAVE2, KVM_GET_LAPIC, KVM_GET_VCPU_EVENTS, KVM_GET_CPUID2,
			   KVM_GET_MSRS, KVM_GET_DEVICE_ATTR, KVM_GET_TSC_KHZ, KVM_GET_CLOCK,
			   KVM_GET_IRQCHIP);
	if (fork_control.listen_fd >= 0)
		ALLOW_EACH(filter, KVM_SET_USER_MEMORY_REGION, KVM_GET_DIRTY_LOG);
	if (profiler.interval_us)
		ALLOW_EACH(filter, KVM_TRANSLATE, TCGETS, TCGETS2); // the C library calls isatty()
}

// ioctl() is checked first because KVM_RUN is by far the most frequent call.
static void add_ioctl_check(struct syscall_filter *filter, const struct device_summary *summary)
{
	int comparison = filter->length;
	add_instruction(filter, BPF_JMP | BPF_JEQ | BPF_K, SYS_ioctl, 0, 0);
	int first = filter->length;
	LOAD_FIELD(filter, args[1]);
	allow_ioctls(filter, summary);
	add_kill(filter);
	filter->instructions[comparison].jf = filter->length - first;
}

static void allow_device_calls(struct syscall_filter *filter, const struct device_summary *summary)
{
	if (summary->has_disk_file)
		ALLOW_EACH(filter, SYS_preadv, SYS_fdatasync);
	if (summary->has_writable_disk_file)
		ALLOW_EACH(filter, SYS_pwritev, SYS_fallocate);
	if (disk_growth_is_possible())
		ALLOW_EACH(filter, SYS_fstat, SYS_newfstatat, SYS_fstatfs, SYS_ftruncate);
	if (summary->has_channel) {
		ALLOW_EACH(filter, SYS_readv, SYS_writev, SYS_poll);
		if (byte_channel.listen_fd >= 0)
			ALLOW_EACH(filter, SYS_accept4, SYS_close);
	}
	if (summary->has_direct)
		ALLOW_EACH(filter, SYS_poll, SYS_accept4, SYS_close, SYS_readv, SYS_shutdown);
	if (summary->has_network) {
		allow_if(filter, SYS_poll);
		if (summary->has_tap)
			allow_if(filter, SYS_writev);
		else
			ALLOW_EACH(filter, SYS_recvfrom, SYS_sendto);
	}
}

// Giving memory back to the host is the only use of madvise()
static void allow_returning_memory(struct syscall_filter *filter)
{
	add_instruction(filter, BPF_JMP | BPF_JEQ | BPF_K, SYS_madvise, 0, 4);
	LOAD_FIELD(filter, args[2]);
	add_instruction(filter, BPF_JMP | BPF_JEQ | BPF_K, MADV_DONTNEED, 0, 1);
	add_allow(filter);
	add_kill(filter);
}

// Without this check, it could end other programs of the user on hosts with an old Landlock.
static void allow_signals_to_ourselves(struct syscall_filter *filter)
{
	add_instruction(filter, BPF_JMP | BPF_JEQ | BPF_K, SYS_tgkill, 0, 4);
	LOAD_FIELD(filter, args[0]);
	add_instruction(filter, BPF_JMP | BPF_JEQ | BPF_K, getpid(), 0, 1);
	add_allow(filter);
	add_kill(filter);
}

// What malloc() and stdio need
static void allow_c_library_calls(struct syscall_filter *filter)
{
	ALLOW_EACH(filter, SYS_pread64, SYS_brk, SYS_munmap, SYS_close, SYS_fstat, SYS_newfstatat);
	// mmap(), but not for executable memory
	add_instruction(filter, BPF_JMP | BPF_JEQ | BPF_K, SYS_mmap, 0, 4);
	LOAD_FIELD(filter, args[2]);
	add_instruction(filter, BPF_JMP | BPF_JSET | BPF_K, PROT_EXEC, 1, 0);
	add_allow(filter);
	add_kill(filter);
}

void build_syscall_filter(struct syscall_filter *filter)
{
	const struct device_summary summary = summarize_devices();
	const bool can_fork = fork_control.listen_fd >= 0;
	const bool may_save_snapshot = snapshot.fd >= 0 || can_fork;
	filter->length = 0;
	LOAD_FIELD(filter, arch);
	add_instruction(filter, BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0);
	add_kill(filter);
	LOAD_FIELD(filter,
		   nr); // numbers of the x32 variant have bit 30 set, and match nothing below
	add_ioctl_check(filter, &summary);
	ALLOW_EACH(filter, SYS_read, SYS_write, SYS_futex, SYS_clock_nanosleep, SYS_pause,
		   SYS_restart_syscall, SYS_clock_gettime, SYS_gettimeofday, SYS_time,
		   SYS_exit_group);
	allow_device_calls(filter, &summary);
	if (may_save_snapshot)
		ALLOW_EACH(filter, SYS_pwrite64, SYS_ftruncate, SYS_fstat, SYS_newfstatat);
	if (training.duration_ms || can_fork)
		allow_if(filter, SYS_pread64);
	if (can_fork)
		ALLOW_EACH(filter, SYS_recvmsg, SYS_getrandom, SYS_poll, SYS_accept4, SYS_close);
	if (profiler.interval_us || may_save_snapshot) {
		ALLOW_EACH(filter, SYS_getpid, SYS_rt_sigprocmask, SYS_rt_sigreturn);
		allow_signals_to_ourselves(filter);
	}
	allow_returning_memory(filter);
	if (verbose || profiler.interval_us)
		allow_c_library_calls(filter);
	add_kill(filter);
}
