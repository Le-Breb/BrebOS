#include "scheduler.h"
#include "../misc/HostLink.h"

#include "ELFLoader.h"
#include "../core/PIT.h"
#include "../core/system.h"
#include "../core/GDT.h"
#include "../core/PIC.h"
#include "../core/fb.h"
#include "../file_management/VFS.h"
#include <errno.h>

uint Scheduler::pid_pool = 0;
pid_t Scheduler::running_process = MAX_PROCESSES;
queue<pid_t, MAX_PROCESSES>* Scheduler::ready_queue{};
queue<pid_t, MAX_PROCESSES>* Scheduler::waiting_queue{};
Process* Scheduler::processes[MAX_PROCESSES] {};
MinHeap<Scheduler::asleep_process>* Scheduler::sleeping_processes{};
list<Scheduler::proc_waiting_for_rw>* Scheduler::processes_waiting_for_rw{};
list<Process*>* Scheduler::exec_processes_to_free{};
list<Process*>* Scheduler::processes_to_free{};
void* Scheduler::stack_switch_stack_top = nullptr;
void* Scheduler::idle_stack_top = nullptr;
pid_t Scheduler::init_pid = 0;
bool Scheduler::preemption_lock = false;
bool Scheduler::critical_section_preempt_exit = false;
Process* Scheduler::io_sleeper = nullptr;
const volatile uint8_t* Scheduler::io_done = nullptr;
uint Scheduler::io_deadline = 0;
uint64_t Scheduler::last_reschedule = 0;
uint64_t Scheduler::idle_cycles = 0;

/**
 * Switch to a new stack anc all a function (taking a process as parameter)
 * @param new_esp new stack pointer
 * @param fun function to call
 * @param p function parameter
 */
extern "C" [[noreturn]] void switch_stack_and_call_process_function(void* new_esp, void (*fun)(Process*), Process* p);

Process* Scheduler::get_next_process()
{
    Process* p = nullptr;
    running_process = MAX_PROCESSES;

    // The kernel section owner goes first, as others may be waiting for it. Its quantum does not matter
    if (is_io_sleep_over())
    {
        p = io_sleeper;
        while (ready_queue->getFirst() != p->pid)
            rotate_ready_queue();
        io_sleeper = nullptr;
        preemption_lock = true; // Back in the kernel section
        running_process = p->pid;
        return p;
    }

    // Number of processes in a row, at the end of the queue, that can't run until io_sleeper leaves the kernel section
    size_t num_blocked = 0;

    // Find next process to execute
    while (p == nullptr)
    {
        // Nothing to run
        if (num_blocked == ready_queue->getCount())
            return nullptr;

        // Get process
        pid_t pid = running_process = ready_queue->getFirst();
        Process* proc = processes[pid];

        // Terminating or replacing a process, as well as writing to its memory, require the kernel section
        if (io_sleeper && (proc == io_sleeper || proc->is_terminated() || proc->exec_running() ||
            proc->flags & P_WAITING_KERNEL_SECTION || proc->values_to_write.size()))
        {
            rotate_ready_queue();
            num_blocked++;
        }
        else if (proc->is_terminated())
            relinquish_first_ready_process();
        else if (proc->is_waiting_key())
            set_first_ready_process_asleep_waiting_key_press();
        else if (proc->is_waiting_program())
            set_first_ready_process_asleep_waiting_process();
        else if (proc->is_sleeping())
            ready_queue->dequeue();
        else if (proc->is_waiting_rw())
            set_first_ready_process_asleep_waiting_rw();
        else
        {
            if (proc->exec_running())
            {
                auto replacement = proc->exec_replacement;
                replacement->cpu_cycles = proc->cpu_cycles;
                proc->terminate_with_value(0);
                relinquish_first_ready_process();
                processes[proc->pid] = replacement;
                proc = replacement;
            }

            // Update queue
            if (proc->quantum)
            {
                p = proc;
                p->quantum -= CLOCK_TICK_MS;

                if (p->flags & P_WAITING_KERNEL_SECTION)
                {
                    p->flags &= ~P_WAITING_KERNEL_SECTION;
                    preemption_lock = true; // The section is free, p enters it. See enter_kernel_section
                }
            }
            else
            {
                rotate_ready_queue();
                RESET_QUANTUM(proc);
                num_blocked = 0; // Blocked processes are not at the end of the queue anymore
            }
        }
    }

    return p;
}

