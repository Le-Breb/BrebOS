#include "interrupts.h"

#include "fb.h"
#include "keyboard.h"

#include "interrupt_handler.h"
#include "interrupt_numbers.h"
#include "../processes/scheduler.h"
#include "syscalls.h"
#include "PIT.h"
#include "PIC.h"
#include "system.h"


list<Interrupt_handler*> Interrupts::handlers[256] = {};

/**
 * Changes current pdt
 *
 * @param pdt_phys_addr New PDT physical address
 * */
extern "C" void change_pdt_asm_(uint pdt_phys_addr);

/**
 * Generic interrupt handler that calls the appropriate interrupt dispatcher
 *
 * @param kesp kernel ESP - Only meaningful when a syscall dispatcher has been interrupted, cause then CPU does not push ESP
 * nor ss but only eip cs and eflags. In that case, we are still using the syscall dispatcher stack, and kesp tells what ESP
 * was before the syscall dispatcher was interrupted
 * @param cpu_state CPU state
 * @param interrupt The interrupt number
 * @param stack_state Stack state
 */
extern "C" void
interrupt_handler(uint kesp, cpu_state_t cpu_state, uint interrupt, struct stack_state stack_state);

extern "C" void enable_interrupts_asm_(void);

extern "C" void disable_interrupts_asm_(void);

extern "C" [[noreturn]] void resume_user_process_asm_(const cpu_state_t* cpu_state, const stack_state_t* stack_state);

extern "C" [[noreturn]] void resume_syscall_handler_asm_(cpu_state_t* cpu_state, stack_state_t* stack_state);

void Interrupts::page_fault_handler(const stack_state_t* stack_state)
{
	uint addr; // Address of the fault
	__asm__ volatile("mov %%cr2, %0" : "=r"(addr)); // Get addr from CR2
	bool write_access = stack_state->error_code & 2; // Check if the fault was caused by a write access

	Process* running_process = Scheduler::get_running_process();
	int signal;
	if (running_process)
	{
		// Address spaces and the page cache must not change under a process sleeping in the kernel section
		const bool was_locked = Scheduler::enter_kernel_section();
		signal = Memory::page_fault_handler(running_process, addr, write_access);
		Scheduler::preemption_lock = was_locked;
	}
	else // Interrupt while the CPU was idle: likely a kernel bug, unless a lazy kernel page was accessed
		signal = Memory::page_fault_handler(Memory::kernel_process, addr, write_access);

	// If the fault is handled, then it's not an error, simpy return and resume execution.
	if (!signal)
		return;

	// Fault is an error, display debug info and kill process
	uint err = stack_state->error_code;

	printf_error("Page fault at address 0x%x caused by instruction at 0x%x", addr, stack_state->eip);
	printf("Faulty program: %s\n", running_process ? running_process->get_name() : "none");
	printf(err & 1 ? "Page is present but page protection was violated\n" : "Page is not present\n");
	printf("Fault was caused by a %s access\n", write_access ? "write" : "read");
	printf("Fault occurred in %s\n", err & 4 ? "userland" : "kernel land");
	if (signal == SIGBUS)
		printf("Access past the end of a mapped file\n");
	//printf("Reserved: %s\n", err & 8 ? "True" : "False");
	//printf("Instruction fetch: %s\n", err & 16 ? "True" : "False");
	//printf("Protection key violation: %s\n", err & 32 ? "True" : "False");
	//printf("Shadow stack: %s\n", err & 64 ? "True" : "False");
	//printf("SGX: %s\n", err & 32768 ? "True" : "False");

	FB::flush();
	if (running_process && !running_process->is_kernel_process())
	{
		running_process->terminate_with_signal(signal);
		TRIGGER_TIMER_INTERRUPT
	}
	else
		irrecoverable_error("Segfault occurred in kernel");
}

void Interrupts::gpf_handler(const stack_state* stack_state)
{
	printf_error("General protection fault");
	printf("Segment selector: %x\n", stack_state->error_code);
	printf("Faulting instruction at 0x%x, cs=%x, esp=%x, ss=%x\n", stack_state->eip, stack_state->cs,
	       stack_state->esp, stack_state->ss);
	FB::flush();

	Process* running_process = Scheduler::get_running_process();
	if (!running_process || running_process->is_kernel_process())
		irrecoverable_error("General protection fault in kernel");
	running_process->terminate_with_signal(SIGSEGV);
	TRIGGER_TIMER_INTERRUPT
}

[[noreturn]]
void Interrupts::interrupt_timer(uint kesp, cpu_state_t* cpu_state, stack_state_t* stack_state)
{
	// Update time
	PIT::ticks++;

	PIC::acknowledge(InterruptNumber::TIMER);

	reschedule(kesp, cpu_state, stack_state);
}

