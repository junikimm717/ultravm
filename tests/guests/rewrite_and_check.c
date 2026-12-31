// SPDX-License-Identifier: GPL-2.0-only
// Rewrites memory and a file all the time, and checks everything before it overwrites it. If a copy
// of a running VM misses a single page, this program notices.
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
static volatile uint64_t steps[8];
static volatile int bad;
static void fail(const char *w, uint64_t a, uint64_t b, uint64_t c)
{
	bad = 1;
	FILE *f = fopen("/dev/shm/bad", "a");
	fprintf(f, "%s: %lx %lx %lx\n", w, a, b, c);
	fclose(f);
}
static void fill(uint64_t *p, uint64_t v)
{
	for (int i = 0; i < 512; i++)
		p[i] = v * 0x9e3779b97f4a7c15ull + i;
}
static int is(uint64_t *p, uint64_t v)
{
	for (int i = 0; i < 512; i++)
		if (p[i] != v * 0x9e3779b97f4a7c15ull + i)
			return 0;
	return 1;
}
static void *memory(void *a)
{ // every page has the number of its last write. Order: jumping, so that chunks are partly dirty
	long id = (long)a;
	uint64_t N = id ? 4096 * 4 : 1024;
	uint64_t *m = mmap(0, N * 4096, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	for (uint64_t n = 0;; n++) {
		uint64_t pg = n % N * 1237 % N;
		uint64_t *p = m + pg * 512;
		if (n >= N ? !is(p, n - N) : p[7] != 0)
			fail(id ? "memory" : "small memory", n, p[0], pg);
		fill(p, n);
		steps[id] = n;
		if (id)
			for (volatile int k = 0; k < 300; k++)
				;
	}
}
static void *churn(void *a)
{
	long id = (long)a;
	for (uint64_t n = 0;; n++) {
		size_t s = (1 + n % 9) * 300 << 12;
		uint64_t *m = mmap(0, s, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		for (size_t i = 0; i < s / 4096; i++) {
			if (m[i * 512 + 9])
				fail("new memory is not zero", n, i, m[i * 512 + 9]);
			fill(m + i * 512, n + i);
		}
		usleep(1000);
		for (size_t i = 0; i < s / 4096; i++)
			if (!is(m + i * 512, n + i))
				fail("allocated memory", n, i, m[i * 512]);
		munmap(m, s);
		steps[id] = n;
	}
}
static void *disk(void *a)
{
	long id = (long)a;
	uint64_t N = 512;
	int f = open("/root/churn", O_RDWR | O_CREAT | O_DIRECT, 0600);
	uint64_t *b;
	if (posix_memalign((void **)&b, 4096, 4096 * 8))
		abort();
	for (uint64_t n = 0;; n++) {
		uint64_t s = n % N * 37 % N;
		if (n >= N) {
			memset(b, 0, 4096 * 8);
			if (pread(f, b, 4096 * 8, s * 4096 * 8) != 4096 * 8)
				fail("read", n, s, 0);
			for (int i = 0; i < 8; i++)
				if (!is(b + i * 512, n - N + i))
					fail("disk", n, s, b[i * 512]);
		}
		for (int i = 0; i < 8; i++)
			fill(b + i * 512, n + i);
		if (pwrite(f, b, 4096 * 8, s * 4096 * 8) != 4096 * 8)
			fail("write", n, s, 0);
		steps[id] = n;
	}
}
// Only the disk writes to these buffers. Each is checked just before it is used again.
static void *reader(void *a)
{
	long id = (long)a;
	uint64_t N = 509, R = 2048;
	int f = open("/root/static", O_RDWR | O_CREAT | O_DIRECT, 0600);
	uint64_t *b;
	if (posix_memalign((void **)&b, 2 << 20, R * 32768))
		abort();
	for (uint64_t s = 0; s < N; s++) {
		for (int i = 0; i < 8; i++)
			fill(b + i * 512, s * 8 + i);
		if (pwrite(f, b, 32768, s * 32768) != 32768)
			fail("write", s, 0, 0);
	}
	for (uint64_t n = 0;; n++) {
		uint64_t *p = b + n % R * 4096;
		if (n >= R)
			for (int i = 0; i < 8; i++)
				if (!is(p + i * 512, (n - R) % N * 8 + i))
					fail("read earlier", n, i, p[i * 512]);
		if (pread(f, p, 32768, n % N * 32768) != 32768)
			fail("read", n, 0, 0);
		steps[id] = n;
		usleep(20);
	}
}
int main()
{
	pthread_t t;
	pthread_create(&t, 0, memory, (void *)0);
	pthread_create(&t, 0, memory, (void *)1);
	pthread_create(&t, 0, churn, (void *)2);
	pthread_create(&t, 0, disk, (void *)3);
	pthread_create(&t, 0, reader, (void *)4);
	for (;;) {
		FILE *f = fopen("/dev/shm/steps.new", "w");
		fprintf(f, "%d %lu %lu %lu %lu %lu\n", bad, steps[0], steps[1], steps[2], steps[3],
			steps[4]);
		fclose(f);
		rename("/dev/shm/steps.new", "/dev/shm/steps");
		usleep(20000);
	}
}
