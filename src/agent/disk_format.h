// SPDX-License-Identifier: GPL-2.0-only
// How the agent sends a whole disk. src/cli/image_save.py reads it.
//
// First the size of the disk in bytes. Then, for each block that is not all zero, its number and
// its content. The numbers only go up. At the end comes DISK_END in place of a number. All numbers
// have 8 bytes, little endian.
#pragma once

#define DISK_BLOCK_SIZE 65536
#define DISK_END 0xffffffffffffffffull
