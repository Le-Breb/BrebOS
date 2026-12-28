#ifndef CUSTOM_OS_SCHEDULER_H
#define CUSTOM_OS_SCHEDULER_H

#include "process.h"
#include "../core/interrupts.h"
#include "../utils/min_heap.h"
#include "../utils/queue.h"

// Maximum concurrent processes. Limit defined by size of pid_pool
#define MAX_PROCESSES (sizeof(uint) * 8)

#define RESET_QUANTUM(p) (p->quantum = p->priority * CLOCK_TICK_MS)

class Scheduler
{
private:
	// Bitmap of available PID. Ith LSB indicates PID state ; 1 = used, 0 = free.
	// Thus, 32 = sizeof(uint) PIDs are available, allowing up to 32 processes to run concurrently
	static uint pid_pool;

	// Represents a sleeping process. Comparison is done using  end tick in order to sort them in a min heap,
	// so that we only need to check the first process in the heap to know if there are processes to wake up
	struct asleep_process
	{
		Process* process;
		uint end_tick;
		bool operator<(const asleep_process& other) const
		{
			return end_tick < other.end_tick;
		}
		bool operator>(const asleep_process& other) const
		{
			return end_tick > other.end_tick;
		}
	};

	struct proc_waiting_for_rw
	{
		pid_t pid;
		int fd;

		bool operator==(const proc_waiting_for_rw& other) const {return other.pid == pid && fd == other.fd; }
	};

	static pid_t running_process;
	static queue<pid_t, MAX_PROCESSES>* ready_queue;
	static queue<pid_t, MAX_PROCESSES>* waiting_queue;
	static list<proc_waiting_for_rw>* processes_waiting_for_rw;
	static Process* processes[MAX_PROCESSES];
	static MinHeap<asleep_process>* sleeping_processes;
	static list<Process*>* exec_processes_to_free;
	static list<Process*>* processes_to_free;

	/**
	 * Round-robin scheduler
	 * @return next process to run, NULL if there is no process to run
	 */
	static Process* get_next_process();

	static void release_pid(pid_t pid);

	static void check_for_processes_to_wake_up();

	static void* stack_switch_stack_top;

	static void* idle_stack_top;

	// Process sleeping in the kernel section until an I/O completes, nullptr if none. It still owns the section: other
	// processes can run, but not enter it
	static Process* io_sleeper;
	static const volatile uint8_t* io_done; // Set by the interrupt handler io_sleeper waits for
	static uint io_deadline; // Tick at which io_sleeper is woken up even if its I/O did not complete

	/** Puts the process at the front of the ready queue back at its end */
	static uint64_t last_reschedule; // TSC value
	static uint64_t idle_cycles;

	static const char* get_state_name(const Process& p);

	static void rotate_ready_queue();

	static Process* load_process(const char* path, pid_t pid, pid_t ppid, int argc, const char** argv, const char** envp);

	static void wake_up_process_parent(pid_t process_pid);

	static bool signal_handling(Process* p);

	static void reparent_children_to_init(Process& p);

	static void delete_exec_processes();

	static void gc_processes();

	static void resume_process_(Process* p);

public:
	static pid_t init_pid;
	// When true, interrupt timer does not call schedule and simply resume the current process
	static bool preemption_lock;
	// Allows exiting a preemption locked section (eg portion of code where preemption lock is true)
	// In those critical sections, we cannot release the lock then call TRIGGER_TIMER_INTERRUPT, as the critical section
	// may then be reentered. This may sound harmless as the critical section apparently reached its end since it tries
	// to exit. However, this is actually an issue upon process termination. An example is when a signal that causes the
	// termination of the current process. Preemption shall then be disabled, to prevent any code to run on the
	// terminated process and ensure schedule is called, properly handling that scenario.
	// This bool then indicates interrupt_timer that preemption was locked to ensure schedule is called, and that is
	// interrupt_timer responsibility to unset critical_section_preempt_exir
	static bool critical_section_preempt_exit;

	/**
	 * Create the process that will be used for global kernel memory mappings, and which will handle the end of kernel
	 * initialization, when PIT is needed (likely for parts that need to call sleep).
	 *
	 * @note See Memory::create_kernel_process for additional information
	 * @param process_host_mem memory region large enough the store a process
	 * @param lowest_free_pe lowest free page entry
	 * @param kernel_process where to write the constructed process
	 */
	static void create_kernel_init_process(void* process_host_mem, uint lowest_free_pe, Process** kernel_process);

	/**
	 * Executes next process in the ready queue
	 */
	[[noreturn]] static void schedule();

	static void start_module(uint module, pid_t ppid, int argc, const char** argv);