void Scheduler::rotate_ready_queue()
{
    ready_queue->enqueue(ready_queue->dequeue());
}

void Scheduler::relinquish_first_ready_process()
{
    const pid_t pid = running_process = ready_queue->getFirst();
    Process* proc = processes[pid];

    // Do not dequeue to prevent from excluding the exec replacement from the ready queue
    if (!(proc->flags & P_EXEC))
        ready_queue->dequeue();

    if (!(proc->flags & P_EXEC))
        HostLink::printf(HostLink::Channel::Process, "exit pid=%d status=%d cpu_us=%llu", pid, proc->ret_status,
                         PIT::cycles_to_us(proc->cpu_cycles));

    proc->release();
    if (!(proc->flags & P_EXEC)) // Otherwise children have been given to the exec replacement
        reparent_children_to_init(*proc);

    // Nobody is waiting for this process to terminate, thus it's a zombie
    if (!processes[proc->ppid]->is_waiting_for_any_child_to_terminate && !proc->is_waited_by_parent && !(proc->flags & P_EXEC))
        proc->set_flag(P_ZOMBIE);
    else // Someone is waiting for this process to end, thus we can actually end it
    {
        on_process_terminated(*proc);
        // If it has been terminated because of exec, add it to list of exec processes to be freed,
        // so that it will be freed on next call to schedule, ensuring that current address space is not the one
        // of the process we are freeing
        if (proc->flags & P_EXEC)
            exec_processes_to_free->add(proc);
    }
}

void Scheduler::set_first_ready_process_asleep_waiting_key_press()
{
    pid_t pid = running_process = ready_queue->dequeue();
    waiting_queue->enqueue(pid);

    // Tell the host that the system is idle, waiting for user input, once the display is up to date
    FB::request_ready_signal();
}

void Scheduler::set_first_ready_process_asleep_waiting_process()
{
    running_process = ready_queue->dequeue();
    // Nothing else to do, the rest has already been done in register_process_wait
}

void Scheduler::set_first_ready_process_asleep_waiting_rw()
{
    running_process = ready_queue->dequeue();
    // Nothing else to do, the rest has already been done in register_process_wait
}

void Scheduler::resume_process_(Process* p)
{
    // Set TSS esp0 to point to the syscall handler stack (i.e. tell the CPU where is syscall handler stack)
    GDT::set_tss_kernel_stack(p->k_stack_top); // Todo: update k_stack_top somehow ?
    GDT::set_tls(p->tls_base); // Set process TLS address base in GDT TLS entry

    // Use process' address space
    Interrupts::change_pdt_asm(PHYS_ADDR(Memory::page_tables, (uint) p->pdt));

    // Write some values in process' address space (likely syscall return values)
    for (const auto& pair : p->values_to_write)
        *(int*)pair.address = pair.value;

    // Safe to clear even though we use process address space since this data belongs to the kernel, and thus is in
    // higher half, which is shared by processes address spaces
    p->values_to_write.clear();

    // Jump
    if (p->flags & P_SYSCALL_INTERRUPTED)
    {
        p->flags &= ~P_SYSCALL_INTERRUPTED;
        resume_syscall_handler(p);
    }

    resume_user_process(p);
}

bool Scheduler::execve(Process* p, const char* path, int argc, const char** argv, const char** envp)
{
    Process* proc;
    if (!((proc = load_process(path, p->pid, p->ppid, argc, argv, envp))))
        return false;
    p->execve_transfer(proc);
    p->set_flag(P_EXEC);
    HostLink::printf(HostLink::Channel::Process, "exec pid=%d bin=%s", p->pid, proc->bin_path);

    return true;
}

Process* Scheduler::get_process(pid_t pid)
{
    if (pid >= (pid_t)MAX_PROCESSES || pid < 0)
        return nullptr;

    return processes[pid];
}

