// SPDX-License-Identifier: GPL-2.0-only
// Tells the guest which CPUs and interrupts exist, in the format of the Intel MultiProcessor
// Specification. It is much older than ACPI, but also much simpler, and Linux can parse it quickly.
#include "mptable.h"
#include "guest_memory.h"
#include "vm.h"

#include <stdint.h>
#include <string.h>

#define LOCAL_APIC_ADDRESS 0xfee00000
#define IO_APIC_ADDRESS 0xfec00000
#define APIC_VERSION_LOCAL 0x14
#define APIC_VERSION_IO 0x11
#define ISA_IRQ_COUNT 16
#define ALL_APICS 0xff

// Text of a fixed length, padded with spaces and without a terminating zero
#define TEXT(name, size) char name[size] __attribute__((nonstring))

enum { ENTRY_PROCESSOR, ENTRY_BUS, ENTRY_IO_APIC, ENTRY_IO_INTERRUPT, ENTRY_LOCAL_INTERRUPT };
enum { INTERRUPT_NORMAL, INTERRUPT_NMI, INTERRUPT_SMI, INTERRUPT_EXTERNAL };
enum { PROCESSOR_ENABLED = 1, PROCESSOR_IS_FIRST = 2 };

struct floating_pointer {
	TEXT(signature, 4);
	uint32_t table_address;
	uint8_t length; // in units of 16 bytes
	uint8_t revision;
	uint8_t checksum;
	uint8_t features[5];
};

struct table_header {
	TEXT(signature, 4);
	uint16_t length;
	uint8_t revision;
	uint8_t checksum;
	TEXT(oem, 8);
	TEXT(product, 12);
	uint32_t oem_table;
	uint16_t oem_table_size;
	uint16_t entry_count;
	uint32_t local_apic_address;
	uint32_t reserved;
};

struct processor_entry {
	uint8_t type, apic_id, apic_version, flags;
	uint32_t signature, features;
	uint32_t reserved[2];
};

struct bus_entry {
	uint8_t type, id;
	TEXT(name, 6);
};

struct io_apic_entry {
	uint8_t type, id, version, flags;
	uint32_t address;
};

struct interrupt_entry {
	uint8_t type, interrupt_type;
	uint16_t flags;
	uint8_t source_bus, source_irq, target_apic, target_pin;
};

struct writer {
	struct table_header *header;
	uint8_t *end;
};

static uint8_t checksum(const void *data, size_t length)
{
	const uint8_t *bytes = data;
	uint8_t sum = 0;
	while (length--)
		sum += *bytes++;
	return -sum;
}

static void add_entry(struct writer *writer, const void *entry, size_t size)
{
	memcpy(writer->end, entry, size);
	writer->end += size;
	writer->header->entry_count++;
}

static void add_processors(struct writer *writer)
{
	for (int id = 0; id < vm.vcpu_count; id++) {
		struct processor_entry processor = {
		    .type = ENTRY_PROCESSOR,
		    .apic_id = id,
		    .apic_version = APIC_VERSION_LOCAL,
		    .flags = PROCESSOR_ENABLED | (id == 0 ? PROCESSOR_IS_FIRST : 0),
		    .signature = 0x600, // family 6
		    .features = 0x201,  // has an FPU and an APIC
		};
		add_entry(writer, &processor, sizeof(processor));
	}
}

static void add_interrupts(struct writer *writer)
{
	int io_apic_id = vm.vcpu_count; // the first ID that is not a CPU
	struct bus_entry bus = {.type = ENTRY_BUS, .name = "ISA   "};
	add_entry(writer, &bus, sizeof(bus));
	struct io_apic_entry io_apic = {ENTRY_IO_APIC, io_apic_id, APIC_VERSION_IO, 1,
					IO_APIC_ADDRESS};
	add_entry(writer, &io_apic, sizeof(io_apic));
	for (int irq = 0; irq < ISA_IRQ_COUNT; irq++) {
		struct interrupt_entry interrupt = {
		    .type = ENTRY_IO_INTERRUPT,
		    .interrupt_type = INTERRUPT_NORMAL,
		    .source_irq = irq,
		    .target_apic = io_apic_id,
		    .target_pin = irq,
		};
		add_entry(writer, &interrupt, sizeof(interrupt));
	}
	struct interrupt_entry external = {.type = ENTRY_LOCAL_INTERRUPT,
					   .interrupt_type = INTERRUPT_EXTERNAL};
	add_entry(writer, &external, sizeof(external));
	struct interrupt_entry nmi = {.type = ENTRY_LOCAL_INTERRUPT,
				      .interrupt_type = INTERRUPT_NMI,
				      .target_apic = ALL_APICS,
				      .target_pin = 1};
	add_entry(writer, &nmi, sizeof(nmi));
}

void mptable_write(void)
{
	struct floating_pointer *pointer =
	    (struct floating_pointer *)(guest_memory.base + MP_TABLE_ADDRESS);
	struct table_header *header = (struct table_header *)(pointer + 1);
	*header = (struct table_header){
	    .signature = "PCMP",
	    .revision = 4,
	    .oem = "FASTVM  ",
	    .product = "000000000000",
	    .local_apic_address = LOCAL_APIC_ADDRESS,
	};
	struct writer writer = {header, (uint8_t *)(header + 1)};
	add_processors(&writer);
	add_interrupts(&writer);
	header->length = writer.end - (uint8_t *)header;
	header->checksum = checksum(header, header->length);

	*pointer = (struct floating_pointer){
	    .signature = "_MP_",
	    .table_address = MP_TABLE_ADDRESS + sizeof(*pointer),
	    .length = 1,
	    .revision = 4,
	};
	pointer->checksum = checksum(pointer, sizeof(*pointer));
}
