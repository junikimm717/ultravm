// SPDX-License-Identifier: GPL-2.0-only
// The battery-backed clock of a PC, from which Linux reads the time when it boots.
#include "cmos.h"

#include <time.h>

#define STATUS_A 0x0a
#define STATUS_B 0x0b
#define STATUS_D 0x0d
#define STATUS_A_DIVIDER 0x26 // the usual rates, and no update in progress
#define STATUS_B_24_HOURS 0x02
#define STATUS_D_BATTERY_GOOD 0x80

uint8_t cmos_index;

// Makes the C library read its time zone file now, because the sandbox will not allow it later.
void cmos_initialize(void)
{
	time_t now = 0;
	struct tm utc;
	gmtime_r(&now, &utc);
}

static uint8_t to_bcd(int value)
{
	return (value / 10) << 4 | value % 10;
}

uint8_t cmos_read(void)
{
	time_t now = time(NULL);
	struct tm utc;
	gmtime_r(&now, &utc);
	switch (cmos_index) {
	case 0x00:
		return to_bcd(utc.tm_sec);
	case 0x02:
		return to_bcd(utc.tm_min);
	case 0x04:
		return to_bcd(utc.tm_hour);
	case 0x06:
		return to_bcd(utc.tm_wday + 1);
	case 0x07:
		return to_bcd(utc.tm_mday);
	case 0x08:
		return to_bcd(utc.tm_mon + 1);
	case 0x09:
		return to_bcd(utc.tm_year % 100);
	case 0x32:
		return to_bcd(19 + utc.tm_year / 100);
	case STATUS_A:
		return STATUS_A_DIVIDER;
	case STATUS_B:
		return STATUS_B_24_HOURS;
	case STATUS_D:
		return STATUS_D_BATTERY_GOOD;
	}
	return 0;
}
