#include "process.h"

#include <kstring.h>

#include "ELFLoader.h"
#include "scheduler.h"
#include "../misc/HostLink.h"
#include "../core/memory/memory.h"
#include "../core/fb.h"
#include "../core/PIT.h"
#include "../file_management/VFS.h"
#include "../utils/comparison.h"
#include "errno.h"
#include <fcntl.h>

int Process::signal_default_action[HIGHEST_SIGNAL + 1] = {};

/** Change current pdt */
extern "C" void change_pdt_asm_(uint pdt_phys_addr);

/*Process* Process::from_binary(GRUB_module* module)
{
    uint mod_size = module->size;
    uint mod_code_pages = mod_size / PAGE_SIZE + ((mod_size % PAGE_SIZE) ? 1 : 0); // Num pages code spans over

    // Allocate process memory
    Process* proc = new Process();
    proc->stack_state.eip = 0;
    proc->num_pages = mod_code_pages;
    proc->pte = (uint*)malloc(mod_code_pages * sizeof(uint));

    // Allocate process code pages
    for (uint k = 0; k < mod_code_pages; ++k)
    {
        uint pe = get_free_pe();
        proc->pte[k] = pe;
        allocate_page_user(get_free_page(), pe);
    }


    uint proc_pe_id = 0;
    uint sys_pe_id = proc->pte[proc_pe_id];
    uint code_page_start_addr = module->start_addr + proc_pe_id * PAGE_SIZE;
    uint dest_page_start_addr =
        (sys_pe_id / PDT_ENTRIES) << 22 | (sys_pe_id % PDT_ENTRIES) << 12;

    // Copy whole pages
    for (; proc_pe_id < mod_size / PAGE_SIZE; ++proc_pe_id)
    {
        code_page_start_addr = module->start_addr + proc_pe_id * PAGE_SIZE;
        sys_pe_id = proc->pte[proc_pe_id];
        dest_page_start_addr = (sys_pe_id / PDT_ENTRIES) << 22 | (sys_pe_id % PDT_ENTRIES) << 12;
        memcpy((void*)dest_page_start_addr, (void*)(module->start_addr + code_page_start_addr),
               PAGE_SIZE);
    }
    // Handle data that does not fit a whole page. First copy the remaining bytes then fill the rest with 0
    memcpy((void*)dest_page_start_addr, (void*)code_page_start_addr, mod_size % PAGE_SIZE);
    memset((void*)(dest_page_start_addr + mod_size % PAGE_SIZE), 0, PAGE_SIZE - mod_size % PAGE_SIZE);

    return proc;
}*/

Process::~Process()
{
    if (!(flags & P_TERMINATED))
    {
        printf_error("%s: Process %u is not terminated", __PRETTY_FUNCTION__, pid);
        return;
    }

    memtree.free_all(this);

    for (const auto& file_desc : file_descriptors)
        if (file_desc)
            irrecoverable_error("Freeing a process which has open file descriptors");

    for (const auto& sa : oldact)
        delete sa;

    if (children.size() && !exec_running())
        irrecoverable_error("Freeing a process that has children");

    Memory::freea(page_tables);
    Memory::freea(pdt);

    delete[] work_dir;

    //printf_info("Process %u exited with code %d", pid, ret_val);
}

Process::Process(const string& bin_path, uint lowest_free_pe, Memory::page_table_t* page_tables,
                 Memory::pdt_t* pdt, stack_state_t* stack_state, uint priority, pid_t pid, pid_t ppid, Elf32_Addr k_stack_top) :
    quantum(0), priority(priority),
    pid(pid), ppid(ppid), k_stack_top(k_stack_top), flags(P_NONE),
    lowest_free_pe(lowest_free_pe),
    bin_path(bin_path),
    page_tables(page_tables),
    pdt(pdt)
{
    memcpy(&this->stack_state, stack_state, sizeof(stack_state_t));
    memcpy(signal_action, signal_default_action, sizeof(signal_action));

    int tty_opening_err;
    if (FileInterface* stdin = VFS::open_tty(TTY::Target::STDOUT, tty_opening_err))
        file_descriptors[0] = new file_descriptor(0, stdin->fd);
    if (FileInterface* stdout = VFS::open_tty(TTY::Target::STDOUT, tty_opening_err))
        file_descriptors[1] = new file_descriptor(1, stdout->fd);
    if (FileInterface* stderr = VFS::open_tty(TTY::Target::STDERR, tty_opening_err))
        file_descriptors[2] = new file_descriptor(2, stderr->fd);

    for (int i = 2; i >= 0; i--)
        if (file_descriptors[i] == nullptr)
            lowest_free_fd = i;

    PathView::Component file_name{};
    work_dir = is_kernel_process() ? nullptr : std::move(VFS::get_file_parent_dentry(bin_path.c_str(), file_name)).expect()->get_absolute_path();

    for (int i = 0; i < HIGHEST_SIGNAL; i++)
        signal_action[i] = SIG_DFL;

    signals_contexts.push({{}, {}, sigset_t{}}); // By default, no signal is blocked
    signal_top_level_block_mask = &signals_contexts.peek()->blocked_mask;
}