[[noreturn]]
void Scheduler::
resume_user_process(Process* p)
{
    signal_handling(p);

    // Enable preemptive scheduling if it wasn't
    // This MUST be done after calling signal_handling, as it is non-reentrant.
    // If it is done before the call, then preemption could occur during the call.
    // Schedule would then be called, and may try to resume p.
    // resume_syscall_handler would then be called, and signal_handling would be then called again.
    // This is very problematic as the function itself is non-reentrant, but also as it uses malloc under the hood,
    // which is also non-reentrant.
    PIC::enable_preemptive_scheduling();
    Interrupts::resume_user_process_asm(&p->cpu_state, &p->stack_state);
}

void Scheduler::resume_syscall_handler(Process* p)
{
    if (signal_handling(p))
        Interrupts::resume_user_process_asm(&p->cpu_state, &p->stack_state);

    Interrupts::resume_syscall_handler_asm(&p->k_cpu_state, &p->k_stack_state);
}

bool Scheduler::enter_kernel_section()
{
    const bool was_locked = preemption_lock;

    // Locking first prevents any process from starting an I/O sleep after the check
    preemption_lock = true;
    __asm__ volatile("" : : : "memory");
    if (io_sleeper)
    {
        get_running_process()->set_flag(P_WAITING_KERNEL_SECTION);
        critical_section_preempt_exit = true;
        TRIGGER_TIMER_INTERRUPT
        // get_next_process locked preemption again before resuming us
    }

    return was_locked;
}

bool Scheduler::can_io_sleep()
{
    const auto stack_page = ADDR_PAGE((uint)__builtin_frame_address(0));
    return preemption_lock && get_running_process() && stack_page != ADDR_PAGE((uint)stack_switch_stack_top) &&
        !System::irrecoverable_error_happened;
}

void Scheduler::io_sleep(const volatile uint8_t& done, uint timeout_ms)
{
    // The completion interrupt must not fire between the check and the sleep
    const bool interrupts_were_enabled = Interrupts::are_enabled();
    Interrupts::disable_asm();

    if (!done)
    {
        io_done = &done;
        io_deadline = PIT::get_tick() + timeout_ms / CLOCK_TICK_MS + 1;
        io_sleeper = get_running_process();
        critical_section_preempt_exit = true;
        TRIGGER_TIMER_INTERRUPT
        // get_next_process locked preemption again before resuming us
    }

    if (interrupts_were_enabled)
        Interrupts::enable_asm();
}

bool Scheduler::is_io_sleep_over()
{
    return io_sleeper && (*io_done || PIT::get_tick() >= io_deadline);
}

void Scheduler::do_rw_wait(pid_t process_pid, int fd)
{
    processes_waiting_for_rw->add({process_pid, fd});
    processes[process_pid]->set_flag(P_WAITING_RW);

    critical_section_preempt_exit = true;
    TRIGGER_TIMER_INTERRUPT

    // We are back in the syscall, but reschedule released the lock
    enter_kernel_section();
}

void Scheduler::wake_up_rw_waiting_processes(int waited_fd, int waiting_fd)
{
    if (waited_fd == -1 || waiting_fd == -1)
        irrecoverable_error("%s: write fd or read fd is -1", __FUNCTION__);

    list<proc_waiting_for_rw> to_be_resumed{};
    for (auto& pwfr : *processes_waiting_for_rw)
    {
        if (pwfr.fd != waited_fd)
            continue;

        to_be_resumed.add(pwfr);
    }

    // A second loop is required to remove entries so that we do not modify the list as we walk through it
    for (const auto tbr : to_be_resumed)
    {
        processes_waiting_for_rw->remove(tbr);
        Process* proc = processes[tbr.pid];
        proc->flags &= ~P_WAITING_RW;
        ready_queue->enqueue(proc->pid);
    }
}

void Scheduler::resume_process(Process* p)
{
    if (!p)
        irrecoverable_error("%s: process is null", __func__);

    switch_stack_and_call_process_function(stack_switch_stack_top, resume_process_, p);
}

