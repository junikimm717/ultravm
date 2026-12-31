// SPDX-License-Identifier: GPL-2.0-only
// Rewrites memory and files all the time, and checks everything before it is overwritten. If a copy
// of a running VM misses a single page, or gets an old one, this program notices.
//
// Five processes do that in different ways. The file /dev/shm/steps says how far each one is, and
// /dev/shm/problem what was wrong. The numbers are different in every page and every time.
#include <linux/fcntl.h>
#include <linux/mman.h>

#define PAGE 4096
#define NUMBERS 512 // in a page
#define SHARED (MAP_SHARED | MAP_ANONYMOUS)
#define OWN (MAP_PRIVATE | MAP_ANONYMOUS)
#define BLOCK_PAGES 8
#define BLOCK (BLOCK_PAGES * PAGE)
#define FILE_BLOCKS 509ul
#define TASK_COUNT 5
#define CLEARED ~0ul

static volatile unsigned long *steps; // of each task

static void report_problem(const char *what, unsigned long step, unsigned long found)
{
	int fd = open("/dev/shm/problem", O_WRONLY | O_CREAT | O_APPEND, 0600);
	dprintf(fd, "%s, step %lu, found %lx\n", what, step, found);
	close(fd);
	exit(1);
}

static void *map(unsigned long size, int kind)
{
	void *memory = mmap(0, size, PROT_READ | PROT_WRITE, kind, -1, 0);
	if (memory == MAP_FAILED)
		report_problem("not enough memory", size, errno);
	return memory;
}

static void fill(unsigned long *page, unsigned long value)
{
	for (int i = 0; i < NUMBERS; i++)
		page[i] = value == CLEARED ? 0 : value * 0x9e3779b97f4a7c15ul + i;
}

static void check(const unsigned long *page, unsigned long value, const char *what)
{
	for (int i = 0; i < NUMBERS; i++)
		if (page[i] != (value == CLEARED ? 0 : value * 0x9e3779b97f4a7c15ul + i))
			report_problem(what, value, page[i]);
}

// Every second time, the page is cleared instead. A copy must not have what was there before.
static unsigned long value_for(unsigned long step, unsigned long page_count)
{
	return step / page_count % 2 ? CLEARED : step;
}

// Jumps, so that each 2 MB of memory have pages that have changed and others that have not.
static void rewrite_memory(int task, unsigned long page_count, const char *what)
{
	unsigned long *memory = map(page_count * PAGE, OWN);
	for (unsigned long step = 0;; step++) {
		unsigned long *page = memory + step * 1237 % page_count * NUMBERS;
		if (step >= page_count)
			check(page, value_for(step - page_count, page_count), what);
		fill(page, value_for(step, page_count));
		steps[task] = step;
	}
}

// Takes memory from Linux and gives it back. New memory has to be zero.
static void replace_memory(int task)
{
	for (unsigned long step = 0;; step++) {
		unsigned long page_count = (1 + step % 9) * 300;
		unsigned long *memory = map(page_count * PAGE, OWN);
		for (unsigned long i = 0; i < page_count; i++) {
			if (memory[i * NUMBERS + 9])
				report_problem("new memory", step, memory[i * NUMBERS + 9]);
			fill(memory + i * NUMBERS, step + i);
		}
		msleep(1);
		for (unsigned long i = 0; i < page_count; i++)
			check(memory + i * NUMBERS, step + i, "allocated memory");
		munmap(memory, page_count * PAGE);
		steps[task] = step;
	}
}

static void write_block(int fd, unsigned long *buffer, unsigned long block, unsigned long value)
{
	for (int i = 0; i < BLOCK_PAGES; i++)
		fill(buffer + i * NUMBERS, value + i);
	if (syscall(__NR_pwrite64, fd, buffer, BLOCK, block * BLOCK) != BLOCK)
		report_problem("writing to a file", block, errno);
}

static void read_block(int fd, unsigned long *buffer, unsigned long block)
{
	if (syscall(__NR_pread64, fd, buffer, BLOCK, block * BLOCK) != BLOCK)
		report_problem("reading from a file", block, errno);
}

static void check_block(const unsigned long *buffer, unsigned long value, const char *what)
{
	for (int i = 0; i < BLOCK_PAGES; i++)
		check(buffer + i * NUMBERS, value + i, what);
}

static void rewrite_file(int task)
{
	unsigned long *buffer = map(BLOCK, OWN);
	int fd = open("/root/rewritten", O_RDWR | O_CREAT | O_DIRECT, 0600);
	for (unsigned long step = 0;; step++) {
		unsigned long block = step * 37 % FILE_BLOCKS;
		if (step >= FILE_BLOCKS) {
			memset(buffer, 0, BLOCK);
			read_block(fd, buffer, block);
			check_block(buffer, step - FILE_BLOCKS, "a file");
		}
		write_block(fd, buffer, block, step);
		steps[task] = step;
	}
}

// Only the disk writes to these buffers, and never the processor. Each one is checked right before
// it is used again.
static void read_file(int task)
{
	const unsigned long buffer_count = 1024;
	unsigned long *buffers = map(buffer_count * BLOCK, OWN), *spare = map(BLOCK, OWN);
	int fd = open("/root/unchanged", O_RDWR | O_CREAT | O_DIRECT, 0600);
	for (unsigned long block = 0; block < FILE_BLOCKS; block++)
		write_block(fd, spare, block, block);
	for (unsigned long step = 0;; step++) {
		unsigned long *buffer = buffers + step % buffer_count * BLOCK_PAGES * NUMBERS;
		if (step >= buffer_count)
			check_block(buffer, (step - buffer_count) % FILE_BLOCKS, "what was read");
		read_block(fd, buffer, step % FILE_BLOCKS);
		steps[task] = step;
	}
}

static void run_task(int task)
{
	switch (task) {
	case 0:
		rewrite_memory(task, 1024, "a little memory");
		break;
	case 1:
		rewrite_memory(task, 16384, "memory");
		break;
	case 2:
		replace_memory(task);
		break;
	case 3:
		rewrite_file(task);
		break;
	case 4:
		read_file(task);
		break;
	}
}

int main(void)
{
	steps = map(PAGE, SHARED);
	for (int task = 0; task < TASK_COUNT; task++)
		if (fork() == 0)
			run_task(task);
	for (;;) {
		int fd = open("/dev/shm/steps.new", O_WRONLY | O_CREAT | O_TRUNC, 0600);
		for (int task = 0; task < TASK_COUNT; task++)
			dprintf(fd, "%lu\n", steps[task]);
		close(fd);
		syscall(__NR_rename, "/dev/shm/steps.new", "/dev/shm/steps");
		msleep(20);
	}
}