void Process::release()
{
    if (!is_terminated())
        irrecoverable_error("%s called though process is not terminated (pid: %d)", __PRETTY_FUNCTION__, pid);

    // Close open file descriptors
    for (const auto& file_desc : file_descriptors)
    {
        if (!file_desc)
            continue;
        close(file_desc->fd);
    }
}

int Process::get_free_fd()
{
    if (lowest_free_fd == MAX_FD_PER_PROCESS)
        return -1;


    if (file_descriptors[lowest_free_fd])
        irrecoverable_error("%s: fd lowest_free_id is not free", __func__);
    int ret = lowest_free_fd++; // ++ so that fd is not reserved (of course this is not concurrency compliant...)
    while (lowest_free_fd < MAX_FD_PER_PROCESS && file_descriptors[lowest_free_fd]) lowest_free_fd++;

    return ret;
}

void Process::release_fd(int fd)
{
    delete file_descriptors[fd];
    file_descriptors[fd] = nullptr;
    lowest_free_fd = min(lowest_free_fd, fd);
}

pid_t Process::get_pid() const
{
    return pid;
}

const char* Process::get_name() const
{
    return is_kernel_process() ? kernel_name.c_str() : bin_path.c_str();
}

bool Process::is_kernel_process() const
{
    return bin_path.empty();
}

void Process::terminate_with_value(int ret_val)
{
    flags |= P_TERMINATED;
    this->ret_status = (ret_val & 0xFF) << 8; // Cf. wait.h
    Scheduler::get_process(ppid)->kill(SIGCHLD);
}

void Process::terminate_with_signal(int ret_sig)
{
    flags |= P_TERMINATED;
    this->ret_status = ret_sig & 0x7F; // Cf. wait.h
    Scheduler::get_process(ppid)->kill(SIGCHLD);
}

uint Process::new_proc_mapping(uint start_page, uint num_pages, const Process* target_process, bool force_write) const
{
    // Get free pages
    const uint map_pte_id = Memory::get_contiguous_pages(num_pages, Memory::DEFAULT_HINT_INFO, page_tables, lowest_free_pe);
    if (map_pte_id == -1U)
        return -1U;; // Not enough contiguous pages to perform mapping

    // Allocate in those pages, mapping them to target pages
    for (uint i = 0; i < num_pages; i++)
    {
        const uint target_pte = PTE(target_process->page_tables, start_page + i) | (force_write ? PAGE_WRITE : 0);
        update_pte(map_pte_id + i, PTE_FRAME(target_pte), PTE_FLAGS(target_pte), true);
    }

    return map_pte_id;
}

void Process::remove_page_mapping(uint page_id) const
{
    const uint pte = PTE(page_tables, page_id);
    if (!pte || !(pte & PAGE_PRESENT))
        irrecoverable_error("%s: page is not allocated", __PRETTY_FUNCTION__);
    update_pte(page_id, 0, false);
}

void Process::set_flag(uint flag)
{
    flags |= flag;
}

const char* Process::get_work_dir() const
{
    return work_dir;
}

bool Process::is_terminated() const
{
    return flags & P_TERMINATED;
}

bool Process::is_waiting_key() const
{
    return flags & P_WAITING_KEY;
}

bool Process::is_waiting_program() const
{
    return flags & P_WAITING_PROCESS;
}

bool Process::is_waiting_rw() const
{
    return flags & P_WAITING_RW;
}

bool Process::is_sleeping() const
{
    return flags & P_SLEEPING;
}