Memory::page_table_t* Scheduler::get_current_page_tables()
{
    if (const Process* curr_proc = get_running_process())
        return curr_proc->page_tables;
    return Memory::page_tables; // No process is currently running, this means we are in the kernel
}

[[noreturn]]
void Scheduler::schedule()
{
    if (!io_sleeper) // Freeing processes requires the kernel section
    {
        delete_exec_processes();
        gc_processes();
    }
    // Wake up processes that have been sleeping enough
    check_for_processes_to_wake_up();

    Process* p = get_next_process();

    if (p == nullptr)
    {
        if (waiting_queue->empty() && sleeping_processes->empty() && ready_queue->empty())
            System::shutdown();
        else
        {
            // All processes are waiting. Thus, we can halt the CPU
            running_process = MAX_PROCESSES; // Indicate that no process is running

            __asm__ volatile("mov %0, %%esp" : : "r"(idle_stack_top));
            // Halt with interrupts enabled. Halt again if we get back here: spurious interrupts simply return, whereas
            // any other one ends up calling schedule
            __asm__ volatile("1: sti; hlt; jmp 1b");
        }

        irrecoverable_error("%s: unreachable called has been reached!", __PRETTY_FUNCTION__);
    }

    if (!p) // Although theoretically impossible, this happens sometimes, I'd like to know why
        irrecoverable_error("%s: no process to run", __func__);

    switch_stack_and_call_process_function(stack_switch_stack_top, resume_process_, p);
}

void Scheduler::start_module([[maybe_unused]] uint module, [[maybe_unused]] pid_t ppid, [[maybe_unused]] int argc, [[maybe_unused]] const char** argv)
{
    printf_error("%s: not adapted to new ELF Loaded", __func__);
    return;
    /*if (ready_queue->full())
    {
        printf_error("Max process are already running");
        return;
    }
    pid_t pid = get_free_pid();
    if (pid == MAX_PROCESSES)
    {
        printf_error("No more PID available");
        return;
    }

    char path[] = "GRUB_module_x";
    path[strlen(path) - 1] = '0' + module;
    Process* proc = ELFLoader::setup_elf_process(pid, ppid, argc, argv, path);x
    if (!proc)
        return;

    processes[pid] = proc;
    set_process_ready(proc);*/
}

int Scheduler::exec(const char* path, pid_t ppid, int argc, const char** argv, const char** envp)
{
    pid_t pid = get_free_pid();
    if (pid == MAX_PROCESSES)
    {
        printf_error("No more PID available");
        return -1;
    }

    Process* proc;
    if (!((proc = load_process(path, pid, ppid, argc, argv, envp))))
        return -1;

    processes[proc->pid] = proc;
    set_process_ready(proc);
    HostLink::printf(HostLink::Channel::Process, "exec pid=%d bin=%s", proc->pid, proc->bin_path);

    return proc->pid;
}


pid_t Scheduler::get_free_pid()
{
    for (uint i = 0; i < MAX_PROCESSES; ++i)
    {
        if (!(pid_pool & (1 << i)))
        {
            pid_pool |= (1 << i); // Mark PID as used
            return i;
        }
    }

    return MAX_PROCESSES; // No PID available
}

uint32_t get_eflags() {
    uint32_t eflags;
    asm volatile (
        "pushf\n\t"      // Push EFLAGS to the stack
        "pop %0"         // Pop into variable
        : "=r" (eflags)
    );
    return eflags;
}

