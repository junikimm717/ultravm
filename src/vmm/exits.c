// SPDX-License-Identifier: GPL-2.0-only
// Handles what the guest does to devices: KVM stops the vCPU, and we carry out the access.
#include "exits.h"
#include "cmos.h"
#include "disk_growth.h"
#include "fork_control.h"
#include "guest_memory.h"
#include "sandbox_test.h"
#include "snapshot.h"
#include "trace.h"
#include "uart.h"
#include "virtio.h"
#include "vm.h"
#include "working_set.h"

#include <stdbool.h>
#include <string.h>

#define SYSTEM_CONTROL_PORT 0x61
#define SYSTEM_CONTROL_TIMER_DONE 0x20 // Linux waits for this if it measures the speed of the TSC
#define KEYBOARD_CONTROLLER_PORT 0x64
#define KEYBOARD_CONTROLLER_RESET 0xfe // the traditional way to reboot a PC
#define POWER_OFF_PORT 0x604

// Our own ports, used by our patches to Linux
#define TRACE_PORT 0x5e0            // write: add a line to the output of -v
#define DISK_GROWTH_PORT 0x5e4      // in MiB. read: how much is possible, write: grow by that
#define SNAPSHOT_CONTROL_PORT 0x5e8 // read: is saving possible? write: save now
#define SNAPSHOT_RESUME_PORT 0x5ec  // read: what a clone needs to become itself
#define SNAPSHOT_MAGIC_VALUE 0x4d565346
#define FREE_MEMORY_PORT 0x5f0     // read: 1. write: huge pages that the guest does not use
#define FREE_MEMORY_COUNT_SHIFT 20 // their number is above the number of the first one
#define FORK_PORT 0x5f4 // read: enum fork_state. write: the page of a list of free memory

static bool is_uart_port(uint16_t port)
{
	return port >= UART_FIRST_PORT && port < UART_FIRST_PORT + UART_REGISTER_COUNT;
}

// A training run has the snapshot open for writing too, but runs from it.
static bool can_save_snapshot(void)
{
	if (fork_control.listen_fd >= 0)
		return fork_control.state == FORK_WANTED || fork_control.state == FORK_READY;
	return snapshot.fd >= 0 && !training.duration_ms;
}

static void return_free_memory(uint32_t value)
{
	uint64_t first = value & ((1u << FREE_MEMORY_COUNT_SHIFT) - 1);
	uint64_t count = value >> FREE_MEMORY_COUNT_SHIFT;
	guest_memory_return(first * HUGE_PAGE_SIZE, count * HUGE_PAGE_SIZE);
}

static void write_port(uint16_t port, const uint8_t *data, uint8_t size)
{
	uint32_t value = 0;
	memcpy(&value, data, size);
	if (is_uart_port(port)) {
		if (port == UART_FIRST_PORT)
			sandbox_test_on_serial_output(*data);
		uart_write(port - UART_FIRST_PORT, *data);
		return;
	}
	switch (port) {
	case TRACE_PORT:
		trace_mark("guest", value);
		break;
	case CMOS_INDEX_PORT:
		cmos_index = *data & 0x7f;
		break;
	case KEYBOARD_CONTROLLER_PORT:
		if (*data == KEYBOARD_CONTROLLER_RESET)
			vm_exit(0);
		break;
	case POWER_OFF_PORT:
		vm_exit(0);
	case SNAPSHOT_CONTROL_PORT:
		if (size == sizeof(value) && can_save_snapshot())
			snapshot.requested = true;
		break;
	case DISK_GROWTH_PORT:
		if (size == sizeof(value))
			disk_grow(value);
		break;
	case FREE_MEMORY_PORT:
		if (size == sizeof(value))
			return_free_memory(value);
		break;
	case FORK_PORT:
		if (size == sizeof(value))
			fork_control_take_free_list(value);
		break;
	}
}

static void read_port(uint16_t port, uint8_t *data, uint8_t size)
{
	memset(data, 0xff, size);
	if (is_uart_port(port)) {
		*data = uart_read(port - UART_FIRST_PORT);
	} else if (port == CMOS_DATA_PORT) {
		*data = cmos_read();
	} else if (port == SYSTEM_CONTROL_PORT) {
		*data = SYSTEM_CONTROL_TIMER_DONE;
	} else if (port == SNAPSHOT_CONTROL_PORT && size == sizeof(uint32_t)) {
		uint32_t value = can_save_snapshot() ? SNAPSHOT_MAGIC_VALUE : 0;
		memcpy(data, &value, sizeof(value));
	} else if (port == DISK_GROWTH_PORT && size == sizeof(uint32_t)) {
		uint32_t value = disk_growth_available();
		memcpy(data, &value, sizeof(value));
	} else if (port == SNAPSHOT_RESUME_PORT && size == sizeof(uint32_t)) {
		uint32_t value = snapshot_next_resume_word();
		memcpy(data, &value, sizeof(value));
	} else if (port == FREE_MEMORY_PORT && size == sizeof(uint32_t)) {
		memcpy(data, &(uint32_t){1}, sizeof(uint32_t));
	} else if (port == FORK_PORT && size == sizeof(uint32_t)) {
		uint32_t value = fork_control.state;
		memcpy(data, &value, sizeof(value));
	}
}

void handle_port_access(struct kvm_run *run)
{
	uint8_t *data = (uint8_t *)run + run->io.data_offset;
	trace_port_access(run->io.port);
	for (uint32_t i = 0; i < run->io.count; i++) {
		if (run->io.direction == KVM_EXIT_IO_OUT)
			write_port(run->io.port, data, run->io.size);
		else
			read_port(run->io.port, data, run->io.size);
		data += run->io.size;
	}
}

void handle_mmio_access(struct kvm_run *run)
{
	uint64_t address = run->mmio.phys_addr;
	uint64_t index = (address - DEVICE_REGISTERS_START) / DEVICE_REGISTERS_SIZE;
	uint32_t offset = address % DEVICE_REGISTERS_SIZE;
	trace_mmio_access();
	// The index has 64 bits because the guest can use addresses far above its RAM
	if (address < DEVICE_REGISTERS_START || index >= (uint64_t)devices.count) {
		if (!run->mmio.is_write)
			memset(run->mmio.data, 0xff, sizeof(run->mmio.data));
		return;
	}
	struct virtio_device *device = &devices.list[index];
	if (run->mmio.is_write)
		virtio_write_register(device, offset, run->mmio.data, run->mmio.len);
	else
		virtio_read_register(device, offset, run->mmio.data, run->mmio.len);
}