bool Process::is_zombie() const
{
    return flags & P_ZOMBIE;
}

bool Process::exec_running() const
{
    return flags & P_EXEC;
}

int Process::get_ret_status() const
{
    return ret_status;
}

void Process::init()
{
    signal_default_action[SIGHUP] = SIGDISP_TERM;
    signal_default_action[SIGINT] = SIGDISP_TERM;
    signal_default_action[SIGQUIT] = SIGDISP_CORE;
    signal_default_action[SIGILL] = SIGDISP_CORE;
    signal_default_action[SIGTRAP] = SIGDISP_CORE;
    signal_default_action[SIGABRT] = SIGDISP_CORE;
    signal_default_action[SIGBUS] = SIGDISP_CORE;
    signal_default_action[SIGFPE] = SIGDISP_CORE;
    signal_default_action[SIGKILL] = SIGDISP_TERM;
    signal_default_action[SIGUSR1] = SIGDISP_TERM;
    signal_default_action[SIGSEGV] = SIGDISP_CORE;
    signal_default_action[SIGUSR2] = SIGDISP_TERM;
    signal_default_action[SIGPIPE] = SIGDISP_TERM;
    signal_default_action[SIGALRM] = SIGDISP_TERM;
    signal_default_action[SIGTERM] = SIGDISP_TERM;
    signal_default_action[SIGSTKFLT] = SIGDISP_TERM;
    signal_default_action[SIGCHLD] = SIGDISP_IGN;
}

void Process::copy_page_to_other_process(Process* other, uint page_id, Memory::AddressSpaceBridge& bridge) const
{
    if (!PTE(page_tables, page_id))
        return;

    const uintptr_t addr = PAGE_ADDR(page_id);
    const Memory::allocation alloc = memtree.get_addr_alloc(addr).expect("%s: memtree.get_addr_alloc failed", __func__);
    const Memory::hint_info hint_info{addr, true};
    if (!Memory::sbrk(1, alloc.page_info, hint_info, other))
        irrecoverable_error("%s: sbrk failed", __func__);
    ELFTools::Lptr((void*)addr, &bridge).memcpy((void*)addr, PAGE_SIZE);
}

void Process::copy_page_to_other_process_shared(const Process* other, uint page_id, bool update_cache) const
{
    const auto pte = PTE(page_tables, page_id);

    // For frameless entries (lazy zero, not yet loaded file page), simply copy the entry
    if (pte & (PAGE_LAZY_ZERO | PAGE_FILE_BACKED))
    {
        other->update_pte(page_id, pte, false);
        return;
    }

    // Page cache frame: either a MAP_SHARED page, which must stay shared, or a MAP_PRIVATE page not written yet, which
    // is read-only (a private write copies the frame). Either way, map the same frame with the same flags. Copying
    // PAGE_WRITE is fine: a writable cache page is always dirty, and the sync will write-protect the child's PTE as
    // well, as update_pte references it in the page's rmap
    if (Memory::frame_cache_page[PTE_FRAME(pte)])
    {
        other->update_pte(page_id, PTE_FRAME(pte), PTE_FLAGS(pte), false);
        return;
    }

    // Remove write permission in current process, as we cannot write to the page anymore since it is shared
    // Mark page as COW in current and other process
    const bool write = pte & PAGE_WRITE || pte & PAGE_COW;
    const uint pte_val = (pte | (write ? PAGE_COW : 0)) & ~PAGE_WRITE;
    if (PTE_FLAGS(pte_val) != PTE_FLAGS(pte)) // Update current process page table if flags changed
        update_pte(page_id, PTE_FRAME(pte_val), PTE_FLAGS(pte_val), update_cache);
    other->update_pte(page_id, PTE_FRAME(pte_val), PTE_FLAGS(pte_val), false);
}

