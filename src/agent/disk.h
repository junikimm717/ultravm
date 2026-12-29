// SPDX-License-Identifier: GPL-2.0-only
// Work on the VM's own disk. It happens in here because the disk may have been manipulated: a bug
// in the code for file systems then only harms the VM, and not the host.
#pragma once

// As the first program of an initramfs: puts this program and the start script, which it finds in
// there, on the disk, and continues with the start script. Returns only on failure.
int prepare_disk(void);

// Writes the disk to stdout, for "fvm save". disk_format.h says how. Returns an exit status.
int send_disk(void);
