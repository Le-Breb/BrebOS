#include "GDT.h"

tss_entry_t tss;

gdt_entry_t GDT::gdt[GDT_ENTRIES];

gdt_descriptor_t GDT::gdt_descriptor;

extern "C" void load_gdt_asm_(struct gdt_descriptor* gdt);

extern "C" void load_tss_asm_();

void GDT::set_entry(uint num, uint base, uint limit, char access, char granularity)
{
	gdt[num].base_low = (base & 0xFFFF); // NOLINT(*-narrowing-conversions)
	gdt[num].base_middle = (base >> 16) & 0xFF; // NOLINT(*-narrowing-conversions)
	gdt[num].base_high = (base >> 24) & 0xFF; // NOLINT(*-narrowing-conversions)

	gdt[num].limit_low = limit & 0xFFFF; // NOLINT(*-narrowing-conversions)
	gdt[num].granularity = (limit >> 16) & 0x0F; // NOLINT(*-narrowing-conversions)

	gdt[num].granularity |= (granularity & 0xF0); // NOLINT(*-narrowing-conversions)
	gdt[num].access = access;
}

void GDT::setup_tss(uint gdt_entry, uint ss0, uint esp0)
{
	uint base = (uint) &tss;
	uint limit = sizeof(tss_entry_t) - 1;

	set_entry(gdt_entry, base, limit, (char) TSS_SEGMENT_ACCESS, 0x00);

	for (uint i = 0; i < sizeof(tss_entry_t); ++i)
		*(((unsigned char*) &tss) + i) = 0;

	tss.ss0 = ss0;
	tss.esp0 = esp0;
	tss.iomap_base = sizeof(tss_entry_t); // No I/O bitmap: user mode can't access any port

	tss.cs = 0x0b;
	tss.ss = tss.ds = tss.es = tss.fs = tss.gs = 0x13;
}

void GDT::set_tss_kernel_stack(uint esp0)
{
	tss.esp0 = esp0;
}

void GDT::set_tls(void* tls)
{
	uint base = (uint)tls;
	gdt[TLS_ENTRY].base_low = (base & 0xFFFF); // NOLINT(*-narrowing-conversions)
	gdt[TLS_ENTRY].base_middle = (base >> 16) & 0xFF; // NOLINT(*-narrowing-conversions)
	gdt[TLS_ENTRY].base_high = (base >> 24) & 0xFF; // NOLINT(*-narrowing-conversions)

	__asm__ volatile("mov %0, %%gs" : : "r"(TLS_ENTRY * 8 + 3));
}

void GDT::init()
{
	// Set up the GDT descriptor
	gdt_descriptor.size = (sizeof(struct gdt_entry) * GDT_ENTRIES) - 1;
	gdt_descriptor.address = (void*) gdt;

	// Set up the GDT entries - When adding an entry, don't forget to update GDT_ENTRIES
	// Null segment
	set_entry(0, 0, 0, 0, 0);

	// Kernel code segment
	set_entry(1, 0, 0xFFFFFFFF, (char) K_CODE_SEGMENT_ACCESS, (char) GRANULARITY);

	// Kernel data segment
	set_entry(2, 0, 0xFFFFFFFF, (char) K_DATA_SEGMENT_ACCESS, (char) GRANULARITY);

	// User code segment
	set_entry(3, 0, 0xFFFFFFFF, (char) U_CODE_SEGMENT_ACCESS, (char) GRANULARITY);

	// User data segment
	set_entry(4, 0, 0xFFFFFFFF, (char) U_DATA_SEGMENT_ACCESS, (char) GRANULARITY);

	// TSS
	setup_tss(5, 0x10, 0x00);

	set_entry(TLS_ENTRY, 0, 0xFFFFFFFF, (char) U_DATA_SEGMENT_ACCESS, (char) GRANULARITY);

	// Load the GDT
	load_asm();
	load_tss_asm();
}

void GDT::load_asm()
{
	load_gdt_asm_(&gdt_descriptor);
}

void GDT::load_tss_asm()
{
	load_tss_asm_();
}