pid_t Process::fork()
{
    const pid_t child_pid = Scheduler::get_free_pid();
    if (child_pid == MAX_PROCESSES)
        return -1; // No PID available

    // Allocate PDT and page tables
    auto child_page_tables = (Memory::page_table_t*)Memory::calloca(768, sizeof(Memory::page_table_t), true);
    auto child_pdt = (Memory::pdt_t*)Memory::calloca(1, sizeof(Memory::pdt_t), false);

    // Creat child process
    auto child = new Process(bin_path, lowest_free_pe, child_page_tables, child_pdt, &stack_state, priority, child_pid,
                             pid, k_stack_top);

    // Copy PCB
    child->cpu_state = cpu_state;
    child->k_stack_state = k_stack_state;
    child->k_cpu_state = k_cpu_state;
    child->quantum = quantum;
    child->flags = flags & ~P_SYSCALL_INTERRUPTED;
    child->tls_base = tls_base;
    ::free(child->work_dir);
    child->work_dir = work_dir ? strdup(work_dir) : nullptr;

    child->memtree = memtree;

    uint page_id_off = 0;
    for (uint i = 0; i < 768 - (PROCESS_N_STACKS_PAGES + PT_ENTRIES - 1) / PT_ENTRIES; i++)
    {
        if (pdt->entries[i])
        {
            for (uint j = 0; j < PT_ENTRIES; j++)
            {
                if (page_tables[i].entries[j])
                    copy_page_to_other_process_shared(child, page_id_off + j, false);
            }
        }
        page_id_off += PT_ENTRIES;
    }
    // Some PTE may have been updated by copy_page_to_other_process_shared, with update_cache = false for performance.
    // Cache still needs to be updated, so we do it all at once with a full TLB flush
    Memory::reload_cr3_asm();

    for (uint i = 768 - (PROCESS_N_STACKS_PAGES + PT_ENTRIES - 1) / PT_ENTRIES; i < 768 ; i++)
    {
        if (pdt->entries[i])
        {
            for (uint j = 0; j < PT_ENTRIES; j++)
            {
                const uint parent_pte = page_tables[i].entries[j];
                if (!parent_pte)
                    continue;

                // Allocate a new frame with the same flags
                child->update_pte(i * PT_ENTRIES + j, parent_pte & PAGE_BREBOS_MANAGED_FLAGS, false);
            }
        }
    }

    Memory::AddressSpaceBridge bridge(this, child);
    const void* stacks_start_addr = (void*)(KERNEL_VIRTUAL_BASE - PAGE_SIZE * PROCESS_N_STACKS_PAGES);
    ELFTools::Lptr(stacks_start_addr, &bridge).memcpy(stacks_start_addr, PROCESS_N_STACKS_PAGES * PAGE_SIZE);

    // Set child PDT: user PDEs have been set by update_page while mapping the child's pages above. Only share kernel ones
    memcpy(child_pdt->entries + 768, pdt->entries + 768, sizeof(uint) * (PDT_ENTRIES - 768));

    // Copy file descriptors
    for (uint i = 0; i < MAX_FD_PER_PROCESS; i++)
    {
        if (file_descriptors[i] == nullptr)
            continue;
        const file_descriptor* fd = file_descriptors[i];
        file_descriptor*& child_fd = child->file_descriptors[i];
        if (child_fd)
            child->close(child_fd->fd);
        child_fd = new file_descriptor(fd->fd, fd->sys_fd, fd->clo_exec);
    }
    child->lowest_free_fd = lowest_free_fd;

    // Copy signal state
    memcpy(child->signal_action, signal_action, sizeof(signal_action));
    child->pending_signals = {}; // Reset pending signals (cf. man 2 fork)
    child->signals_contexts.peek()->blocked_mask = *signal_top_level_block_mask;
    for (int i = 0 ; i < HIGHEST_SIGNAL + 1; i++)
    {
        if (oldact[i])
            child->oldact[i] = new struct sigaction(*oldact[i]);
    }

    Scheduler::set_process_ready(child);
    HostLink::printf(HostLink::Channel::Process, "fork pid=%d ppid=%d", child->pid, pid);

    children.add(child->pid);
    child->cpu_state.eax = 0; // Fork returns 0 in child process
    return child->pid;
}

void Process::send_stats(uint snapshot, const char* state) const
{
    // Physical memory of the user address space. Kernel processes do not have one
    uint resident = 0, shared = 0;
    for (uint i = 0; !is_kernel_process() && i < 768; i++)
    {
        if (!pdt->entries[i])
            continue;
        for (const uint pte : page_tables[i].entries)
        {
            if (!(pte & PAGE_PRESENT))
                continue;
            resident++;
            if (Memory::frame_rc[PTE_FRAME(pte)] > 1 || Memory::frame_cache_page[PTE_FRAME(pte)])
                shared++;
        }
    }

    uint num_fds = 0;
    for (const auto* fd : file_descriptors)
        num_fds += fd != nullptr;

    // bin goes last as it may contain spaces
    HostLink::printf(HostLink::Channel::Stat,
        "proc snap=%u pid=%d ppid=%d state=%s cpu_us=%llu virt_kb=%u res_kb=%u shared_kb=%u fds=%u bin=%s",
        snapshot, pid, ppid, state, PIT::cycles_to_us(cpu_cycles), is_kernel_process() ? 0 : memtree.get_total_size() / 1024,
        resident * (PAGE_SIZE / 1024), shared * (PAGE_SIZE / 1024), num_fds,
        get_name());
}

