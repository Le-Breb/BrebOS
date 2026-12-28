#ifndef INCLUDE_PROCESS_H
#define INCLUDE_PROCESS_H

#include <signal.h>
#include "../core/memory/memory.h"
#include "../core/interrupts.h"
#include "ELF.h"
#include "../utils/list.h"
#include "../file_management/VFS.h"
#include <kstddef.h>
#include <abi-bits/signal.h>

#include "stdarg.h"
#include "../utils/Stack.h"
#include "../utils/string.h"
#include "WaitQueue.h"

// No flag set
#define P_NONE 0
// Process is terminated but not freed
#define P_TERMINATED 1
// Process has been interrupted during a syscall
#define P_SYSCALL_INTERRUPTED 2
// Process is waiting for a key press
#define P_WAITING_KEY 4
// Process is waiting for another process to terminate
#define P_WAITING_PROCESS 8
// Process is terminated, but not freed for its parent to get info from it
#define P_ZOMBIE 16
// Process is sleeping
#define P_SLEEPING 32
// Process is about to be replaced because of an exec
#define P_EXEC 64
// Process is waiting after calling read or write (typically for pipes)
#define P_WAITING_RW 128
// Process is waiting for the kernel section, held by a process sleeping until an I/O completes
#define P_WAITING_KERNEL_SECTION 256

#define INIT_ERR_RET_VAL 127

// Can be increased up to <= sizeof(sigset_t) * 8.
// Do not forget to update @signal_default_action initialization accordingly if you increase that value
// Do not forget to update @sig_names too
#define HIGHEST_SIGNAL 17
#define MAX_CONCURRENT_SIGNAL_HANDLERS 10

#define SIGDISP_TERM 0
#define SIGDISP_IGN  1
#define SIGDISP_CORE 2
#define SIGDISP_STOP 3
#define SIGDISP_CONT 4
#define SIGDISP_HLDR 5

#define PROCESS_STACK_SIZE 0x80000 // 512 KiB

namespace Memory
{
	class AddressSpaceBridge;
}

static_assert((PROCESS_STACK_SIZE % PAGE_SIZE) == 0, "PROCESS_STACK_SIZE must be a multiple of STACK_SIZE");
#define PROCESS_STACK_N_PAGES (PROCESS_STACK_SIZE / PAGE_SIZE)
#define PROCESS_SYSCALL_STACK_SIZE 0x2000
static_assert((PROCESS_SYSCALL_STACK_SIZE % PAGE_SIZE) == 0, "PROCESS_SYSCALL_STACK_SIZE must be a multiple of STACK_SIZE");
#define PROCESS_SYSCALL_STACK_N_PAGES (PROCESS_SYSCALL_STACK_SIZE / PAGE_SIZE)

class Scheduler;

class Process
{
	friend class Scheduler; // Scheduler managers processes, it needs complete access to do its stuff
	friend class ELFLoader; // ELFLoader creates processes, it acts like the constructor, it initializes most fields

	struct address_val_pair
	{
		void* address;
		int value;
	};

	struct file_descriptor
	{
		file_descriptor(int fd, int sys_fd, bool clo_exec = false)
			: fd(fd),
			  sys_fd(sys_fd),
			  clo_exec(clo_exec)
		{
			if (VFS::file_descriptors[sys_fd] == nullptr)
				irrecoverable_error("Trying to create a dangling file descriptor");
			VFS::file_descriptors[sys_fd]->rc++;
		}
		~file_descriptor()
		{
			if (VFS::file_descriptors[sys_fd] == nullptr)
				irrecoverable_error("Trying to delete a dangling file descriptor");
			VFS::file_descriptors[sys_fd]->rc--;
		}

		int fd = -1;
		int sys_fd = -1;
		bool clo_exec = false;


	};

	uint quantum, priority;

	pid_t pid; // PID
	pid_t ppid; // Parent PID

	uint k_stack_top; // Top of syscall handlers' stack
	uint flags; // Combination of P_* flags

	int ret_status{};

	char* work_dir;

	Process* exec_replacement = nullptr; // Process which will replace this program after a call to execve

public:
	// Sleeping in a WaitQueue: must not be scheduled until woken up.
	// Not part of flags: interrupt handlers write it, which could be lost if it occurred in the middle of a flags update
	volatile bool asleep = false;
	uint wake_up_tick = WaitQueue::NO_DEADLINE; // Tick at which to stop being asleep anyway

