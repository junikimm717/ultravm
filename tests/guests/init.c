// SPDX-License-Identifier: GPL-2.0-only
// The smallest first process of a VM: writes "@UP@" to the serial port, then resets. Needs no libc.
#define SYS_IOPERM 173
#define SYS_REBOOT 169
#define SYS_PAUSE 34
#define SERIAL_PORT 0x3f8

static long system_call(long number, long a, long b, long c)
{
	long result;
	register long d __asm__("r10") = 0;

	__asm__ volatile("syscall"
			 : "=a"(result)
			 : "a"(number), "D"(a), "S"(b), "d"(c), "r"(d)
			 : "rcx", "r11", "memory");
	return result;
}

static void write_byte(unsigned short port, char byte)
{
	__asm__ volatile("outb %0,%1" : : "a"(byte), "Nd"(port));
}

__attribute__((force_align_arg_pointer)) void _start(void)
{
	// Straight to the port, because the kernel's console would add its own delay.
	system_call(SYS_IOPERM, SERIAL_PORT, 1, 1);
	for (const char *text = "@UP@"; *text; text++)
		write_byte(SERIAL_PORT, *text);
	system_call(SYS_REBOOT, 0xfee1dead, 672274793, 0x01234567);
	for (;;)
		system_call(SYS_PAUSE, 0, 0, 0);
}