void Process::update_pte(uint pte, uint frame_id, uint flags, bool update_cache) const
{
    Memory::page_table_t* pt = CORRECT_PT_FOR_HIGHER_HALF(page_tables, PAGE_ADDR(pte));
    Memory::update_page(pte, pdt, pt, frame_id, flags, update_cache);
}

void Process::update_pte(uint pte, uint flags, bool update_cache) const
{
    Memory::page_table_t* pt = CORRECT_PT_FOR_HIGHER_HALF(page_tables, PAGE_ADDR(pte));
    Memory::update_page(pte, pdt, pt, flags, update_cache);
}

void Process::execve_transfer(Process* proc)
{
    proc->flags = flags & ~P_SYSCALL_INTERRUPTED;
    for (const auto& child : children)
        proc->children.add(child);
    for (const auto& val : values_to_write)
        proc->values_to_write.add(val);
    proc->pid = pid;
    exec_replacement = proc;
    proc->is_waiting_for_any_child_to_terminate = is_waiting_for_any_child_to_terminate;
    proc->is_waited_by_parent = is_waited_by_parent;

    // Transfer file descriptors that are not marked to close-on-exec
    for (int i = 0; i < MAX_FD_PER_PROCESS; i++)
    {
        file_descriptor* fd = file_descriptors[i];
        if (fd == nullptr)
            continue;

        if (fd->clo_exec)
            close(fd->fd);
        else
        {
            // Close already opened FD (typically for stdin/out/err)
            if (proc->file_descriptors[i] != nullptr)
                proc->close(i);
            proc->file_descriptors[i] = fd;
            file_descriptors[i] = nullptr;
        }
    }
    // Update proc->lowest_free_fd
    proc->lowest_free_fd = MAX_FD_PER_PROCESS;
    for (int i = MAX_FD_PER_PROCESS - 1; i >= 0; i--)
    {
        if (proc->file_descriptors[i] == nullptr)
            proc->lowest_free_fd = i;
    }

    // Copy work dir
    ::free(proc->work_dir);
    proc->work_dir = nullptr;
    if (work_dir)
        proc->work_dir = strdup(work_dir);

    // Copy signal state
    memcpy(proc->signal_action, signal_action, sizeof(signal_action));
    proc->pending_signals = pending_signals;
    proc->signals_contexts.peek()->blocked_mask = *signal_top_level_block_mask;
    for (int i = 0 ; i < HIGHEST_SIGNAL + 1; i++)
    {
        if (oldact[i])
            proc->oldact[i] = new struct sigaction(*oldact[i]);
    }

    // Reset custom signal handlers to default. Ignored or defaulted signals remain untouched (cf man 2 execve)
    for (auto& sighandler : proc->signal_action)
    {
        if (sighandler != SIG_ERR && sighandler != SIG_DFL && sighandler != SIG_IGN)
            sighandler = SIG_DFL;
    }
}

int Process::open(const char* pathname, int flags, mode_t mode)
{
    int fd = get_free_fd();
    if (fd == -1)
        return -EMFILE; // No more file descriptors available for current process

    int err;
    if (auto sys_fd = VFS::open_file(pathname, flags, mode, err, work_dir))
    {
        // OK
        file_descriptors[fd] = new file_descriptor {fd, sys_fd->fd};
        return fd;
    }

    // Error
    release_fd(fd);
    return err;
}

int Process::open(const SharedPointer<Dentry>& dentry, int flags, mode_t mode)
{
    int fd = get_free_fd();
    if (fd == -1)
        return -EMFILE; // No more file descriptors available for current process

    int err;
    if (auto sys_fd = VFS::open_file(dentry, flags, mode, err))
    {
        // OK
        file_descriptors[fd] = new file_descriptor {fd, sys_fd->fd};
        return fd;
    }

    // Error
    release_fd(fd);
    return err;
}