	Memory::MemTree memtree{}; // Memory tree. MUST be early in fields list to be initialized before any other fields that needs dynamic memory

	file_descriptor* file_descriptors[MAX_FD_PER_PROCESS]{};
	// Lowest free file descriptor, 0, 1 and 2 are reserved for stdin, stdout and stderr. They are not implemented yet.
	// but its for POSIX compatibility
	int lowest_free_fd = 3;
private:
	__sighandler signal_action[HIGHEST_SIGNAL + 1]{}; // Action for each signal
	static int signal_default_action[HIGHEST_SIGNAL + 1]; // Default action for each signal
	struct signal_ctx
	{
		cpu_state_t cpu_state;
		stack_state_t stack_state;
		sigset_t blocked_mask;
	};
	Stack<signal_ctx> signals_contexts{MAX_CONCURRENT_SIGNAL_HANDLERS};
	struct sigaction* oldact[HIGHEST_SIGNAL + 1]{};
	sigset_t pending_signals{};
	sigset_t* signal_top_level_block_mask = nullptr; // Ptr to signals_contexts[0].blocked_mask. Do not free

	void copy_page_to_other_process(Process* other, uint page_id, Memory::AddressSpaceBridge& bridge) const;

	void copy_page_to_other_process_shared(const Process* other, uint page_id, bool update_cache) const;

public:
	uint lowest_free_pe;
	uint free_bytes = 0;

	string bin_path; // Empty for kernel processes
	string kernel_name; // What this process does, for kernel processes only
	uint64_t cpu_cycles = 0; // CPU time used, updated by Scheduler::account_cpu_time
	cpu_state_t cpu_state{}; // Registers
	cpu_state_t k_cpu_state{}; // Syscall handler registers
	stack_state_t stack_state{}; // Execution context
	stack_state_t k_stack_state{}; // Syscall handler execution context

	bool is_waiting_for_any_child_to_terminate = false; // Tells whether the process is waiting for any child to terminate
	bool is_waited_by_parent = false; // Tells whether the parent specifically waited for this process to terminate
	list<pid_t> children{};
	list<address_val_pair> values_to_write{}; // list of values that need to be written in process address space

	void* tls_base = nullptr;

	// Those fields have to be first for alignment constraints
	// Process page tables. Process can use all virtual addresses below the kernel virtual location at pde 768
	Memory::page_table_t* page_tables;
	Memory::pdt_t* pdt; // process page directory table


private:
	/** Frees a terminated process */
	~Process();

	Process(const string& bin_path, uint lowest_free_pe, Memory::page_table_t* page_tables,
		Memory::pdt_t* pdt, stack_state_t* stack_state, uint priority, pid_t pid,
		pid_t ppid, Elf32_Addr k_stack_top);

	/** Release resources associated with the process. Process shall be terminated, and destructed or marked a zombie
	 * right after **/
	void release();

	/**
	 * Loads a flat binary in memory
	 *
	 * @param module Grub module id
	 * @param module grub modules
	 * @return program's process, NULL if an error occurred
	 */
	//static Process* from_binary(GRUB_module* module);

	int get_free_fd();

	void release_fd(int fd);

public:
	/** Gets the process' PID */
	[[nodiscard]] pid_t get_pid() const;

	/** Gets the path of the process' binary, or its kernel name for a kernel process. Never null */
	[[nodiscard]] const char* get_name() const;

	/** Checks whether this is a kernel process, i.e. it does not run a binary and has no user address space */
	[[nodiscard]] bool is_kernel_process() const;

	/**
	 * Terminates a process that exited normally
	 */
	void terminate_with_value(int ret_val);

	/**
	 * Terminates a process that exited because of a signal
	 */
	void terminate_with_signal(int ret_sig);

	/**
	 * Attempts to map a region of another process address space in the current address space
	 * @param start_page index of first page in target process
	 * @param num_pages number of pages the mapping should span over
	 * @param target_process process we want to access the address space of
	 * @param force_write force write permission on mapping
	 * @return PTE of mapping first page, -1 on failure
	 */
	uint new_proc_mapping(uint start_page, uint num_pages, const Process* target_process, bool force_write) const;

	void remove_page_mapping(uint page_id) const;

