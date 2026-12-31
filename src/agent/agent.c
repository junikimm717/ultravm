// SPDX-License-Identifier: GPL-2.0-only
// fvm-agent: runs commands inside the VM for fvm on the host. protocol.h describes how they talk.
//
// It is statically linked and uses the kernel's nolibc instead of a C library, so that it works in
// any Linux image. It runs as process 1, which signals without a handler (such as SIGPIPE) do not
// kill.
#include "nolibc.h"

#include <linux/eventpoll.h>

#include "conversation.h"
#include "direct.h"
#include "disk.h"
#include "multiplexer.h"
#include "process.h"
#include "shut_down.h"

// The connection to the host: a virtio serial port. The hypervisor passes on one client at a time.
static int port = -1;
static int port_changes; // an epoll instance that watches the port

// The number in the name depends on how many serial devices the VM has.
static int open_port(void)
{
	static char name[] = "/dev/vport0p1";
	static char *const digit = name + sizeof("/dev/vport") - 1;
	static int found;

	if (found)
		return open(name, O_RDWR | O_NONBLOCK, 0);
	for (*digit = '0'; *digit <= '9'; (*digit)++) {
		int fd = open(name, O_RDWR | O_NONBLOCK, 0);
		if (fd >= 0) {
			found = 1;
			return fd;
		}
	}
	return -1;
}

// Gets ready for a new client. Returns 0 if there is no port.
//
// This has to close and reopen the port after every client that has sent something. The hypervisor
// lets the next client in only once it sees that. Without it, we could miss that the client has
// changed, and take the first bytes of the new one for the rest of what the old one was sending.
// The hypervisor decides by the same rule (has the client sent anything?) whether to wait for us,
// so client_has_spoken() must not mean anything else.
static int accept_next_client(void)
{
	close_fd(&port);
	port = open_port();
	start_conversation(port);
	if (port < 0)
		return 0;
	// Edge-triggered: a port without a client reports a hangup all the time, and we would never
	// sleep. We only want to hear about changes.
	struct epoll_event event = {.events = EPOLLIN | EPOLLHUP | EPOLLET};
	syscall(__NR_epoll_ctl, port_changes, EPOLL_CTL_ADD, port, &event);
	return 1;
}

static void wait_for_change(void)
{
	struct epoll_event event;
	syscall(__NR_epoll_wait, port_changes, &event, 1, -1);
}

static void __attribute__((noreturn)) serve_clients(void)
{
	for (;;) {
		if (!continue_conversation() && client_has_spoken())
			accept_next_client();
		else
			wait_for_change();
	}
}

// Has the hypervisor save the VM as it is now. Every VM started from that snapshot continues with
// the return from this function. The file says what happens to this one: "snapshot" ends it, and
// with "fork" it goes on.
static int save_vm(const char *file)
{
	int control = open(file, O_WRONLY, 0);
	if (control < 0)
		return 0;
	int written = write(control, "1", 1) == 1;
	int reason = errno;
	close(control);
	errno = reason;
	return written;
}

int main(int argc, char **argv)
{
	if (argc > 2 && !strcmp(argv[1], "multiplex"))
		return multiplex(argv + 2);
	if (argc == 2 && !strcmp(argv[1], "send-disk"))
		return send_disk();
	if (argc == 2 && !strcmp(argv[1], "prepare-disk"))
		return prepare_disk();
	if (argc == 2 && !strcmp(argv[1], "shut-down"))
		return shut_down();
	if (argc == 2 && !strcmp(argv[1], "fork"))
		return !save_vm("/sys/kernel/fastvm/fork");
	start_direct_service(); // before the snapshot, so that every VM has it from the start
	port_changes = syscall(__NR_epoll_create1, 0);
	if (!accept_next_client()) {
		dprintf(2, "fvm-agent: no channel to the host; start the VM with -x\n");
		return 1;
	}
	if (argc > 1 && !strcmp(argv[1], "snapshot") && !save_vm("/sys/kernel/fastvm/snapshot")) {
		dprintf(2, "fvm-agent: taking the snapshot failed: error %d\n", errno);
		return 1;
	}
	serve_clients();
}
