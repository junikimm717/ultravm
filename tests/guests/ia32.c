// SPDX-License-Identifier: GPL-2.0-only
// A 32-bit program without libc: exits with status 0 if the kernel runs it and knows 32-bit system
// calls.
#define IA32_EXIT 1

void _start(void)
{
	__asm__ volatile("int $0x80" : : "a"(IA32_EXIT), "b"(0));
	__builtin_trap();
}
