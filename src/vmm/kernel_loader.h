// SPDX-License-Identifier: GPL-2.0-only
// Puts a Linux kernel and everything it needs to know into guest RAM, for a cold boot.
#pragma once
#include <stdint.h>

struct loaded_kernel {
	uint64_t entry; // address of the first instruction
	uint64_t end;   // address of the first byte behind the kernel
};

struct loaded_kernel load_kernel(const char *path);

// Write the boot parameters, the command line, the initial RAM disk and the CPU table.
// `initrd_path` may be null.
void write_boot_information(const struct loaded_kernel *kernel, const char *initrd_path,
			    const char *command_line);