void Scheduler::init()
{
    PIT::init();
    Process::init();

    const uint stack_switch_pe = Memory::get_free_pe();
    Memory::allocate_page(stack_switch_pe, DEFAULT_K_POLICY);
    stack_switch_stack_top = (void*)(PAGE_ADDR(stack_switch_pe) + PAGE_SIZE - sizeof(uint)); // Stack top is at the end of the page

    const uint idle_stack_pe = Memory::get_free_pe();
    Memory::allocate_page(idle_stack_pe, DEFAULT_K_POLICY);
    idle_stack_top = (void*)(PAGE_ADDR(idle_stack_pe) + PAGE_SIZE - sizeof(uint)); // Stack top is at the end of the page

    // Those have to be pointers because they cannot be instantiated at program start since dynamic memory allocation
    // is not available at this moment. However, it is ok to allocate them now.
    ready_queue = new queue<pid_t, MAX_PROCESSES>();
    waiting_queue = new queue<pid_t, MAX_PROCESSES>();
    sleeping_processes = new MinHeap<asleep_process>(MAX_PROCESSES);
    processes_waiting_for_rw  = new list<proc_waiting_for_rw>();
    exec_processes_to_free = new list<Process*>();
    processes_to_free = new list<Process*>();

    set_process_ready(Memory::kernel_process);
    last_reschedule = System::rdtsc();

    PIC::enable_preemptive_scheduling();
}

void Scheduler::shutdown()
{
    delete ready_queue;
    delete waiting_queue;
    delete sleeping_processes;
    delete processes_waiting_for_rw;
    delete exec_processes_to_free;
    delete processes_to_free;
}

pid_t Scheduler::get_running_process_pid()
{
    return running_process;
}

Process* Scheduler::get_running_process()
{
    return running_process == MAX_PROCESSES ? nullptr : processes[running_process];
}

void Scheduler::wake_up_key_waiting_processes(char key)
{
    for (uint i = 0; i < waiting_queue->getCount(); ++i)
    {
        // Add process to ready queue and remove it from waiting queue
        pid_t pid = waiting_queue->dequeue();
        ready_queue->enqueue(pid);

        processes[pid]->cpu_state.eax = (uint)key; // Return key
        processes[pid]->flags &= ~P_WAITING_KEY; // Clear flag
    }
}

void Scheduler::set_process_ready(Process* p)
{
    if (processes[p->pid] && processes[p->pid]->pid != p->pid)
        irrecoverable_error("%s: a different process is registered at this pid", __func__);
    processes[p->pid] = p;
    ready_queue->enqueue(p->pid);
    RESET_QUANTUM(processes[p->pid]);
}

void Scheduler::free_process(const Process& p)
{
    Process* parent = get_process(p.ppid);
    if (!parent)
        irrecoverable_error("%s: process parent not found. Parent ID is %d", __PRETTY_FUNCTION__, p.ppid);
    parent->children.remove(p.pid);
    release_pid(p.pid);
    processes[p.pid] = nullptr;
    delete &p;
}

void Scheduler::release_pid(pid_t pid)
{
    pid_pool &= ~(1 << pid);
}

void Scheduler::check_for_processes_to_wake_up()
{
    uint tick = PIT::get_tick();
    while (!sleeping_processes->empty())
    {
        auto sleeping_process = sleeping_processes->min();
        if (sleeping_process.end_tick <= tick)
        {
            // Add process to ready queue and remove it from sleeping list
            pid_t pid = sleeping_process.process->pid;
            ready_queue->enqueue(pid);
            processes[pid]->flags &= ~P_SLEEPING; // Clear flag
            sleeping_processes->delete_min();
        }
        else
            break;
    }
}

Process* Scheduler::load_process(const char* path, pid_t pid, pid_t ppid, int argc, const char** argv, const char** envp)
{
    if (ready_queue->full())
    {
        printf_error("Max process are already running");
        return nullptr;
    }

    const auto file = TRY_OR_RETURN(VFS::browse_to(path), nullptr);

    return ELFLoader::setup_elf_process(pid, ppid, argc, argv, envp, file, 1);
}

void Scheduler::create_kernel_init_process(void* process_host_mem, const uint lowest_free_pe, Process** kernel_process)
{
    uint pid = get_free_pid();
    if (pid == MAX_PROCESSES)
        irrecoverable_error("No more PID available. Cannot finish kernel initialization.");

    // Manually construct a process for new Process() to work
    auto* kernel = (Process*)process_host_mem;
    kernel->page_tables = Memory::page_tables;
    kernel->pdt = Memory::pdt;
    kernel->pid = pid;
    kernel->lowest_free_pe = lowest_free_pe;

    // Setup ourselves as if this was the actual kernel process
    running_process = pid;
    processes[pid] = kernel;
    *kernel_process = kernel; // kernel_process is used in malloc, so this is necessary

    // Now we can properly construct the process
    stack_state_t dummy_stack_state{};
    uint lwfpe = lowest_free_pe;
    Memory::lowest_free_pe = &lwfpe;
    Process* k = new (process_host_mem) Process(nullptr, 0, Memory::page_tables, Memory::pdt, &dummy_stack_state,
                         1, pid, pid, ELF32_ADDR_ERR);
    k->lowest_free_pe = lwfpe;
    Memory::lowest_free_pe = &k->lowest_free_pe;

    // Write result
    *kernel_process = k;
}

