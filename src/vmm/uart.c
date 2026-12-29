// SPDX-License-Identifier: GPL-2.0-only
// The first serial port of a PC (a 16550 at COM1), which is the guest's console.
#include "uart.h"
#include "vm.h"

#include <linux/serial_reg.h>
#include <unistd.h>

#define UART_IRQ 4
#define IIR_FIFOS_ENABLED 0xc0

struct uart uart = {.lock = PTHREAD_MUTEX_INITIALIZER, .registers.dll = 1};

static bool has_input(void)
{
	return uart.input_read != uart.input_written;
}

static void push_input(uint8_t byte)
{
	uart.input[uart.input_written++ % sizeof(uart.input)] = byte;
}

static uint8_t interrupt_reason(void)
{
	if ((uart.registers.ier & UART_IER_RDI) && has_input())
		return UART_IIR_RDI;
	if ((uart.registers.ier & UART_IER_THRI) && uart.registers.transmit_empty_pending)
		return UART_IIR_THRI;
	return UART_IIR_NO_INT;
}

static void set_irq_level(int level)
{
	if (level == uart.registers.irq_level)
		return;
	uart.registers.irq_level = level;
	vm_set_irq(UART_IRQ, level);
}

static void update_irq(void)
{
	set_irq_level(interrupt_reason() != UART_IIR_NO_INT);
}

static void transmit(uint8_t byte)
{
	if (uart.registers.mcr & UART_MCR_LOOP) {
		push_input(byte);
		return;
	}
	if (write(STDOUT_FILENO, &byte, 1) < 0) {
		// nobody is listening, like a serial port without a cable
	}
	uart.registers.transmit_empty_pending = true;
	// The interrupt is edge-triggered: lower the line, so that raising it again is noticed
	if (interrupt_reason() == UART_IIR_THRI)
		set_irq_level(0);
}

static void write_register(int reg, uint8_t value)
{
	struct uart_registers *registers = &uart.registers;
	bool divisor_access = registers->lcr & UART_LCR_DLAB;
	switch (reg) {
	case UART_TX:
		if (divisor_access)
			registers->dll = value;
		else
			transmit(value);
		break;
	case UART_IER:
		if (divisor_access) {
			registers->dlm = value;
			break;
		}
		if ((value & UART_IER_THRI) && !(registers->ier & UART_IER_THRI))
			registers->transmit_empty_pending = true;
		registers->ier = value & 0x0f;
		break;
	case UART_FCR:
		registers->fcr = value;
		if (value & UART_FCR_CLEAR_RCVR)
			uart.input_read = uart.input_written;
		break;
	case UART_LCR:
		registers->lcr = value;
		break;
	case UART_MCR:
		registers->mcr = value & 0x1f;
		break;
	case UART_SCR:
		registers->scr = value;
		break;
	}
}

static uint8_t read_modem_status(void)
{
	uint8_t mcr = uart.registers.mcr;
	if (!(mcr & UART_MCR_LOOP))
		return UART_MSR_DCD | UART_MSR_DSR | UART_MSR_CTS;
	// In loopback mode, the four outputs are connected to the four inputs
	return (mcr & UART_MCR_DTR ? UART_MSR_DSR : 0) | (mcr & UART_MCR_RTS ? UART_MSR_CTS : 0) |
	       (mcr & UART_MCR_OUT1 ? UART_MSR_RI : 0) | (mcr & UART_MCR_OUT2 ? UART_MSR_DCD : 0);
}

static uint8_t read_interrupt_reason(void)
{
	uint8_t reason = interrupt_reason();
	if (reason == UART_IIR_THRI)
		uart.registers.transmit_empty_pending = false;
	return uart.registers.fcr & UART_FCR_ENABLE_FIFO ? reason | IIR_FIFOS_ENABLED : reason;
}

static uint8_t read_register(int reg)
{
	struct uart_registers *registers = &uart.registers;
	bool divisor_access = registers->lcr & UART_LCR_DLAB;
	switch (reg) {
	case UART_RX:
		if (divisor_access)
			return registers->dll;
		return has_input() ? uart.input[uart.input_read++ % sizeof(uart.input)] : 0;
	case UART_IER:
		return divisor_access ? registers->dlm : registers->ier;
	case UART_IIR:
		return read_interrupt_reason();
	case UART_LCR:
		return registers->lcr;
	case UART_MCR:
		return registers->mcr;
	case UART_LSR:
		return UART_LSR_TEMT | UART_LSR_THRE | (has_input() ? UART_LSR_DR : 0);
	case UART_MSR:
		return read_modem_status();
	case UART_SCR:
		return registers->scr;
	}
	return 0;
}

void uart_write(int reg, uint8_t value)
{
	pthread_mutex_lock(&uart.lock);
	write_register(reg, value);
	update_irq();
	pthread_mutex_unlock(&uart.lock);
}

uint8_t uart_read(int reg)
{
	pthread_mutex_lock(&uart.lock);
	uint8_t value = read_register(reg);
	update_irq();
	pthread_mutex_unlock(&uart.lock);
	return value;
}

bool uart_receive(uint8_t byte)
{
	pthread_mutex_lock(&uart.lock);
	bool has_room = uart.input_written - uart.input_read < sizeof(uart.input);
	if (has_room) {
		push_input(byte);
		update_irq();
	}
	pthread_mutex_unlock(&uart.lock);
	return has_room;
}
