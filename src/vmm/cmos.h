// SPDX-License-Identifier: GPL-2.0-only
// The battery-backed clock of a PC, from which Linux reads the time when it boots.
#pragma once
#include <stdint.h>

#define CMOS_INDEX_PORT 0x70
#define CMOS_DATA_PORT 0x71

extern uint8_t cmos_index; // the register that the guest has selected

void cmos_initialize(void);
uint8_t cmos_read(void);
