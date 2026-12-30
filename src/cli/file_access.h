// SPDX-License-Identifier: GPL-2.0-only
// Giving up access to the user's files.
#pragma once

// From here on, this process can only open what is needed to look up names, and only for reading.
// It cannot start programs. Exits if that fails, unless this Linux has no Landlock.
void give_up_files(void);
