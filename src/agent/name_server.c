// SPDX-License-Identifier: GPL-2.0-only
// Answers programs in the VM that look up names, with addresses that we make up.
//
// This is a small part of DNS: one question per packet, and only IPv4 addresses as answers. Names
// that the host does not allow do not exist. Nothing is looked up for real until a program
// connects.
#include "name_server.h"
#include "nolibc.h"

#include <linux/in.h>

#include "protocol.h"
#include "relay.h"

#define FIRST_ADDRESS 0xc6130000u // 198.19.0.0, in a range that is never used on the internet
#define MAX_NAMES 1024            // then the oldest is forgotten

#define HEADER_SIZE 12
#define ANSWER_SIZE 16
#define MAX_PACKET 512
#define TYPE_ADDRESS 1
#define NO_SUCH_NAME 3
#define SECONDS_TO_KEEP 1 // because we may forget names

// Shared by all processes that serve the host.
struct names {
	unsigned int next;
	char list[MAX_NAMES][NAME_MAX_BYTES + 1];
};
static struct names *names;

int prepare_names(void)
{
	names = mmap(0, sizeof(*names), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	return names == MAP_FAILED ? -1 : 0;
}

static unsigned int address_for(const char *name)
{
	unsigned int place = 0;
	while (place < MAX_NAMES && strcmp(names->list[place], name))
		place++;
	if (place == MAX_NAMES) {
		place = names->next++ % MAX_NAMES;
		strlcpy(names->list[place], name, sizeof(names->list[place]));
	}
	return FIRST_ADDRESS + place;
}

void find_name(unsigned int address, char *name)
{
	unsigned int place = address - FIRST_ADDRESS;
	if (place < MAX_NAMES && names->list[place][0])
		strlcpy(name, names->list[place], NAME_MAX_BYTES + 1);
	else
		snprintf(name, NAME_MAX_BYTES + 1, "%u.%u.%u.%u", address >> 24,
			 address >> 16 & 255, address >> 8 & 255, address & 255);
}

// The name is a list of parts, each with its length in front, and ends with an empty one. Returns
// where it ends in the packet, or 0 if it is malformed.
static int read_name(const unsigned char *packet, int length, char *name)
{
	int position = HEADER_SIZE, used = 0;
	while (position < length && packet[position]) {
		int part = packet[position++];
		if (part > 63 || position + part > length || used + part + 1 > NAME_MAX_BYTES)
			return 0;
		if (used)
			name[used++] = '.';
		for (int i = 0; i < part; i++) {
			char next = packet[position++];
			name[used++] = next >= 'A' && next <= 'Z' ? next - 'A' + 'a' : next;
		}
	}
	name[used] = 0;
	return position < length ? position + 1 : 0;
}

// Names without a dot are never on the internet. Nor are those that end with a number: programs try
// them because Linux names the VM after its address, and so takes "0.2.15" for its domain.
static int may_exist(const char *name)
{
	const char *end = strrchr(name, '.');
	return end && !(end[1] >= '0' && end[1] <= '9');
}

// Returns 1 or 0, or -1 if the host is gone.
static int is_allowed(int host, const char *name)
{
	unsigned char length = strlen(name), answer;
	if (!may_exist(name))
		return 0;
	if (!write_all(host, &length, 1) || !write_all(host, name, length) ||
	    !read_exactly(host, &answer, 1))
		return -1;
	return answer == 1;
}

static int append_answer(unsigned char *packet, int length, unsigned int address)
{
	const unsigned char answer[ANSWER_SIZE] = {
	    0xc0,
	    HEADER_SIZE, // the name is the one that the question has
	    0,
	    TYPE_ADDRESS,
	    0,
	    1,
	    0,
	    0,
	    0,
	    SECONDS_TO_KEEP,
	    0,
	    4,
	    address >> 24,
	    address >> 16,
	    address >> 8,
	    address,
	};
	memcpy(packet + length, answer, sizeof(answer));
	return length + sizeof(answer);
}

// Turns the question into an answer. Returns its length, 0 to ignore the packet, or -1 if the host
// is gone. There has to be room for ANSWER_SIZE more.
static int answer_query(int host, unsigned char *packet, int length)
{
	char name[NAME_MAX_BYTES + 1];
	int is_query =
	    length > HEADER_SIZE && !(packet[2] & 0xf8) && packet[4] == 0 && packet[5] == 1;
	int end = is_query ? read_name(packet, length, name) : 0;
	if (!end || end + 4 > length)
		return 0;
	int type = packet[end] << 8 | packet[end + 1];
	int allowed = is_allowed(host, name);
	if (allowed < 0)
		return -1;
	int has_answer = allowed && type == TYPE_ADDRESS;
	packet[2] = 0x80 | (packet[2] & 1); // this is an answer
	packet[3] = 0x80 | (allowed ? 0 : NO_SUCH_NAME);
	packet[7] = has_answer;
	packet[6] = packet[8] = packet[9] = packet[10] = packet[11] = 0;
	return has_answer ? append_answer(packet, end + 4, address_for(name)) : end + 4;
}

void answer_queries(int socket, int host)
{
	static unsigned char packet[MAX_PACKET + ANSWER_SIZE];
	struct pollfd waiting[] = {{socket, POLLIN, 0}, {host, POLLIN, 0}};
	for (;;) {
		struct sockaddr_in program;
		unsigned int size = sizeof(program);
		poll(waiting, 2, -1);
		if (waiting[1].revents)
			return;
		int length = syscall(__NR_recvfrom, socket, packet, MAX_PACKET, 0, &program, &size);
		if (length <= 0)
			continue;
		length = answer_query(host, packet, length);
		if (length < 0)
			return;
		if (length)
			syscall(__NR_sendto, socket, packet, length, 0, &program, size);
	}
}