int Process::read(int fd, void* buf, size_t count) const
{
    auto sys_fd = proc_to_sys_fd(fd);
    if (sys_fd == -1)
        return -EBADF; // File descriptor not found

    return VFS::read(sys_fd, count, buf);
}

int Process::write(int fd, uint count, void* buf) const
{
    auto sys_fd = proc_to_sys_fd(fd);
    if (sys_fd == -1)
        return -EBADF; // File descriptor not found

    return VFS::write(sys_fd, buf, count);
}

int Process::fstat(int fd, struct stat* statbuf) const
{
    auto sys_fd = proc_to_sys_fd(fd);
    if (sys_fd == -1)
        return -EBADF; // File descriptor not found

    return VFS::fstat(sys_fd, statbuf);
}

int Process::stat(const char* pathname, struct stat* statbuf) const
{
    int open_err;
    FileInterface* sys_fd = VFS::open_file(pathname, O_RDONLY, 0, open_err, work_dir);
    if (sys_fd == nullptr)
        return open_err;
    int res = VFS::fstat(sys_fd->fd, statbuf);
    VFS::close(sys_fd->fd);
    return res;
}

int Process::close(int fd)
{
    int sys_fd = proc_to_sys_fd(fd);
    if (sys_fd == -1)
        return -EBADF; // File descriptor not found

    release_fd(fd);
    if (const int err = VFS::close(sys_fd); err < 0)
        return err; // Propagate error from VFS

    return 0; // Success
}

off_t Process::lseek(int fd, off_t offset, int whence) const
{
    int sys_fd = proc_to_sys_fd(fd);
    if (sys_fd == -1)
        return -EBADF; // File descriptor not found

    return VFS::lseek(sys_fd, offset, whence);
}

int Process::proc_to_sys_fd(int fd) const
{
    if (fd >= 0 && fd < MAX_FD_PER_PROCESS && file_descriptors[fd])
    {
        const FileInterface* sys_fd = VFS::file_descriptors[file_descriptors[fd]->sys_fd].get();
        if (!sys_fd)
            irrecoverable_error("Dangling process file descriptor");
        return sys_fd->fd; // Return system file descriptor
    }

    return -1;
}

constexpr const char* sig_names[] = {
    "SIGNULL",
    "SIGHUP",
    "SIGINT",
    "SIGQUIT",
    "SIGILL",
    "SIGTRAP",
    "SIGABRT",
    "SIGBUS",
    "SIGFPE",
    "SIGKILL",
    "SIGUSR1",
    "SIGSEGV",
    "SIGUSR2",
    "SIGPIPE",
    "SIGALRM",
    "SIGTERM",
    "SIGSTKFLT",
    "SIGCHLD",
};

constexpr const char* sig_to_sig_name(int sig)
{
    if (sig >= 0 && sig < (int)(sizeof(sig_names) / sizeof(sig_names[0])))
        return sig_names[sig];
    return "UNKNOWN";
}

int Process::kill(int signal)
{
    if (signal == SIGCANCEL)
    {
        printf_warn("%s: Signal SIGCANCEL is not supported yet, failing", __PRETTY_FUNCTION__);
        kill(SIGQUIT);
        return -1;
    }
    if (signal == 0)
        return 0; // Only checks that the process exists, which the caller did
    if (signal < 0 || signal > HIGHEST_SIGNAL)
    {
        printf_warn("%s: Signal %d is not supported yet, ignoring it", __PRETTY_FUNCTION__, signal);
        return -EINVAL;
    }
    
    const auto signo = signal - 1;
    pending_signals.__sig[signo / (8  * sizeof(unsigned long))] |= 1UL << (signo % (8 * sizeof(unsigned long)));

    if (has_deliverable_signal())
        Scheduler::wake_up(this); // WaitQueue::wait will return -EINTR

    return 0;
}

