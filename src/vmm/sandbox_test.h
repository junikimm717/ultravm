// SPDX-License-Identifier: GPL-2.0-only
// Hooks for tests/sandbox/attack.c, which acts as if the guest had taken over this process. They do
// nothing unless fastvm is compiled with -DSANDBOX_TEST, which is never done for normal use.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef SANDBOX_TEST
void sandbox_test_on_serial_output(uint8_t byte);
void sandbox_test_in_helper_thread(void);
bool sandbox_test_wants_no_filter(void);
#else
static inline void sandbox_test_on_serial_output(uint8_t byte)
{
	(void)byte;
}
static inline void sandbox_test_in_helper_thread(void)
{
}
static inline bool sandbox_test_wants_no_filter(void)
{
	return false;
}
#endif