void Scheduler::wake_up_process_parent(pid_t process_pid)
{
    pid_t curr_pid = get_running_process_pid();
    pid_t ppid = processes[process_pid]->ppid;
    auto waiting_process = processes[ppid];

    // Resume process, unless it's the current process, in which case it is already in the ready queue
    if (ppid != curr_pid)
        ready_queue->enqueue(ppid);
    // waitpid return value.
    if (auto wstatus_addr = (int*)waiting_process->cpu_state.ecx)
        waiting_process->values_to_write.add({wstatus_addr, processes[process_pid]->ret_status});
    // Clear flag
    waiting_process->flags &= ~P_WAITING_PROCESS;
    // Set return value
    waiting_process->cpu_state.eax = process_pid;
}

bool Scheduler::signal_handling(Process* p)
{
    // If the kernel section is not free, signals will be handled next time p is resumed
    if (preemption_lock || io_sleeper)
        return false;
    preemption_lock = true;
    const auto context = p->signals_contexts.peek();
    if (!context)
        irrecoverable_error("%s: process blocked signals stack is empty", __PRETTY_FUNCTION__);
    const auto& blocked_signals = context->blocked_mask;

    for (int signal = 0; signal <= HIGHEST_SIGNAL; ++signal)
    {
        const auto signo = signal - 1;
        const int sig_grp_id = signo / ((int)sizeof(unsigned long) * 8);
        const int sig_grp_off = 1 << (signo % (sizeof(unsigned long) * 8));
        const bool signal_is_pending = p->pending_signals.__sig[sig_grp_id] & sig_grp_off;
        const bool signal_is_blocked = blocked_signals.__sig[sig_grp_id] & sig_grp_off;
        if (!signal_is_pending || signal_is_blocked)
            continue;

        if (p->signal_action[signal] == SIG_IGN)
            continue;

        if (p->signal_action[signal] == SIG_DFL)
        {
            switch (Process::signal_default_action[signal])
            {
                case SIGDISP_CORE: case SIGDISP_TERM:
                    p->terminate_with_signal(signal);
                    critical_section_preempt_exit = true;
                    TRIGGER_TIMER_INTERRUPT
                    irrecoverable_error("unreachable code reached");
                case SIGDISP_STOP: case SIGDISP_CONT:
                    irrecoverable_error("%s: signal %d is about to be sent. Its disposition is STOP or CONT,"
                                        "this is not supported yet", __PRETTY_FUNCTION__, signal);
                case SIGDISP_IGN:
                    continue;
                default:
                    irrecoverable_error("%s: signal %d is about to be sent. Its disposition is %d, which is"
                                        "not among expected values", __PRETTY_FUNCTION__, signal, Process::signal_default_action[signal]);
            }
        }

        // Save saved context
        p->signal_context_save(signal);

        Elf32_Addr sig_ret = ELF32_ADDR_ERR;
        if (p->oldact[signal]->sa_flags & SA_RESTORER)
            sig_ret = (Elf32_Addr)p->oldact[signal]->sa_restorer;
        else
            irrecoverable_error("%s: trying to return from a signal which did not provide a return address", __func__);

        // Setup new context, by sig_ret (the return address) to the stack and the signal handler address to eip
        p->stack_state.esp &= ~0b11; // ABI stack alignment: align to 4 bytes
        p->stack_state.esp -= sizeof(sig_ret) + sizeof(signal); // Reserve space on the stack
        *((Elf32_Addr*)p->stack_state.esp) = sig_ret; // Push return address to the stack
        ((uint*)p->stack_state.esp)[1] = signal; // Push signal number to the stack, as argument for the signal handler
        p->stack_state.eip = (uint)p->signal_action[signal];

        // Unmark signal as pending
        p->pending_signals.__sig[sig_grp_id] &= ~sig_grp_off;

        preemption_lock = false;
        return true;
    }

    preemption_lock = false;
    return false;
}