	/**
	 * Sets a flag
	 * @param flag flag to set
	 */
	void set_flag(uint flag);

	[[nodiscard]] const char* get_work_dir() const;

	/** Checks whether the program is terminated */
	[[nodiscard]] bool is_terminated() const;

	/** Checks whether the program is waiting for a key press */
	[[nodiscard]] bool is_waiting_key() const;

	/** Checks whether the program is waiting for another program to terminate */
	[[nodiscard]] bool is_waiting_program() const;

	/** Checks whether the program is waiting after a call to read() or write() **/
	[[nodiscard]] bool is_waiting_rw() const;

	[[nodiscard]] bool is_sleeping() const;

	[[nodiscard]] bool is_zombie() const;

	[[nodiscard]] bool exec_running() const;

	[[nodiscard]] int get_ret_status() const;

	static void init();

	pid_t fork();

	/**
	 * Maps a page to an already referenced frame. Cf. Memory::update_page
	 * @param pte page id
	 * @param frame_id frame to map, must already be referenced. 0 if flags do not describe a present, non lazy page
	 * @param flags new page entry flags
	 * @param update_cache whether TLB cache should be updated after applying the update
	 */
	void update_pte(uint pte, uint frame_id, uint flags, bool update_cache) const;

	/**
	 * Sets a page table entry flags, allocating a new frame if they describe a present, non lazy page.
	 * Cf. Memory::update_page
	 * @param pte page id
	 * @param flags new page entry flags
	 * @param update_cache whether TLB cache should be updated after applying the update
	 */
	void update_pte(uint pte, uint flags, bool update_cache) const;

	/**
	 * Transfer various data to proc, which is set as exec replacement
	 * @param proc process that whill replace this process
	 */
	void execve_transfer(Process* proc);

	/**
	 * Opens a file
	 * @param pathname path of the file to open
	 * @param flags opening parameters
	 * @param mode mode bits used when a file is created
	 * @return file identifier on success, -2 if system-wide fd limit is reached, -3 if bad fd, -4 if process fd limit reached
	 */
	int open(const char* pathname, int flags, mode_t mode);

	int open(const SharedPointer<Dentry>& dentry, int flags, mode_t mode);

	/**
	 * Reads data from a file descriptor
	 * @param fd file descriptor to read from
	 * @param buf buffer to read data into
	 * @param count how many bytes to read
	 * @return number of bytes read on success, -2 if fd not open, -3 if not a regular file, -4 if IO error
	 */
	int read(int fd, void* buf, size_t count) const;

	int write(int fd, uint count, void* buf) const;

	int fstat(int fd, struct stat* statbuf) const;

	int stat(const char* pathname, struct stat* statbuf) const;

	/**
	 * Closes a file descriptor
	 * @param fd file descriptor to close
	 * @return 0 on success, -2 if fd not open
	 */
	int close(int fd);

	[[nodiscard]]
	off_t lseek(int fd, off_t offset, int whence) const;

	[[nodiscard]]
	int proc_to_sys_fd(int fd) const;

	/**
	 * Marks a signal as pending, and wakes the process up if it has to handle it
	 * @param signal signal number. 0 does nothing
	 * @return 0 on success, -EINVAL if the signal is invalid or not supported
	 */
	int kill(int signal);

	/** @return whether a signal is pending, and neither blocked nor ignored. It is left pending */
	[[nodiscard]]
	bool has_deliverable_signal();

	/**
	 * Sets the action of a signal
	 * @return previous action, SIG_ERR if the signal is invalid or its action can't be changed
	 */
	__sighandler register_signal_handler(int signal, __sighandler handler);

	void signal_context_save(int signal);

	void signal_context_restore();

	int fcntl(int fd, int op, va_list arg) const;

	int dup(int oldfd);

	int dup2(int oldfd, int newfd);

	int pipe(int pipefd[2]);

	int chdir(const char* path);

	// Writes details about the process to the host
	void send_stats(uint snapshot, const char* state) const;

	[[nodiscard]]
	int isatty(int fd) const;

	int sigaction(int signum, const struct sigaction* act, struct sigaction* old_act);

	int sigprogmask(int how, const sigset_t* set, sigset_t* oldset);

	int getdents(int fd, void* buffer, size_t max_size, size_t* bytes_read) const;
};

#endif //INCLUDE_PROCESS_H
