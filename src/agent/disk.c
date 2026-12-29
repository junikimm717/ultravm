// SPDX-License-Identifier: GPL-2.0-only
// Putting our files on the disk before it is used, and sending it to the host.
#include "disk.h"
#include "nolibc.h"

#include <linux/fs.h>

#include "disk_format.h"

#define DISK "/dev/vda"
#define MOUNT_POINT "/disk"
#define BLOCKS_AT_ONCE 16

static unsigned char buffer[BLOCKS_AT_ONCE * DISK_BLOCK_SIZE] __attribute__((aligned(4096)));

static int write_all(int fd, const void *data, unsigned long length)
{
	const unsigned char *next = data;
	while (length) {
		ssize_t written = write(fd, next, length);
		if (written <= 0)
			return 0;
		next += written;
		length -= written;
	}
	return 1;
}

// Renames at the end, so that a full disk does not leave half a file.
static int install(const char *source, const char *temporary, const char *target)
{
	int from = open(source, O_RDONLY, 0);
	int to = open(temporary, O_WRONLY | O_CREAT | O_TRUNC, 0755);
	int is_complete = from >= 0 && to >= 0;
	ssize_t length;
	while (is_complete && (length = read(from, buffer, sizeof(buffer))) != 0)
		is_complete = length > 0 && write_all(to, buffer, length);
	is_complete = is_complete && syscall(__NR_fsync, to) == 0;
	close(from);
	close(to);
	return is_complete && syscall(__NR_rename, temporary, target) == 0;
}

// On a full disk, the old version has to make room for the new one. Then a failure in the middle
// does leave it without either, but whoever has filled their disk could not get at it otherwise.
static int install_even_if_full(const char *source, const char *temporary, const char *target)
{
	if (install(source, temporary, target))
		return 1;
	unlink(temporary);
	unlink(target);
	return install(source, temporary, target);
}

int prepare_disk(void)
{
	mkdir("/dev", 0755);
	mkdir(MOUNT_POINT, 0755);
	if (mount("dev", "/dev", "devtmpfs", 0, 0) || mount(DISK, MOUNT_POINT, "ext4", 0, 0)) {
		dprintf(2, "fvm-agent: cannot use the disk: error %d\n", errno);
		return 1;
	}
	if (!install_even_if_full("/init", MOUNT_POINT "/fastvm/agent.new",
				  MOUNT_POINT "/fastvm/agent") ||
	    !install_even_if_full("/start", MOUNT_POINT "/fastvm/init.new",
				  MOUNT_POINT "/fastvm/init")) {
		dprintf(2, "fvm-agent: cannot write to the disk: error %d\n", errno);
		return 1;
	}
	mkdir(MOUNT_POINT "/dev", 0755);
	if (mount("/dev", MOUNT_POINT "/dev", 0, MS_MOVE, 0) || chdir(MOUNT_POINT) ||
	    mount(".", "/", 0, MS_MOVE, 0) || chroot(".") || chdir("/")) {
		dprintf(2, "fvm-agent: cannot change to the disk: error %d\n", errno);
		return 1;
	}
	char *arguments[] = {"/fastvm/init", 0};
	execve(arguments[0], arguments, environ);
	dprintf(2, "fvm-agent: cannot run %s: error %d\n", arguments[0], errno);
	return 1;
}

// Nobody can write to the disk from here until the result is closed, also by our end. If we get
// killed, somebody else has to end that, or the VM would be stuck forever: a process that notices
// when its end of a pipe is the last one.
static int pause_writing(void)
{
	int ends[2];
	int root = open("/", O_RDONLY, 0);
	if (root < 0 || pipe(ends) || ioctl(root, FIFREEZE, 0))
		return -1;
	int pid = fork();
	if (pid == 0) {
		char unused;
		setsid();
		close(ends[1]);
		read(ends[0], &unused, 1);
		ioctl(root, FITHAW, 0);
		_exit(0);
	}
	if (pid < 0)
		ioctl(root, FITHAW, 0);
	close(ends[0]);
	close(root);
	return pid < 0 ? -1 : ends[1];
}

static int is_zero(const unsigned char *block)
{
	const unsigned long *words = (const unsigned long *)block;
	for (unsigned int i = 0; i < DISK_BLOCK_SIZE / sizeof(*words); i++) {
		if (words[i])
			return 0;
	}
	return 1;
}

static int send_blocks(int disk)
{
	unsigned long long number = 0;
	ssize_t length;
	while ((length = read(disk, buffer, sizeof(buffer))) > 0) {
		memset(buffer + length, 0, sizeof(buffer) - length);
		for (ssize_t start = 0; start < length; start += DISK_BLOCK_SIZE, number++) {
			if (is_zero(buffer + start))
				continue;
			if (!write_all(1, &number, sizeof(number)) ||
			    !write_all(1, buffer + start, DISK_BLOCK_SIZE))
				return 0;
		}
	}
	const unsigned long long end = DISK_END;
	return length == 0 && write_all(1, &end, sizeof(end));
}

int send_disk(void)
{
	// O_DIRECT: what the file system has written is on the disk, but not in the cache for it
	int disk = open(DISK, O_RDONLY | O_DIRECT, 0);
	unsigned long long size = lseek(disk, 0, SEEK_END);
	int pause = pause_writing();
	if (disk < 0 || pause < 0 || lseek(disk, 0, SEEK_SET) != 0) {
		dprintf(2, "fvm-agent: cannot read the disk: error %d\n", errno);
		return 1;
	}
	int is_complete = write_all(1, &size, sizeof(size)) && send_blocks(disk);
	close(pause);
	return !is_complete;
}