void Scheduler::reparent_children_to_init(Process& p)
{
    Process* init = processes[init_pid];
    for (const auto& child_id : p.children)
    {
        Process* child = processes[child_id];
        child->ppid = init_pid;
        child->is_waited_by_parent = false; // Was about the previous parent
        init->children.add(child_id);
        if (child->is_zombie())
            init->kill(SIGCHLD); // Already terminated: init has to reap it
    }
    p.children.clear();
}

void Scheduler::delete_exec_processes()
{
    for (const auto process : *exec_processes_to_free)
        delete process;

    exec_processes_to_free->clear();
}

void Scheduler::gc_processes()
{
    for (const auto process : *processes_to_free)
        free_process(*process);

    processes_to_free->clear();
}

void Scheduler::on_process_terminated(Process& p)
{
    if (!(p.flags & P_TERMINATED) && !(p.flags & P_ZOMBIE))
        irrecoverable_error("Trying to free a process which is not terminated. PID: %d, flags: %d", p.pid, p.flags);

    // Resume all processes that were waiting for this process to terminate, unless the process has terminated
    // because of an exec. In such case, the resuming of waiting processes is delegated to the termination of the
    // exec replacement process.
    pid_t pid = p.pid;
    if (!p.exec_running())
    {
        if (p.is_waited_by_parent || processes[p.ppid]->is_waiting_for_any_child_to_terminate)
        {
            wake_up_process_parent(pid);
            p.is_waited_by_parent = processes[p.ppid]->is_waiting_for_any_child_to_terminate = false;
            processes_to_free->add(&p);
        }
    }

    // Do NOT free process here, it will be done in wait
}

void Scheduler::stop_kernel_init_process()
{
    // Prune kernel process from ready queue
    PIC::disable_preemptive_scheduling();
    size_t n = ready_queue->getCount();
    for (size_t i = 0; i < n; i++)
    {
        auto pid = ready_queue->dequeue();
        if (pid != 0)
            ready_queue->enqueue(pid);
    }
    PIC::enable_preemptive_scheduling();

    // We asked for termination of kernel init process.
    // It is this precise process running those instructions.
    // If we asked for its termination, then it shouldn't do anything more once marked terminated.
    // Thus, we manually trigger the timer interrupt in order to call the scheduler,
    // select another process to be executed
    TRIGGER_TIMER_INTERRUPT
}

int Scheduler::register_process_wait(pid_t waiting_process, pid_t waited_for_process, bool no_hang, bool& return_now)
{
    Process* p = processes[waiting_process];

    // Waiting for any child
    if (waited_for_process == -1)
    {
        // If there is zombie child, free it and return immediately
        for (const auto& child : p->children)
        {
            if (processes[child] && processes[child]->flags & P_ZOMBIE)
            {
                return_now = true;
                return processes[child]->pid; // Return the PID of the zombie child
            }
        }

        if (p->children.size() > 0)
        {
            if (no_hang)
            {
                return_now = true;
                return 0;
            }
            // Register the wait for any child
            processes[waiting_process]->is_waiting_for_any_child_to_terminate = true;
            processes[waiting_process]->set_flag(P_WAITING_PROCESS);
            return_now = false;
            return 0;
        }
        return_now = true;
        return -ECHILD; // No child to wait for
    }

    if (!processes[waiting_process]->children.contains(waited_for_process))
    {
        return_now = true;
        return -ECHILD;
    }

    // Register the wait
    processes[waited_for_process]->is_waited_by_parent = true;

    // Waiting for a zombie, ie a process waiting for someone to wait for it -> free it and return immediately
    if (processes[waited_for_process]->flags & P_ZOMBIE)
    {
        return_now = true;
        return waited_for_process;
    }

    if (no_hang)
    {
        return_now = true;
        return 0;
    }

    return_now = false;
    processes[waiting_process]->set_flag(P_WAITING_PROCESS);
    return 0;
}

