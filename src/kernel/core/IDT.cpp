
#include "IDT.h"
#include <kstddef.h>

extern "C" const uint interrupt_handlers_asm_[NUM_INTERRUPTS];

extern "C" void load_idt_asm_(idt_descriptor_t* idt_ptr);

void IDT::init()
{
	idt_descriptor.size = sizeof(idt) - 1;
	idt_descriptor.address = idt;

	for (int i = 0; i < NUM_INTERRUPTS; i++)
		set_entry(i, interrupt_handlers_asm_[i], 0x08, i == 0x80 ? SYSCALL : INTGATE);

	load_idt_asm();
}

idt_entry_t IDT::idt[NUM_INTERRUPTS];

idt_descriptor_t IDT::idt_descriptor;

void IDT::set_entry(int num, uint base, unsigned short select, unsigned short type)
{
	idt[num].offset16_31 = (base >> 16) & 0xFFFF;
	idt[num].select = select;
	idt[num].type = type;
	idt[num].offset0_15 = base & 0xFFFF;
}

void IDT::load_idt_asm()
{
	load_idt_asm_(&idt_descriptor);
}