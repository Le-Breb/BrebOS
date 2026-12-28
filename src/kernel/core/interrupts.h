#ifndef INCLUDE_INTERRUPTS_H
#define INCLUDE_INTERRUPTS_H

#include "PIC.h"
#include "../utils/list.h"

// Gives the CPU away. Does not go through the actual timer vector (0x20), as this is neither a clock tick nor an IRQ to
// acknowledge
#define TRIGGER_TIMER_INTERRUPT {if (Scheduler::preemption_lock && !Scheduler::critical_section_preempt_exit) \
	{irrecoverable_error("%s:%d TRIGGER_TIMER_INTERRUPT called while preemption lock is on", __FILE__, __LINE__);}; \
	PIC::enable_preemptive_scheduling(); ;__asm__ volatile("int $0x81" : : : "memory");}

struct cpu_state
{
	uint eax;
	uint ebx;
	uint ecx;
	uint edx;
	uint esi;
	uint edi;
	uint ebp;
	uint ds; // Selectors pushed as dwords, only the low 16 bits matter
	uint es;
	uint fs;
} __attribute__((packed));

typedef struct cpu_state cpu_state_t;

struct stack_state
{
	uint error_code;
	uint eip;
	uint cs;
	uint eflags;
	uint esp;
	uint ss;
} __attribute__((packed));

typedef struct stack_state stack_state_t;

class Interrupt_handler;

class Interrupts
{
public:
	// Several PCI devices may share the same legacy INTx line, so each vector can have several handlers.
	static list<Interrupt_handler*> handlers[256];
	/**
	 * Handles a page fault
	 *
	 * @param cpu_state CPU state
	 * @param stack_state Stack state
	 */
	static void page_fault_handler(const struct stack_state* stack_state);

	/**
	 * Handles a GPF
	 *
	 * @param cpu_state CPU state
	 * @param stack_state Stack state
	 * */
	static void gpf_handler(const struct stack_state* stack_state);

	/**
	 * Handler for preemption timer
	 * @param kesp Kernel ESP (see details in interrupt_handlers declaration)
	 * @param cpu_state CPU state
	 * @param stack_state stack state
	 */
	[[noreturn]]
	static void interrupt_timer(uint kesp, cpu_state_t* cpu_state, stack_state_t* stack_state);

	/**
	 * Saves the state of the running process (if any) and calls the scheduler. See interrupt_timer for parameters
	 */
	[[noreturn]]
	static void reschedule(uint kesp, cpu_state_t* cpu_state, stack_state_t* stack_state);

	/**
	 * Enables interrupts
	 */
	static void enable_asm();

	/**
	 * Disables interrupts
	 */
	static void disable_asm();

	/**
	 * @return whether interrupts are currently enabled (EFLAGS.IF)
	 */
	static bool are_enabled();

	/**
	* Exits from a syscall and resume user program
	*
	* @param cpu_state process CPU state
	* @param stack_state process stack state
	*/
	[[noreturn]]
	static void resume_user_process_asm(const cpu_state_t* cpu_state, const struct stack_state* stack_state);

	/**
	 * Exits from an interrupt and a resume an interrupted syscall
	 * @param cpu_state syscall CPU state
	 * @param stack_state syscall stack state
	 */
	[[noreturn]]
	static void resume_syscall_handler_asm(cpu_state_t* cpu_state, stack_state_t* stack_state);

	static void change_pdt_asm(uint pdt_phys_addr);

	static bool register_interrupt(uint interrupt_id, Interrupt_handler* handler);

	static void dynamic_interrupt_dispatcher(uint interrupt, cpu_state_t* cpu_state, stack_state_t* stack_state);

	static void debug_handler(const cpu_state_t* cpu_state, const stack_state_t* stack_state);

	static void invalid_opcode(const stack_state_t* stack_state);

	/**
	 * Handles CPU exceptions that do not have a dedicated handler: terminates the process if it occurred in userland,
	 * panics otherwise
	 * @param exception exception vector
	 * @param stack_state stack state
	 */
	static void exception_handler(uint exception, const stack_state_t* stack_state);
};

/**
 * Disables interrupts until the enclosing scope is left, to access data shared with an interrupt handler. Can be nested
 */
class InterruptsDisabled
{
	const bool were_enabled = Interrupts::are_enabled();

public:
	[[nodiscard]]
	InterruptsDisabled() { Interrupts::disable_asm(); }

	~InterruptsDisabled()
	{
		if (were_enabled)
			Interrupts::enable_asm();
	}

	InterruptsDisabled(const InterruptsDisabled&) = delete;
	InterruptsDisabled& operator=(const InterruptsDisabled&) = delete;
};

#endif /* INCLUDE_INTERRUPTS_H */