void Scheduler::set_process_asleep(Process* p, uint duration)
{
    // Flagging the process and registering it in the sleeping heap must happen atomically with respect to the timer.
    // Were p preempted in between, get_next_process() would see it flagged P_SLEEPING and drop it from the ready
    // queue while it is not in the heap yet, so nothing would ever wake it up again.
    const bool was_locked = preemption_lock;
    preemption_lock = true;

    p->set_flag(P_SLEEPING);
    uint num_ticks_to_wait = (uint)((float)TICKS_PER_SEC * (float)duration / 1000.f);
    if (!num_ticks_to_wait)
        num_ticks_to_wait = 1;
    uint end_tick = PIT::get_tick() + num_ticks_to_wait;
    sleeping_processes->insert({p, end_tick});

    preemption_lock = was_locked;
}

void Scheduler::account_cpu_time()
{
    const uint64_t now = System::rdtsc();
    Process* p = get_running_process();
    (p ? p->cpu_cycles : idle_cycles) += now - last_reschedule;
    last_reschedule = now;
}

const char* Scheduler::get_state_name(const Process& p)
{
    if (p.is_terminated())
        return "zombie";
    if (&p == Memory::kernel_process) // Only runs during the initialization
        return "stopped";
    if (p.pid == running_process)
        return "running";
    if (&p == io_sleeper)
        return "disk";
    if (p.is_waiting_key())
        return "key";
    if (p.is_waiting_program())
        return "child";
    if (p.is_waiting_rw())
        return "pipe";
    if (p.is_sleeping())
        return "sleep";
    if (p.flags & P_WAITING_KERNEL_SECTION)
        return "lock";
    return "ready";
}

void Scheduler::send_stats(uint snapshot)
{
    uint count = 0;
    for (const Process* p : processes)
        count += p != nullptr;

    // Tells the host how many process lines belong to this snapshot
    HostLink::printf(HostLink::Channel::Stat, "cpu snap=%u procs=%u uptime_us=%llu idle_us=%llu", snapshot, count,
                     PIT::cycles_to_us(System::rdtsc()), PIT::cycles_to_us(idle_cycles));

    for (const Process* p : processes)
        if (p)
            p->send_stats(snapshot, get_state_name(*p));
}

void Scheduler::start_kernel_process(void* eip, const char* name)
{
    auto pid = get_free_pid();
    if (pid == MAX_PROCESSES)
        irrecoverable_error("No more PID available. Cannot finish kernel initialization.");

    // Allocate stack page
    auto stack_top_page_id = Memory::get_free_pe();
    uint k_stack_top = PAGE_ADDR(stack_top_page_id) + PAGE_SIZE - 4;
    Memory::allocate_page(stack_top_page_id, DEFAULT_K_POLICY);
    stack_state_t stack_state{};

    // Create process
    auto p = new Process(nullptr, 0, Memory::page_tables, Memory::pdt, &stack_state,
                         2, pid, pid, k_stack_top);

    p->kernel_name = name;

    // Setup process to mimic kernel_process
    p->lowest_free_pe = Memory::kernel_process->lowest_free_pe;

    // Setup PCB
    p->k_stack_state.eip = (uint)eip;
    p->k_stack_state.esp = k_stack_top;
    __asm__ volatile("mov %%ss, %0" : "=r"(p->k_stack_state.ss));
    __asm__ volatile("mov %%cs, %0" : "=r"(p->k_stack_state.cs));
    __asm__ volatile("mov %%ds, %0" : "=r"(p->k_cpu_state.ds));
    p->k_cpu_state.es = p->k_cpu_state.fs = p->k_cpu_state.ds;
    p->k_stack_state.eflags = get_eflags();

    // For the process to be recognized as a kernel process
    p->set_flag(P_SYSCALL_INTERRUPTED);

    // Register process as ready
    processes[pid] = p;
    set_process_ready(p);
}
