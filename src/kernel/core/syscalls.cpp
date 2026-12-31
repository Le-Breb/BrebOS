#include "syscalls.h"
#include "syscall_numbers.h"
#include "interrupts.h"
#include "../processes/scheduler.h"
#include "system.h"
#include "PIC.h"
#include "../file_management/VFS.h"
#include "fb.h"
#include "GDT.h"
#include "stdarg.h"
#include "../file_management/FS.h"
#include "../network/HTTP.h"
#include "../network/Network.h"
#include <errno.h>
#include <bits/wint_t.h>
#include <tuple>
#include <utility>

#include "PIT.h"
#include "../misc/GDB.h"
#include "abi-bits/fcntl.h"
#include "abi-bits/wait.h"

#define MAX_SLEEP_MS 0x7FFFFFFF // ~25 days

template <typename... Types, std::size_t... Is>
static std::tuple<Types...> get_syscall_args_impl(const unsigned int* base, std::index_sequence<Is...>)
{
    return {(Types)base[Is]...};
}

template <typename... Types> requires (sizeof...(Types) <= 6)
static std::tuple<Types...> get_syscall_args(const cpu_state_t& cpu_state)
{
    const unsigned int* base = (const unsigned int*)&cpu_state + 1;
    return get_syscall_args_impl<Types...>(base, std::make_index_sequence<sizeof...(Types)>{});
}

