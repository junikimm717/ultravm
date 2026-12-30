// SPDX-License-Identifier: GPL-2.0-only
// Lets VMs share a snapshot in huge pages.
#pragma once

// Merge the pages in which Linux keeps this file in memory into huge ones, where the file system
// can do that. After a restart of the computer, fastvm asks for huge pages when it reads the file
// again.
void merge_cached_pages(const char *path);
