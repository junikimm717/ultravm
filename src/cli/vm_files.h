// SPDX-License-Identifier: GPL-2.0-only
// The files that belong to running VMs, in a private directory. vm_files.c lists them.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <sys/un.h>

const char *runtime_directory(void);

// While somebody holds this, nobody else starts or stops a VM. Ends when the result is closed, also
// by the end of the process.
int lock_runtime_directory(void);

// Exits with a message if this cannot be the name of a VM.
void check_vm_name(const char *name);

struct sockaddr_un vm_socket_address(const char *name, const char *extension);
void vm_file_path(char *path, size_t size, const char *name, const char *extension);
void write_vm_file(const char *name, const char *extension, const char *text);

// The first line. Returns false if there is none.
bool read_vm_file(char *text, size_t size, const char *name, const char *extension);

// Deletes them all.
void forget_vm(const char *name);