Syscall::SyscallResult Syscall::get_pid(Process* p)
{
    p->cpu_state.eax = p->get_pid(); // Return PID

    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::sysconf(Process* p)
{
    // Stub: -EINVAL makes mlibc fall back to its own values
    p->cpu_state.eax = -EINVAL;
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::terminate_process(Process* p, int ret_val)
{
    p->terminate_with_value(ret_val);

    return SyscallResult::ScheduleExit;
}

[[noreturn]]
void Syscall::dispatcher(const cpu_state_t* cpu_state, const stack_state_t* stack_state)
{
    Process* p = Scheduler::get_running_process();

    const SyscallResult result = [&]()
    {
        // As syscalls are not concurrency-proof (yet ?), preemption is prevented by entering the kernel section.
        // Interrupt_timer still runs, but won't call schedule and simply resume this syscall.
        // This waits if another process is sleeping in the middle of a syscall
        const KernelSection section;

        // Update PCB
        p->cpu_state = *cpu_state;
        p->stack_state = *stack_state;

        switch (cpu_state->eax)
        {
            case SyscallNumber::TERMINATE_PROCESS:
            {
                const auto [ret_val] = get_syscall_args<int>(p->cpu_state);
                return terminate_process(p, ret_val);
            }
            case SyscallNumber::PRINTF:
            {
                const auto [str] = get_syscall_args<char*>(p->cpu_state);
                FB::write(str);
                return SyscallResult::ReturnToUser;
            }
            case SyscallNumber::GDB_NOTIFY_ELF:
            {
                const auto [path, load] = get_syscall_args<const char*, bool>(p->cpu_state);
                if (load)
                    GDB::get_instance()->load_elf(path);
                else
                    GDB::get_instance()->unload_elf(path);
                return SyscallResult::ReturnToUser;
            }
            case SyscallNumber::GET_PID:
                get_pid(p);
                return SyscallResult::ReturnToUser;
            case SyscallNumber::SHUTDOWN:
                System::shutdown();
            case SyscallNumber::SLEEP:
                return sleep(p);
            case SyscallNumber::MKDIR:
                return mkdir(&p->cpu_state);
            case SyscallNumber::TOUCH:
                return touch(p);
            case SyscallNumber::SYSCONF:
                return sysconf(p);
            case SyscallNumber::CLEAR_SCREEN:
                FB::clear_screen();
                return SyscallResult::ReturnToUser;
            case SyscallNumber::WAIT_PID:
                return wait_pid(p);
            case SyscallNumber::WGET:
                wget(&p->cpu_state);
                return SyscallResult::ReturnToUser;
            case SyscallNumber::STAT:
                return stat(p);
            case SyscallNumber::TCBSET:
                return tcbset(p);
            case SyscallNumber::EXECVE:
                return execve(p);
            case SyscallNumber::FEH:
                return feh(p);
            case SyscallNumber::LOCK_FLUSHING:
                FB::lock_flushing();
                return SyscallResult::ReturnToUser;
            case SyscallNumber::UNLOCK_FLUSHING:
                FB::unlock_flushing();
                return SyscallResult::ReturnToUser;
            case SyscallNumber::GET_SCREEN_DIMENSIONS:
                get_screen_dimensions(p);
                return SyscallResult::ReturnToUser;
            case SyscallNumber::LOAD_FILE:
                load_file(p);
                return SyscallResult::ReturnToUser;
            case SyscallNumber::WRITE:
                return write(p);
            case SyscallNumber::OPENDIR:
                return opendir(p);
            case SyscallNumber::FORK:
                p->cpu_state.eax = p->fork();
                return SyscallResult::ReturnToUser;
            case SyscallNumber::GET_FILE_SIZE:
            {
                const auto [path] = get_syscall_args<const char*>(p->cpu_state);
                const SharedPointer<Dentry> file = TRY_OR(VFS::browse_to(path), nullptr);
                p->cpu_state.eax = file && file->inode->size < UINT32_MAX ? (uint)file->inode->size : (uint)-1;
                return SyscallResult::ReturnToUser;
            }
            case SyscallNumber::OPEN:
                return open(p);
            case SyscallNumber::READ:
                return read(p);
            case SyscallNumber::CLOSE:
                return close(p);
            case SyscallNumber::LSEEK:
                return lseek(p);
            case SyscallNumber::FSTAT:
                return fstat(p);
            case SyscallNumber::KILL:
                return kill(p);
            case SyscallNumber::SIGNAL:
                return signal(p);
            case SyscallNumber::SIGNAL_RETURN:
                signal_return(p);
                return SyscallResult::ReturnToUser;
            case SyscallNumber::FCNTL:
                return fcntl(p);
            case SyscallNumber::DUP2:
                return dup2(p);
            case SyscallNumber::DUP:
                return dup(p);
            case SyscallNumber::PIPE:
                return pipe(p);
            case SyscallNumber::GETCWD:
                getcwd(p);
                return SyscallResult::ReturnToUser;
            case SyscallNumber::CHDIR:
                return chdir(p);
            case SyscallNumber::SIGPROCMASK:
                return sigprocmask(p);;
            case SyscallNumber::ISATTY:
                return isatty(p);
            case SyscallNumber::SIGACTION:
                return sigaction(p);
            case SyscallNumber::MMAP:
                return mmap(p);;
            case SyscallNumber::MPROTECT:
                return mprotect(p);
            case SyscallNumber::MUNMAP:
                return munmap(p);
            case SyscallNumber::GDB_UNLOAD_ELF:
            {
                const auto [path] = get_syscall_args<const char*>(p->cpu_state);
                GDB::get_instance()->unload_elf(path);
                return SyscallResult::ReturnToUser;
            }
            case SyscallNumber::GETDENTS:
                return getdents(p);
            case SyscallNumber::DEBUG_PRINT:
            {
                const auto [value] = get_syscall_args<uint>(p->cpu_state);
                FB::flush();
                printf_info("%d | 0x%x", value, value);
                return SyscallResult::ReturnToUser;
            }
            default:
                printf_error("Received unknown syscall id: 0x%x", cpu_state->eax);
                return SyscallResult::ReturnToUser;
        }
    }();

    switch (result)
    {
        case SyscallResult::Schedule:
            TRIGGER_TIMER_INTERRUPT
            Scheduler::resume_user_process(p);
        case SyscallResult::ReturnToUser:
            Scheduler::resume_user_process(p);
        case SyscallResult::ScheduleExit:
            TRIGGER_TIMER_INTERRUPT
    }
    irrecoverable_error("unreachable code reached");
}

Syscall::SyscallResult Syscall::wget(cpu_state_t* cpu_state)
{
    if (!Network::is_up())
    {
        cpu_state->eax = -ENETDOWN;
        return SyscallResult::ReturnToUser;
    }

    const auto [uri, hostname, port] = get_syscall_args<const char*, const char*, uint16_t>(*cpu_state);
    auto http = new HTTP{hostname, port};
    http->send_get(uri);
    cpu_state->eax = 0;

    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::mkdir(cpu_state_t* cpu_state)
{
    const auto [path] = get_syscall_args<const char*>(*cpu_state);
    cpu_state->eax = (uint)VFS::mkdir(path);

    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::touch(Process* p)
{
    const auto [path] = get_syscall_args<const char*>(p->cpu_state);
    p->cpu_state.eax = (uint)(VFS::touch(path, p->get_work_dir()) ? 1 : 0);

    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::lseek(Process* p)
{
    // Neither the offset nor the result fits in a register
    const auto [fd, offset_high, offset_low, new_offset, whence] =
        get_syscall_args<int, uint, uint, off_t*, int>(p->cpu_state);
    const auto offset = (off_t)((uint64_t)offset_high << 32 | offset_low);

    const off_t res = p->lseek(fd, offset, whence);
    if (res >= 0)
        *new_offset = res;
    p->cpu_state.eax = res < 0 ? (int)res : 0;
    return SyscallResult::ReturnToUser;
}

extern "C" const uint32_t SCREEN_WIDTH;
extern "C" const uint32_t SCREEN_HEIGHT;
Syscall::SyscallResult Syscall::feh(Process* p)
{
    // Gather args
    const auto [rgb, x, y] = get_syscall_args<unsigned char*, uint, uint>(p->cpu_state);

    if (x > SCREEN_WIDTH || y > SCREEN_HEIGHT)
    {
        p->cpu_state.eax = -EINVAL;
        return SyscallResult::ReturnToUser;
    }

    // Display image and set process asleep
    FB::draw_rgb(rgb, x, y);
    PIT::sleep(4000);

    return SyscallResult::Schedule;
}

Syscall::SyscallResult Syscall::get_screen_dimensions(Process* p)
{
    p->cpu_state.eax = SCREEN_WIDTH;
    p->cpu_state.edi = SCREEN_HEIGHT;

    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::load_file(Process* p)
{
    // Get path
    const auto [path, buffer] = get_syscall_args<const char*, void*>(p->cpu_state);

    // Get file
    const SharedPointer<Dentry> dentry = TRY_OR(VFS::browse_to(path), nullptr);
    if (!dentry)
    {
        p->cpu_state.eax = 0;
        return SyscallResult::ReturnToUser;
    }

    if (dentry->inode->size > UINT32_MAX) // Can't fit in the address space
    {
        p->cpu_state.eax = 0;
        return SyscallResult::ReturnToUser;
    }
    const uint size = (uint)dentry->inode->size;

    // Load file in user space
    const auto f = VFS::load_file(dentry->inode.get(), 0, size);
    if (!f)
    {
        p->cpu_state.eax = 0;
        return SyscallResult::ReturnToUser;
    }
    memcpy(buffer, f, size);

    // Write return values
    p->cpu_state.eax = 1;
    p->cpu_state.edi = size;

    delete[] (char*)f;

    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::write(Process* p)
{
    const auto [fd, buf, count] = get_syscall_args<int, void*, uint>(p->cpu_state);

    p->cpu_state.eax = p->write(fd, count, buf);
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::open(Process* p)
{
    const auto [pathname, flags, mode] = get_syscall_args<const char*, int, mode_t>(p->cpu_state);

    p->cpu_state.eax = p->open(pathname, flags, mode);
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::read(Process* p)
{
    const auto [fd, buf, len] = get_syscall_args<int, void*, uint>(p->cpu_state);

    p->cpu_state.eax = buf == nullptr ? -EFAULT : p->read(fd, buf, len);
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::close(Process* p)
{
    const auto [fd] = get_syscall_args<int>(p->cpu_state);

    p->cpu_state.eax = p->close(fd);
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::stat(Process* p)
{
    const auto [pathname, statbuf] = get_syscall_args<const char*, struct stat*>(p->cpu_state);

    p->cpu_state.eax = (uint)p->stat(pathname, statbuf);
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::fstat(Process* p)
{
    const auto [proc_fd, statbuf] = get_syscall_args<int, struct stat*>(p->cpu_state);

    p->cpu_state.eax = p->fstat(proc_fd, statbuf);
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::kill(Process* p)
{
    const auto [pid, signal] = get_syscall_args<int, int>(p->cpu_state);

    Process* proc = Scheduler::get_process(pid);
    p->cpu_state.eax = !proc ? -ESRCH : proc->kill(signal);

    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::signal(Process* p)
{
    const auto [signal, handler] = get_syscall_args<int, __sighandler>(p->cpu_state);

    // This syscall has no way to provide a sa_restorer, without which a custom handler can't return
    if (handler != SIG_DFL && handler != SIG_IGN)
    {
        p->cpu_state.eax = (uint)SIG_ERR;
        return SyscallResult::ReturnToUser;
    }

    p->cpu_state.eax = (uint)p->register_signal_handler(signal, handler);
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::signal_return(Process* p)
{
    p->signal_context_restore();
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::fcntl(Process* p)
{
    const auto [fd, op, arg] = get_syscall_args<int, int, va_list>(p->cpu_state);

    p->cpu_state.eax = p->fcntl(fd, op, arg);
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::dup(Process* p)
{
    const auto [fd] = get_syscall_args<int>(p->cpu_state);

    p->cpu_state.eax = p->dup(fd);
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::dup2(Process* p)
{
    const auto [oldfd, newfd] = get_syscall_args<int, int>(p->cpu_state);

    p->cpu_state.eax = p->dup2(oldfd, newfd);
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::pipe(Process* p)
{
    const auto [pipefd] = get_syscall_args<int*>(p->cpu_state);

    p->cpu_state.eax = p->pipe(pipefd);
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::getcwd(Process* p)
{
#define getcwd_ret_err(err) { p->cpu_state.eax = 0; p->cpu_state.edi = err; return SyscallResult::ReturnToUser;; }

    const auto [buf, size] = get_syscall_args<char*, size_t>(p->cpu_state);

    if (size == 0 || !buf)
        getcwd_ret_err(EINVAL)
    if (strlen(p->get_work_dir()) >= size) // >= because of the null terminator
        getcwd_ret_err(ERANGE)

    strcpy(buf, p->get_work_dir());
    p->cpu_state.eax = (int)buf;
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::chdir(Process* p)
{
    const auto [path] = get_syscall_args<const char*>(p->cpu_state);

    p->cpu_state.eax = p->chdir(path);
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::tcbset(Process* p)
{
    const auto [addr] = get_syscall_args<void*>(p->cpu_state);
    p->tls_base = addr;
    GDT::set_tls(addr);

    p->cpu_state.eax = TLS_ENTRY;
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::isatty(Process* process)
{
    const auto [fd] = get_syscall_args<int>(process->cpu_state);
    process->cpu_state.eax = process->isatty(fd);
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::sigaction(Process* p)
{
    const auto [signum, act, old_act] = get_syscall_args<int, const struct sigaction*, struct sigaction*>(p->cpu_state);

    p->cpu_state.eax = p->sigaction(signum, act, old_act);
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::sigprocmask(Process* p)
{
    const auto [how, set, oldset] = get_syscall_args<int, const sigset_t*, sigset_t*>(p->cpu_state);

    p->cpu_state.eax = p->sigprogmask(how, set, oldset);
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::mmap(Process* p)
{
	const auto [hint, size, prot, flags, fd, page_offset] =
		get_syscall_args<void*, size_t, int, int, int, uint>(p->cpu_state);
	const off_t offset = (off_t)page_offset * PAGE_SIZE; // Passed in pages, as a byte offset does not fit in a register

	int err = 0;
	const void* window = Memory::mmap(hint, size, prot, flags, fd, offset, err, p, true, true);

	p->cpu_state.eax = window ? (int)window : -err;
    return SyscallResult::ReturnToUser;
}

/** Checks whether userland is allowed to alter the mappings of a range: lower half, and no kernel mapping in it */
static bool is_user_range(const Process* p, const void* addr, size_t len)
{
	const auto uaddr = reinterpret_cast<uintptr_t>(addr);
	return uaddr < KERNEL_VIRTUAL_BASE && len <= KERNEL_VIRTUAL_BASE - uaddr &&
		p->memtree.is_range_user_accessible(uaddr, uaddr + len);
}

Syscall::SyscallResult Syscall::mprotect(Process* p)
{
	const auto [addr, len, prot] = get_syscall_args<void*, size_t, int>(p->cpu_state);

	p->cpu_state.eax = is_user_range(p, addr, len) ? Memory::mprotect(addr, len, prot, p) : -EACCES;
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::munmap(Process* p)
{
	const auto [addr, len] = get_syscall_args<void*, size_t>(p->cpu_state);

	p->cpu_state.eax = is_user_range(p, addr, len) ? Memory::munmap(addr, len, p) : -EINVAL;
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::execve(Process* p)
{
    const auto [path, argc, argv, envp] = get_syscall_args<char*, int, const char**, const char**>(p->cpu_state);

    if (Scheduler::execve(p, path, argc, argv, envp))
        return SyscallResult::ScheduleExit;

    p->cpu_state.eax = -1;
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::sleep(Process* p)
{
    // Duration, replaced with the time left upon return
    const auto [seconds, nanoseconds] = get_syscall_args<time_t*, long*>(p->cpu_state);

    // Round up: sleeping less than requested is not allowed
    const uint64_t duration_ms = (uint64_t)*seconds * 1000 + (*nanoseconds + 999999) / 1000000;
    const uint left_ms = PIT::sleep((uint)min(duration_ms, (uint64_t)MAX_SLEEP_MS));

    *seconds = left_ms / 1000;
    *nanoseconds = left_ms % 1000 * 1000000;
    p->cpu_state.eax = left_ms ? -EINTR : 0;

    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::opendir(Process* process)
{
    const auto [path] = get_syscall_args<const char*>(process->cpu_state);

    const int tmp_fd = process->open(path, O_RDONLY, 0777);
    if (tmp_fd < 0)
    {
        process->cpu_state.eax = tmp_fd;
        return SyscallResult::ReturnToUser;
    }

    const int sys_fd = process->proc_to_sys_fd(tmp_fd);
    if (sys_fd == -1)
    {
        printf_warn("%s: open succeeded but proc_to_sys_fd failed", __func__);
        process->kill(SIGTERM);
        return SyscallResult::ReturnToUser;
    }
    const auto sys_fi = VFS::file_descriptors[sys_fd];
    if (!sys_fi)
    {
        printf_warn("%s: No FileInterface matching sys_fd was found", __func__);
        process->kill(SIGTERM);
        return SyscallResult::ReturnToUser;
    }
    if (sys_fi->type != FileInterface::File)
    {
        printf_warn("%s: FileInterface is not of type File", __func__);
        process->kill(SIGTERM);
        return SyscallResult::ReturnToUser;
    }
    if (((File*)sys_fi.get())->inode->type == Inode::Dir)
    {
        process->cpu_state.eax = tmp_fd;
        return SyscallResult::ReturnToUser;
    }

    process->close(tmp_fd);
    process->cpu_state.eax = -ENOTDIR;
    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::getdents(Process* p)
{
    const auto [handle, buffer, max_size, bytes_read] = get_syscall_args<int, void*, size_t, size_t*>(p->cpu_state);

    p->cpu_state.eax = p->getdents(handle, buffer, max_size, bytes_read);

    return SyscallResult::ReturnToUser;
}

Syscall::SyscallResult Syscall::wait_pid(Process* p)
{
    const auto [waited_for_process, status, flags] = get_syscall_args<int, int*, int>(p->cpu_state);

    if (constexpr int supported_flags = WNOHANG; flags & ~supported_flags)
    {
        printf_warn("waitpid called with the following unsupported flags: 0x%x", flags & ~supported_flags);
        p->cpu_state.eax = -EINVAL;
        return SyscallResult::ReturnToUser;
    }

    p->cpu_state.eax = Scheduler::waitpid(p, waited_for_process, status, flags & WNOHANG);
    return SyscallResult::ReturnToUser;
}