bool Process::has_deliverable_signal()
{
    const sigset_t& blocked = signals_contexts.peek()->blocked_mask;
    constexpr int bits = 8 * sizeof(unsigned long);

    for (int signal = 1; signal <= HIGHEST_SIGNAL; signal++)
    {
        const int group = (signal - 1) / bits;
        const unsigned long mask = 1UL << ((signal - 1) % bits);

        if (!(pending_signals.__sig[group] & ~blocked.__sig[group] & mask))
            continue; // Not pending, or blocked
        if (signal_action[signal] == SIG_IGN)
            continue;
        if (signal_action[signal] == SIG_DFL && signal_default_action[signal] == SIGDISP_IGN)
            continue;
        return true;
    }

    return false;
}

__sighandler Process::register_signal_handler(int signal, __sighandler handler)
{
    if (signal < 1 || signal > HIGHEST_SIGNAL || signal == SIGKILL) // SIGKILL can't be caught nor ignored
        return SIG_ERR;

    auto prev = signal_action[signal];
    if (handler == SIG_IGN)
        signal_action[signal] = SIG_IGN;
    else if (handler == SIG_DFL)
        signal_action[signal] = SIG_DFL;
    else
        signal_action[signal] = handler;

    return prev;
}

void Process::signal_context_save(int signal)
{
    if (!signals_contexts.push({cpu_state, stack_state, oldact[signal]->sa_mask}))
    {
        printf_warn("%s: maximum number of concurrent signals reached", __PRETTY_FUNCTION__);
        kill(SIGQUIT);
    }
}

void Process::signal_context_restore()
{
    if (signals_contexts.get_size() <= 1) // Only the base context is left: we are not in a signal handler
    {
        kill(SIGSEGV);
        return;
    }

    const auto context = signals_contexts.pop();

    if (!context)
        irrecoverable_error("%s: no signal context to restore", __PRETTY_FUNCTION__);
    cpu_state = context->cpu_state;
    stack_state = context->stack_state;
}

int Process::fcntl(int fd, int op, va_list arg) const
{
    int sys_fd = proc_to_sys_fd(fd);
    if (sys_fd == -1)
        return -EBADF; // File descriptor not found

    switch(op)
    {
        case F_GETFL:
            return VFS::file_descriptors[sys_fd]->flags;
        case F_SETFL:
        {
            int flags = va_arg(arg, int);
            // man page indicates only those flags can be affected bby SETFL
            constexpr int flags_mask = (O_APPEND /*O_ASYNC, O_DIRECT, O_NOATIME,*/ | O_NONBLOCK);
            flags &= flags_mask;
            VFS::file_descriptors[sys_fd]->flags &= ~flags_mask;
            VFS::file_descriptors[sys_fd]->flags |= flags;
            return 0;
        }
        case F_SETFD:
        {
            int flags = va_arg(arg, int);
            file_descriptors[fd]->clo_exec = flags & FD_CLOEXEC;
            return 0;
        }
        default:
            return -EINVAL; // op not supported
    }
}

int Process::dup(int oldfd)
{
    int sys_fd = proc_to_sys_fd(oldfd);
    if (sys_fd == -1)
        return -EBADF;

    int newfd = get_free_fd();
    if (newfd == -1)
        return -EMFILE;

    file_descriptors[newfd] = new file_descriptor{newfd, sys_fd, false};
    return newfd;
}

int Process::dup2(int oldfd, int newfd)
{
    int sys_fd = proc_to_sys_fd(oldfd);
    if (sys_fd == -1 || newfd < 0 || newfd >= MAX_FD_PER_PROCESS)
        return -EBADF;

    if (oldfd == newfd)
        return newfd;

    if (file_descriptors[newfd] != nullptr)
        close(newfd);

    file_descriptors[newfd] = new file_descriptor{newfd, sys_fd, false};
    while (lowest_free_fd < MAX_FD_PER_PROCESS && file_descriptors[lowest_free_fd] != nullptr) lowest_free_fd++;

    return newfd;
}

int Process::pipe(int pipefd[2])
{
    int rfd = get_free_fd();
    if (rfd == -1)
        return -EMFILE;
    int wfd = get_free_fd();
    if (wfd == -1)
    {
        release_fd(rfd);
        return -EMFILE;
    }

    int sys_pipefd[2];
    int status = VFS::pipe(sys_pipefd);
    if (status != 0)
    {
        release_fd(rfd);
        release_fd(wfd);
        return status;
    }

    file_descriptors[rfd] = new file_descriptor(rfd, sys_pipefd[0]);
    file_descriptors[wfd] = new file_descriptor(wfd, sys_pipefd[1]);

    pipefd[0] = rfd;
    pipefd[1] = wfd;

    return 0;
}

