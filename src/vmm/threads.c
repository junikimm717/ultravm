// SPDX-License-Identifier: GPL-2.0-only
// Starts all helper threads together, so that it is known when the sandbox can be completed. Until
// then, they load memory.
#include "threads.h"
#include "util.h"
#include "virtio.h"
#include "vm.h"
#include "working_set.h"

// One per vCPU and device, plus the profiler, the terminal and the training run
#define MAX_THREADS (MAX_VCPUS + MAX_DEVICES + 3)

struct thread_start {
	void *(*function)(void *);
	void *argument;
	pthread_t *handle;
};

static struct {
	struct thread_start list[MAX_THREADS];
	int count;
	pthread_barrier_t vm_complete;
	pthread_barrier_t all_running;
	pthread_barrier_t released;
} threads;

void threads_add(void *(*function)(void *), void *argument, pthread_t *handle)
{
	if (threads.count == MAX_THREADS)
		die("too many threads");
	threads.list[threads.count++] = (struct thread_start){function, argument, handle};
}

// A starting thread makes system calls of its own (rseq, robust list, signal mask), which the
// sandbox does not allow. So every thread checks in here, and the filter is only installed once all
// of them have. Then it waits again: the vCPUs of a clone continue in the middle of guest code,
// which must not run before the sandbox is complete.
static void *run_thread(void *argument)
{
	struct thread_start *start = argument;
	working_set_copy();
	pthread_barrier_wait(&threads.vm_complete);
	working_set_map();
	pthread_barrier_wait(&threads.all_running);
	pthread_barrier_wait(&threads.released);
	return start->function(start->argument);
}

void threads_start_all(void)
{
	pthread_barrier_init(&threads.vm_complete, NULL, threads.count + 1);
	pthread_barrier_init(&threads.all_running, NULL, threads.count + 1);
	pthread_barrier_init(&threads.released, NULL, threads.count + 1);
	for (int i = 0; i < threads.count; i++) {
		pthread_t unused;
		struct thread_start *start = &threads.list[i];
		if (pthread_create(start->handle ? start->handle : &unused, NULL, run_thread,
				   start))
			die("cannot create a thread");
	}
}

void threads_load_memory(void)
{
	working_set_copy();
	pthread_barrier_wait(&threads.vm_complete);
	working_set_map();
	pthread_barrier_wait(&threads.all_running);
}

void threads_release(void)
{
	pthread_barrier_wait(&threads.released);
}
