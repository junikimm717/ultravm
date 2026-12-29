// SPDX-License-Identifier: GPL-2.0-only
// Puts a Linux kernel and everything it needs to know into guest RAM, for a cold boot.
//
// There is no firmware. The uncompressed kernel is copied to where it wants to be and entered
// directly in 64-bit mode, as described in Documentation/arch/x86/boot.rst of Linux.
#define _GNU_SOURCE
#include "kernel_loader.h"
#include "guest_memory.h"
#include "mptable.h"
#include "trace.h"
#include "util.h"
#include "virtio.h"

#include <asm/bootparam.h>
#include <elf.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_PROGRAM_HEADERS 16
#define MAX_COMMAND_LINE 2048
#define E820_RAM 1

// These have fixed values in the boot protocol
#define BOOT_FLAG 0xaa55
#define BOOT_HEADER_MAGIC 0x53726448 // "HdrS"
#define UNKNOWN_BOOT_LOADER 0xff
#define KERNEL_ALIGNMENT 0x1000000

static void load_segment(int fd, const Elf64_Phdr *segment)
{
	uint8_t *target = guest_pointer(segment->p_paddr, segment->p_memsz);
	if (!target || segment->p_filesz > segment->p_memsz)
		die("the kernel does not fit into the VM's memory (-m)");
	// The guest patches most of its code while booting, so its pages cannot stay shared with
	// the file. Copying them right away is faster than mapping them and copying on write.
	for (uint64_t done = 0; done < segment->p_filesz;) {
		ssize_t length =
		    pread(fd, target + done, segment->p_filesz - done, segment->p_offset + done);
		if (length < 0)
			die_errno("reading the kernel");
		if (length == 0)
			die("the kernel image is incomplete");
		done += length;
	}
}

struct loaded_kernel load_kernel(const char *path)
{
	Elf64_Ehdr header;
	Elf64_Phdr segments[MAX_PROGRAM_HEADERS];
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		die_errno("kernel %s", path);
	if (pread(fd, &header, sizeof(header), 0) != sizeof(header) ||
	    memcmp(header.e_ident, ELFMAG, SELFMAG) || header.e_machine != EM_X86_64 ||
	    header.e_phnum > MAX_PROGRAM_HEADERS)
		die("%s: need an uncompressed kernel for x86-64 (the file vmlinux, not bzImage)",
		    path);
	size_t size = header.e_phnum * sizeof(segments[0]);
	if (pread(fd, segments, size, header.e_phoff) != (ssize_t)size)
		die("%s: cannot read the program headers", path);

	struct loaded_kernel kernel = {.entry = header.e_entry};
	for (int i = 0; i < header.e_phnum; i++) {
		if (segments[i].p_type != PT_LOAD)
			continue;
		load_segment(fd, &segments[i]);
		uint64_t end = segments[i].p_paddr + segments[i].p_memsz;
		if (end > kernel.end)
			kernel.end = end;
	}
	close(fd);
	trace_mark("kernel loaded", 0);
	return kernel;
}

static void load_initrd(struct setup_header *header, const char *path, uint64_t kernel_end)
{
	struct stat status;
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0 || fstat(fd, &status))
		die_errno("initrd %s", path);
	// Right behind the kernel, so that freeing it does not touch page descriptors far away
	uint64_t address = (kernel_end + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
	uint8_t *target = guest_pointer(address, status.st_size);
	if (!target)
		die("the initrd does not fit into the VM's memory%s",
		    guest_memory.size > guest_memory.low_size ? " below 4 GiB" : " (-m)");
	if (pread(fd, target, status.st_size, 0) != status.st_size)
		die("cannot read the initrd %s", path);
	header->ramdisk_image = address;
	header->ramdisk_size = status.st_size;
	close(fd);
}

// Linux spends up to 20 ms per additional CPU on checking that their time stamp counters agree. All
// our vCPUs are created together and get the same offset from KVM. So if the host trusts its own
// counters, the guest does not need to check again.
static bool host_trusts_tsc(void)
{
	char clock[16];
	return read_small_file("/sys/devices/system/clocksource/clocksource0/current_clocksource",
			       clock, sizeof(clock)) &&
	       !strcmp(clock, "tsc\n");
}

__attribute__((format(printf, 2, 3))) static void append(size_t *length, const char *format, ...)
{
	char *command_line = (char *)guest_memory.base + COMMAND_LINE_ADDRESS;
	va_list arguments;
	va_start(arguments, format);
	*length += vsnprintf(command_line + *length, MAX_COMMAND_LINE - *length, format, arguments);
	va_end(arguments);
	if (*length >= MAX_COMMAND_LINE)
		die("the kernel command line is too long (-a)");
}

static size_t write_command_line(const char *user_part)
{
	size_t length = 0;
	// Fresh memory from mmap() is zero, and our patches to Linux make use of that
	append(&length, "memblock.prezeroed ");
	if (host_trusts_tsc())
		append(&length, "tsc=reliable ");
	append(&length, "%s", user_part);
	for (int i = 0; i < devices.count; i++)
		append(&length, " virtio_mmio.device=4K@%#lx:%d",
		       DEVICE_REGISTERS_START + i * DEVICE_REGISTERS_SIZE, devices.list[i].irq);
	return length;
}

static void write_memory_map(struct boot_params *params)
{
	struct boot_e820_entry *entries = params->e820_table;
	int count = 0;
	uint64_t low_size = guest_memory.low_size;
	entries[count++] = (struct boot_e820_entry){0, CONVENTIONAL_MEMORY_END, E820_RAM};
	entries[count++] =
	    (struct boot_e820_entry){HIGH_MEMORY_START, low_size - HIGH_MEMORY_START, E820_RAM};
	if (guest_memory.size > low_size)
		entries[count++] = (struct boot_e820_entry){UPPER_RAM_START,
							    guest_memory.size - low_size, E820_RAM};
	params->e820_entries = count;
}

void write_boot_information(const struct loaded_kernel *kernel, const char *initrd_path,
			    const char *command_line)
{
	struct boot_params *params =
	    (struct boot_params *)(guest_memory.base + BOOT_PARAMS_ADDRESS);
	params->hdr.type_of_loader = UNKNOWN_BOOT_LOADER;
	params->hdr.boot_flag = BOOT_FLAG;
	params->hdr.header = BOOT_HEADER_MAGIC;
	params->hdr.kernel_alignment = KERNEL_ALIGNMENT;
	write_memory_map(params);
	if (initrd_path)
		load_initrd(&params->hdr, initrd_path, kernel->end);
	params->hdr.cmd_line_ptr = COMMAND_LINE_ADDRESS;
	params->hdr.cmdline_size = write_command_line(command_line);
	mptable_write();
	trace_mark("guest tables", 0);
}
