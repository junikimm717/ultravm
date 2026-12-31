// SPDX-License-Identifier: GPL-2.0-only
// Guest RAM: where things are in it, and the only way to reach it safely.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define PAGE_SIZE 4096ul
#define HUGE_PAGE_SIZE (2ul << 20)

// What we place in low memory before a cold boot
#define GDT_ADDRESS 0x500ul
#define BOOT_PARAMS_ADDRESS 0x7000ul
#define BOOT_STACK_TOP 0x8ff0ul
#define PAGE_TABLE_ADDRESS 0x9000ul
#define COMMAND_LINE_ADDRESS 0x20000ul
#define MP_TABLE_ADDRESS 0x9fc00ul
#define CONVENTIONAL_MEMORY_END 0x9fc00ul // below 1 MiB, the rest belongs to the PC's firmware
#define HIGH_MEMORY_START 0x100000ul

// Device registers live between low RAM and 4 GiB. The rest of RAM starts at 4 GiB.
#define UPPER_RAM_START (1ull << 32)

struct guest_memory {
	uint8_t *base;
	uint64_t size;
	uint64_t low_size; // the part below 4 GiB, starting at address 0
};
extern struct guest_memory guest_memory;

void guest_memory_allocate(uint64_t size);

// Give the memory to the VM. This may wait for a millisecond or two, in which KVM makes sure that
// no other CPU still uses its old list of memory.
void guest_memory_register(void);

// Translate a guest-physical range to a pointer. Returns null unless all of it is RAM.
void *guest_pointer(uint64_t address, uint64_t length);

// The guest-physical address of the byte at `offset` in RAM.
uint64_t guest_address(uint64_t offset);

// Give RAM that the guest does not use back to the host. It then has the content of the snapshot,
// or zeros. The range comes from the guest.
void guest_memory_return(uint64_t address, uint64_t length);

// Have KVM record which pages the guest writes to. Taking the log starts a new one. It has one bit
// for each page of RAM.
void guest_memory_start_log(void);
void guest_memory_stop_log(void);
void guest_memory_take_log(uint64_t *pages);

// Map guest RAM in the VM's page tables in bulk, instead of one exit per page. Only one thread at a
// time can do this with the same vCPU. Only an optimisation: returns false if it is not possible.
bool guest_memory_map(int vcpu, uint64_t address, uint64_t length);
