// SPDX-License-Identifier: GPL-2.0-only
// Takes everything away from this process that it does not need to run the VM.
//
// The guest might attack KVM itself, or find a bug in this process. In the second case, it gets a
// process that holds only the file descriptors of its own devices, sees no files, network or other
// processes, and cannot get any new ones.
//
// The sandbox is entered after everything has been opened, and in two steps: user namespaces need a
// process with a single thread, while the system call filter has to cover all threads. The VM is
// created in between, which needs calls that the filter forbids. If a step fails, the VM does not
// start.
#pragma once

enum sandbox_mode {
	SANDBOX_ON,
	SANDBOX_NO_USER_NAMESPACE, // for hosts that forbid them
	SANDBOX_OFF,
};

// The first step, before there are other threads.
void sandbox_enter(enum sandbox_mode mode);

// The second step, once all threads exist, and before any of them runs guest code.
void sandbox_filter_syscalls(enum sandbox_mode mode);