	/**
	 * 
	 * @param path path to ELF
	 * @param ppid parent PID
	 * @param argc number of program arguments
	 * @param argv program arguments
	 * @param envp
	 * @return new process' PID, -1 on error
	 */
	static int exec(const char* path, pid_t ppid, int argc, const char** argv, const char** envp);

	static void init();

	static void shutdown();

	static pid_t get_running_process_pid();

	static Process* get_running_process();

	static void wake_up_key_waiting_processes(char key);

	static void set_process_ready(Process* p);

	static void free_process(const Process& p);

	static void on_process_terminated(Process& p);

	static void set_first_ready_process_asleep_waiting_key_press();

	static void set_first_ready_process_asleep_waiting_process();

	static void set_first_ready_process_asleep_waiting_rw();

	static void relinquish_first_ready_process();

	/**
	 * Stop kernel initialization process, leaving only potential user programs
	 * in the waiting queue
	 */
	static void stop_kernel_init_process();

	static int register_process_wait(pid_t waiting_process, pid_t waited_for_process, bool no_hang, bool& return_now);

	static void set_process_asleep(Process* p, uint duration);

	/** Lets a process sleeping in a WaitQueue be scheduled again. Can be called from an interrupt handler */
	static void wake_up(Process* p);

	/**
	 * Starts a kernel process
	 * @param eip address of the function to call
	 */
	static void start_kernel_process(void* eip, const char* name);

	// Charges the time elapsed since the last call to the running process, or to idle time if there is none
	static void account_cpu_time();

	// Sends the state of all processes to the host. Must be called from the kernel section
	static void send_stats(uint snapshot);

	static pid_t get_free_pid();

	static bool execve(Process* p, const char* path, int argc, const char** argv, const char** envp);

	[[nodiscard]]
	static Process* get_process(pid_t pid);

	[[noreturn]]
	static void resume_user_process(Process* p);

	[[noreturn]]
	static void resume_syscall_handler(Process* p);

	/**
	 * Locks preemption, after having waited for the process sleeping in the kernel section to leave it, if any.
	 * @return previous value of preemption_lock, to be restored to leave the section
	 */
	static bool enter_kernel_section();

	/**
	 * @return whether the current code can call io_sleep: it must be in the kernel section, and run on the stack of the
	 * running process (as opposed to the one shared by all processes when they get resumed)
	 */
	[[nodiscard]]
	static bool can_io_sleep();

	/**
	 * Makes the running process sleep until an I/O completes, without leaving the kernel section: syscalls are not
	 * concurrency-proof, so other processes only run until they need to enter it.
	 * @param done set to a non-zero value by an interrupt handler upon completion
	 * @param timeout_ms maximum sleep duration
	 */
	static void io_sleep(const volatile uint8_t& done, uint timeout_ms);

	/** @return whether a process is in io_sleep and should now be resumed */
	[[nodiscard]]
	static bool is_io_sleep_over();

	static void do_rw_wait(pid_t process_pid, int fd);

	static void wake_up_rw_waiting_processes(int waited_fd, int waiting_fd);

	[[noreturn]]
	static void resume_process(Process* p);

	[[nodiscard]]
	static Memory::page_table_t* get_current_page_tables();
};

/**
 * Keeps other processes out of the kernel section until the enclosing scope is left. Waits to enter it if a process
 * sleeps in it. Can be nested. Does not protect from interrupt handlers, see InterruptsDisabled.
 * @note Not left if the scope never ends, e.g. when giving the CPU away from a terminated process
 */
class KernelSection
{
	const bool was_locked;

public:
	[[nodiscard]]
	KernelSection() : was_locked(Scheduler::enter_kernel_section()) {}

	~KernelSection() { Scheduler::preemption_lock = was_locked; }

	KernelSection(const KernelSection&) = delete;
	KernelSection& operator=(const KernelSection&) = delete;
};

/**
 * Gives the code of the enclosing scope the environment of a syscall handler, then restores the previous state when
 * the scope is left:
 * - Preemption disabled, otherwise another process could be scheduled in the middle of e.g. a kernel allocation.
 * - Interrupts enabled, as drivers wait for completion interrupts. Code reached through an interrupt gate (e.g. a page
 *   fault handler) runs with them disabled.
 * Restoring matters as such a scope may itself run inside a syscall (e.g. page fault in a syscall)
 */
class SyscallLikeSection
{
	const KernelSection section;
	const bool interrupts_were_enabled = Interrupts::are_enabled();

public:
	[[nodiscard]]
	SyscallLikeSection()
	{
		Interrupts::enable_asm();
	}

	~SyscallLikeSection()
	{
		if (!interrupts_were_enabled)
			Interrupts::disable_asm();
	}

	SyscallLikeSection(const SyscallLikeSection&) = delete;
	SyscallLikeSection& operator=(const SyscallLikeSection&) = delete;
};


#endif //CUSTOM_OS_SCHEDULER_H
