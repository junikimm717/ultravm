// SPDX-License-Identifier: GPL-2.0-only
// The first serial port of a PC (a 16550 at COM1), which is the guest's console.
#pragma once
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#define UART_FIRST_PORT 0x3f8
#define UART_REGISTER_COUNT 8

// Named as in the data sheet of the 16550
struct uart_registers {
	uint8_t ier, lcr, mcr, scr, dll, dlm, fcr;
	bool transmit_empty_pending; // the guest has not yet been told that it may send more
	int irq_level;
};

struct uart {
	pthread_mutex_t lock;
	struct uart_registers registers;
	uint8_t input[1024];
	unsigned input_read, input_written; // both only ever count up
};
extern struct uart uart;

void uart_write(int reg, uint8_t value);
uint8_t uart_read(int reg);

// Pass a byte from the outside to the guest. Returns false if there is no room for it.
bool uart_receive(uint8_t byte);
