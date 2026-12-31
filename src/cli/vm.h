// SPDX-License-Identifier: GPL-2.0-only
// Starting VMs, and finding those that stay running by their names.
#pragma once

#define HOME_IN_VM "/root"

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#include "gatekeeper.h"
#include "origin.h"

struct vm_options {
	const char *network;      // for fastvm -n; NULL: none
	const char *write_budget; // for fastvm -q, in MiB
	double patience;          // seconds to wait if the limits are reached; 0: any time
	bool show_console;        // on our stderr
	const char *record_ms;    // for fastvm -W; NULL: a normal VM
	const char *own_disk;     // the VM writes to this file; NULL: to memory
	const char *disk_limit;   // for fastvm -g: how big that may become, in MiB
	struct allowlist allowed; // servers that the VM may reach without a network
	bool report_blocked;      // also if there are none
};

struct vm {
	pid_t pid;
	int messages; // a pipe with what fastvm has to say, unless it shares our stderr
	struct gatekeeper gatekeeper; // only if there are allowed servers
	int blocked_log;              // of the gatekeeper, or -1
};

// Starts a VM for one client, which ends when that disconnects. Sets *channel to the connection.
// Waits until the limits allow another VM.
struct vm start_private_vm(const struct origin *origin, const struct vm_options *options,
			   int *channel);

// Starts a VM that stays, and that connect_to_vm() can find. Its place is from reserve_places().
struct vm start_named_vm(const struct origin *origin, const struct vm_options *options,
			 const char *name, int place);

// Waits until the limits allow this many VMs that are started like this.
void reserve_places(int *places, int count, const struct origin *origin,
		    const struct vm_options *options);

// Exits with a message if there is a running VM of this name.
void refuse_name_in_use(const char *name);

// Until programs in the VM can reach the allowed servers. Returns false if that did not work.
bool wait_for_servers(const struct vm *vm);

// Opens the list of what was blocked for a running VM. Returns -1 if nothing is allowed for it.
int open_blocked_log(const char *name);

// Prints the VM's messages, until none has come for this many milliseconds.
void show_messages(const struct vm *vm, int patience);

// A connection for run_in_guest(). Several can be used at the same time.
// Returns -1 if there is no running VM of that name.
int connect_to_vm(const char *name);

// The same, but says so and exits if there is none.
int connect_or_die(const char *name);

// The same, but the caller has to say what it wants, see DIRECT_ in protocol.h.
// Returns -1 if there is no running VM of that name.
int connect_directly(const char *name);

// Writes the path of the disk if the VM has its own. Returns whether it does.
bool read_disk_path(char *path, size_t size, const char *name);

// Without any warning for the programs in it.
void stop_vm(const char *name);

// Calls the function for each VM that was started with a name, also if it has ended by itself.
void for_each_vm(void (*function)(const char *name, bool is_running));

// Prints those that are running or have ended, except for ended ones with a disk of their own.
void list_vms(void);