int Process::chdir(const char* path)
{
    const auto dir = TRY_OR_RETURN(VFS::browse_to(path), -ENOENT);
    if (dir->inode->type != Inode::Dir)
        return -ENOTDIR;

    delete[] work_dir;
    work_dir = dir->get_absolute_path();

    return 0;
}

int Process::isatty(int fd) const
{
    const int sys_fd = proc_to_sys_fd(fd);
    if (sys_fd == -1)
        return -EBADF; // File descriptor not found

    return VFS::isatty(sys_fd);
}

int Process::sigaction(int signum, const struct sigaction* act, struct sigaction* old_act)
{
    if (signum < 1 || signum > HIGHEST_SIGNAL)
    {
        if (signum == SIGCANCEL)
        {
            if (old_act)
                irrecoverable_error("%s: SIGCANCEL with non-null old_act is not supported", __func__);
            // Silently skip the request
            // For now that signal is not supported, but this returns avoid early failures
            // An error is raised in @kill if the signal is actually used though
            return 0;
        }
        printf_warn("%s: Signal not supported (signum (%d) not in [1, %d])",  __PRETTY_FUNCTION__, signum, HIGHEST_SIGNAL);
        return -EINVAL;
    }

    if (!act) // Query only
    {
        if (old_act)
        {
            *old_act = oldact[signum] ? *oldact[signum] : (struct sigaction){};
            old_act->sa_handler = signal_action[signum];
        }
        return 0;
    }

    // Without a restorer, a custom handler can't return
    if (!(act->sa_flags & SA_RESTORER) && act->sa_handler != SIG_DFL && act->sa_handler != SIG_IGN)
        return -EINVAL;

    // Ensure there are no flags
    constexpr auto supported_flags = SA_RESTORER;
    if ((act->sa_flags & ~supported_flags) != 0)
    {
        printf_warn("%s: sa_flags contains the (yet) following unsupported bits: '0x%x'", __func__, (int)(act->sa_flags & ~supported_flags));
        return -EINVAL;
    }
    // Ensure mask is empty
    const bool mask_is_zeroed = *(char*)&act->sa_mask == '\0' &&
        !memcmp(&act->sa_mask, (char*)(&act->sa_mask) + 1, sizeof(act->sa_mask) - 1);
    if (!mask_is_zeroed)
    {
        printf_warn("%s: sa_mask not empty, not supported yet", __func__);
        return -EINVAL;
    }

    // Register signal new action
    auto prev = register_signal_handler(signum, act->sa_handler);

    if (prev == SIG_ERR)
        return -EINVAL;

    struct sigaction* sig_old_act = oldact[signum];
    if (!oldact[signum]) // If no oldact for current signal, build one
    {
        oldact[signum] = new struct sigaction();
        sig_old_act = oldact[signum];
        sig_old_act->sa_handler = prev;
        sig_old_act->sa_restorer = nullptr;
        sig_old_act->sa_flags = SA_RESTORER;
    }
    if (old_act)
        *old_act = *sig_old_act;
    *oldact[signum] = *act;

    return 0;
}

int Process::sigprogmask(int how, const sigset_t* set, sigset_t* oldset)
{
    auto context = signals_contexts.peek();
    if (!context)
        irrecoverable_error("sigprocmask: no current signal context");

    const sigset_t old_mask = context->blocked_mask;
    if (set)
    {
        for (uint i = 0; i < sizeof(set->__sig) / sizeof(set->__sig[0]); i++)
        {
            switch (how)
            {
                case SIG_SETMASK:
                    context->blocked_mask.__sig[i] = set->__sig[i];
                    break;
                case SIG_BLOCK:
                    context->blocked_mask.__sig[i] |= set->__sig[i];
                    break;
                case SIG_UNBLOCK:
                    context->blocked_mask.__sig[i] &= ~set->__sig[i];
                    break;
                default:
                    return -EINVAL;
            }
        }
    }
    if (oldset)
        *oldset = old_mask;

    return 0;
}

int Process::getdents(int fd, void* buffer, size_t max_size, size_t* bytes_read) const
{
    const int sys_fd = proc_to_sys_fd(fd);

    if (sys_fd == -1)
        return -EBADF;

    return VFS::getdents(sys_fd, buffer, max_size, bytes_read);
}