[[noreturn]]
void Interrupts::reschedule(uint kesp, cpu_state_t* cpu_state, stack_state_t* stack_state)
{
	Scheduler::account_cpu_time();

	Process* p = Scheduler::get_running_process();

	if (p)
	{
		// Did we interrupt a syscall handler ?
		uint syscall_interrupted = stack_state->cs == 0x08;
		if (syscall_interrupted)
			p->set_flag(P_SYSCALL_INTERRUPTED);

		// Don't do anything if the process has been terminated
		if (!(p->is_terminated()))
		{
			// Update syscall handler state
			if (syscall_interrupted)
			{
				p->k_cpu_state = *cpu_state;

				// As no privilege level change occurred, CPU did not push ESP and SS. No need to copy them. Furthermore,
				// copying them can even segfault, when ESP is near the top of the stack.
				p->k_stack_state.error_code = stack_state->error_code;
				p->k_stack_state.eip = stack_state->eip;
				p->k_stack_state.cs = stack_state->cs;
				p->k_stack_state.eflags = stack_state->eflags;

				// Manually set ESP and SS
				p->k_stack_state.esp = kesp;
				__asm__ volatile("mov %%ss, %0" : "=r"(p->k_stack_state.ss));
			}
			else // Update PCB
			{
				p->cpu_state = *cpu_state;
				p->stack_state = *stack_state;
			}
		}
	}

	if (!Scheduler::preemption_lock && Scheduler::critical_section_preempt_exit)
		irrecoverable_error("critical_section_preempt_exit set while preemption_lock isn't");
	if (Scheduler::preemption_lock && Scheduler::critical_section_preempt_exit)
		Scheduler::preemption_lock = Scheduler::critical_section_preempt_exit = false;

	if (Scheduler::preemption_lock)
		Scheduler::resume_process(p);
	else
		Scheduler::schedule();
}

extern "C"
__attribute__((no_instrument_function))
void interrupt_handler(uint kesp, cpu_state_t cpu_state, uint interrupt, stack_state_t stack_state)
{
	if (PIC::is_spurious(interrupt))
	{
		// Do not acknowledge — no real interrupt was in service. For the slave, the master did see a real IRQ2 though
		if (interrupt == PIC2_END_INTERRUPT)
			PIC::acknowledge(PIC1_START_INTERRUPT + 2);
		return;
	}
	switch (interrupt)
	{
		case InterruptNumber::DEBUG:
			Interrupts::debug_handler(&cpu_state, &stack_state);
			break;
		case InterruptNumber::INVALID_OPCODE:
			Interrupts::invalid_opcode(&stack_state);
			break;
		case InterruptNumber::TIMER:
			Interrupts::interrupt_timer(kesp, &cpu_state, &stack_state);
		case InterruptNumber::RESCHEDULE:
			Interrupts::reschedule(kesp, &cpu_state, &stack_state);
		case InterruptNumber::KEYBOARD:
			Keyboard::interrupt_handler();
			break;
		case InterruptNumber::PAGE_FAULT:
			Interrupts::page_fault_handler(&stack_state);
			break;
		case InterruptNumber::GPF:
			Interrupts::gpf_handler(&stack_state);
			break;
		case InterruptNumber::SYSCALL:
			Syscall::dispatcher(&cpu_state, &stack_state);
		default:
			if (interrupt <= InterruptNumber::LAST_EXCEPTION)
				Interrupts::exception_handler(interrupt, &stack_state);
			else
				Interrupts::dynamic_interrupt_dispatcher(interrupt, &cpu_state, &stack_state);
			break;
	}

	PIC::acknowledge(interrupt);

	// Handle the case where no process was running when the interrupt occurred. This typically happens when the CPU is
	// halted because all processes are waiting.
	// We do not want to return from the interrupt handler as we have nowhere to return to, so we call the scheduler,
	// which will run a process if one is ready, or halt if all processes are waiting, or shutdown if there is no more
	// active processes.
	// Also call it if this interrupt completed the I/O a process sleeps on, so that disk accesses do not wait for the
	// next tick. Kernel code is not interrupted for that: FB::flush does not support concurrent writes
	const bool user_interrupted = stack_state.cs != 0x08;
	if (!Scheduler::get_running_process() || (user_interrupted && Scheduler::is_io_sleep_over()))
		Interrupts::reschedule(kesp, &cpu_state, &stack_state);
}

void Interrupts::enable_asm()
{
	enable_interrupts_asm_();
}

void Interrupts::disable_asm()
{
	disable_interrupts_asm_();
}

bool Interrupts::are_enabled()
{
	uint eflags;
	__asm__ volatile("pushf; pop %0" : "=r"(eflags));
	return eflags & (1 << 9);
}

[[noreturn]]
void Interrupts::resume_user_process_asm(const cpu_state_t* cpu_state, const stack_state_t* stack_state)
{
	// uint dr0 = stack_state->eip;
	// uint dr7;
	// __asm__ volatile("mov %%dr7, %0" : "=r"(dr7));
	// dr7 |= 1 | (1 << 8); // Enable breakpoint 0 and automatically disables it when reached
	// __asm__ volatile("mov %0, %%dr7" : : "r"(dr7));
	// __asm__ volatile("mov %0, %%dr0" : : "r"(dr0));
	resume_user_process_asm_(cpu_state, stack_state);
}

void Interrupts::resume_syscall_handler_asm(cpu_state_t* cpu_state, stack_state_t* stack_state)
{
	resume_syscall_handler_asm_(cpu_state, stack_state);
}

