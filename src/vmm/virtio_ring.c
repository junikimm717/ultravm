// SPDX-License-Identifier: GPL-2.0-only
// The rings of virtio devices. They and everything they point to are under the control of the
// guest: descriptors are copied once, and the copy is checked before use.
#include "changes.h"
#include "guest_memory.h"
#include "virtio.h"
#include "vm.h"

#include <linux/virtio_mmio.h>
#include <string.h>

// The available and used rings start with these two fields, then come the entries.
enum { RING_FLAGS, RING_INDEX, RING_ENTRIES };

struct used_entry {
	uint32_t head, written;
};

bool ring_open(struct ring *ring, struct virtqueue *queue)
{
	uint32_t size = queue->size;
	bool is_power_of_two = size && !(size & (size - 1));
	if (!queue->ready || !is_power_of_two)
		return false;
	ring->queue = queue;
	ring->size = size;
	ring->descriptors = guest_pointer(queue->descriptors, 16ull * size);
	ring->available = guest_pointer(queue->available, 6 + 2ull * size);
	ring->used = guest_pointer(queue->used, 6 + 8ull * size);
	if (!ring->descriptors || !ring->available || !ring->used)
		return false;
	changes_note_memory(ring->used, 6 + 8ull * size);
	return true;
}

bool ring_has_chain(const struct ring *ring, uint16_t ahead)
{
	uint16_t position = ring->queue->next + ahead;
	return position != __atomic_load_n(&ring->available[RING_INDEX], __ATOMIC_ACQUIRE);
}

static uint16_t ring_slot(const struct ring *ring, uint16_t ahead)
{
	return (uint16_t)(ring->queue->next + ahead) % ring->size;
}

void ring_read_chain(const struct ring *ring, uint16_t ahead, int max_segments, struct chain *chain)
{
	const uint16_t *entry = &ring->available[RING_ENTRIES + ring_slot(ring, ahead)];
	chain->head = __atomic_load_n(entry, __ATOMIC_RELAXED);
	chain->writable_length = 0;
	chain->count = -1;
	uint16_t index = chain->head % ring->size;
	for (int i = 0; i < max_segments; i++) {
		struct vring_desc descriptor;
		memcpy(&descriptor, &ring->descriptors[index], sizeof(descriptor));
		void *buffer = guest_pointer(descriptor.addr, descriptor.len);
		if (!buffer)
			return;
		chain->segments[i].iov_base = buffer;
		chain->segments[i].iov_len = descriptor.len;
		if (descriptor.flags & VRING_DESC_F_WRITE) {
			chain->writable_length += descriptor.len;
			changes_note_memory(buffer, descriptor.len);
		}
		if (!(descriptor.flags & VRING_DESC_F_NEXT)) {
			chain->count = i + 1;
			return;
		}
		index = descriptor.next % ring->size;
	}
}

void ring_set_used(struct ring *ring, uint16_t ahead, uint16_t head, uint32_t written)
{
	struct used_entry *entries = (struct used_entry *)&ring->used[RING_ENTRIES];
	entries[ring_slot(ring, ahead)] = (struct used_entry){head, written};
}

void ring_publish(struct ring *ring, uint16_t count)
{
	ring->queue->next += count;
	__atomic_store_n(&ring->used[RING_INDEX], ring->queue->next, __ATOMIC_RELEASE);
}

void ring_finish_chain(struct ring *ring, const struct chain *chain, uint32_t written)
{
	ring_set_used(ring, 0, chain->head, written);
	ring_publish(ring, 1);
}

void ring_silence_guest(struct ring *ring, bool silent)
{
	// Fully ordered, so that looking for new chains after ending the silence misses none
	__atomic_store_n(&ring->used[RING_FLAGS], silent ? VRING_USED_F_NO_NOTIFY : 0,
			 __ATOMIC_SEQ_CST);
}

void ring_interrupt_guest(struct ring *ring, struct virtio_device *device)
{
	// The guest must see the used entries before we read whether it wants to be interrupted
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	uint16_t flags = __atomic_load_n(&ring->available[RING_FLAGS], __ATOMIC_RELAXED);
	if (flags & VRING_AVAIL_F_NO_INTERRUPT)
		return;
	atomic_fetch_or(&device->interrupt_status, VIRTIO_MMIO_INT_VRING);
	vm_pulse_irq(device->irq);
}

uint64_t chain_length(const struct chain *chain)
{
	uint64_t length = 0;
	for (int i = 0; i < chain->count; i++)
		length += chain->segments[i].iov_len;
	return length;
}