void Interrupts::change_pdt_asm(uint pdt_phys_addr)
{
	uint32_t current_pdt_phys_addr;
	asm volatile("mov %%cr3, %0" : "=r"(current_pdt_phys_addr));

	// Do not write to cr3 if its current value is the new one we want to write, to avoid a TLB flush
	if (current_pdt_phys_addr != pdt_phys_addr)
		change_pdt_asm_(pdt_phys_addr);
}

bool Interrupts::register_interrupt(uint interrupt_id, Interrupt_handler* handler)
{
	if (handlers[interrupt_id].contains(handler))
		return false;

	handlers[interrupt_id].add(handler);

	// We need to unmask the IRQ as PIC::init() only unmasks the lines known to be needed at boot
	if (interrupt_id >= PIC1_START_INTERRUPT && interrupt_id <= PIC2_END_INTERRUPT)
		PIC::unmask_irq(interrupt_id - PIC1_START_INTERRUPT);

	return true;
}

void Interrupts::dynamic_interrupt_dispatcher(uint interrupt, cpu_state_t* cpu_state, stack_state_t* stack_state)
{
	list<Interrupt_handler*>& interrupt_handlers = handlers[interrupt];
	if (interrupt_handlers.size() == 0)
	{
		printf_error("Received unknown interrupt: %u", interrupt);
		return;
	}

	// The line may be shared by several PCI devices: fire every handler and let each one report,
	// via its return value, whether it was actually the source (mirrors Linux's IRQF_SHARED
	// contract: every handler on the line is called, each returns IRQ_HANDLED/IRQ_NONE).
	bool handled = false;
	for (Interrupt_handler* handler : interrupt_handlers)
		handled |= handler->fire(cpu_state, stack_state);

	if (!handled)
		printf_error("Unclaimed interrupt: %u", interrupt);
}

void Interrupts::debug_handler([[maybe_unused]] const cpu_state_t* cpu_state, const stack_state_t* stack_state)
{
	// https://en.wikipedia.org/wiki/X86_debug_register
	uint dr6; // Debug status register
	__asm__ volatile("mov %%dr6, %0" : "=r"(dr6));

	// Check which breakpoint was hit
	uint bp = 0;
	while (bp < 4 && !(dr6 & (1 << bp)))
		bp++;
	if (bp == 4)
	{
		printf_error("Debug breakpoint reached but no debug breakpoint set");
		return;
	}

	printf_info("Breakpoint %u reached at 0x%x", bp, stack_state->eip);
}

void Interrupts::invalid_opcode(const stack_state_t* stack_state)
{
	const auto running_process = Scheduler::get_running_process();
	if (running_process && !running_process->is_kernel_process())
	{
		printf_error("Invalid opcode at address 0x%x by program '%s'. Aborting", stack_state->eip,
		             running_process->get_name());
		FB::flush();
		running_process->terminate_with_signal(SIGKILL);
		TRIGGER_TIMER_INTERRUPT
		irrecoverable_error("%s: unreachable code reached!", __PRETTY_FUNCTION__);
	}
	irrecoverable_error("Invalid opcode at address 0x%x in kernel", stack_state->eip);
}

void Interrupts::exception_handler(uint exception, const stack_state_t* stack_state)
{
	struct exception_info
	{
		const char* name;
		int signal; // 0 if the running process is not responsible for the exception
	};
	// https://wiki.osdev.org/Exceptions. Exceptions with a dedicated handler are not expected here
	static constexpr exception_info exceptions[] = {
		{"Division error", SIGFPE}, {"Debug", SIGTRAP}, {"Non-maskable interrupt", 0}, {"Breakpoint", SIGTRAP},
		{"Overflow", SIGSEGV}, {"Bound range exceeded", SIGSEGV}, {"Invalid opcode", SIGILL},
		{"Device not available", SIGSEGV}, {"Double fault", 0}, {"Coprocessor segment overrun", SIGFPE},
		{"Invalid TSS", 0}, {"Segment not present", SIGBUS}, {"Stack-segment fault", SIGBUS},
		{"General protection fault", SIGSEGV}, {"Page fault", SIGSEGV}, {"Reserved exception", 0},
		{"x87 floating-point exception", SIGFPE}, {"Alignment check", SIGBUS}, {"Machine check", 0},
		{"SIMD floating-point exception", SIGFPE}
	};
	constexpr uint num_exceptions = sizeof(exceptions) / sizeof(exceptions[0]);
	const auto [name, signal] = exception < num_exceptions ? exceptions[exception] : exception_info{"Reserved exception", 0};

	const bool in_userland = stack_state->cs & 3;
	if (!in_userland || !signal)
		irrecoverable_error("%s (exception %u) at address 0x%x in %s", name, exception, stack_state->eip,
		                    in_userland ? "userland" : "kernel");

	Process* running_process = Scheduler::get_running_process();
	printf_error("%s at address 0x%x by program '%s'. Aborting", name, stack_state->eip, running_process->get_name());
	FB::flush();
	running_process->terminate_with_signal(signal);
	TRIGGER_TIMER_INTERRUPT
}
