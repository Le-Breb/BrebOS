# BrebOS roadmap

Written 2026-12-26.

**Main goal: self-hosting.** Run gcc inside BrebOS, then compile the kernel inside BrebOS and boot the result.
TCP, sockets, threads and multi-core are not needed for that: they are side quests.

## Main path

### 1. Wait queues and scheduler cleanup
Key presses, pipes, sleep, `waitpid` and disk I/O each have their own path in the scheduler. Replace them with one
generic "sleep on this / wake this" mechanism. TTY reads, sockets, `poll` and futexes will all use it.
- [x] Generic wait queue, with optional timeout
- [x] Move existing waits to it (key, pipe read/write, sleep, `waitpid`, I/O sleep)
- [x] Let signals interrupt a sleep
- [x] First new user: blocking `TTY::read`, one key at a time until step 3

### 2. Time
- [ ] Read the CMOS RTC at boot
- [ ] `clock_gettime` (mlibc's `ClockGet` is a stub)
- [ ] Inode timestamps, read from and written to FAT. `make` relies on mtimes
- [ ] Optional: NTP

### 3. Terminal and interactive shell
- [ ] TTY line editing and echo, `read(0)`
- [ ] termios (`tcgetattr`/`tcsetattr`), window size, `ioctl`
- [ ] ANSI escape sequences needed by editors
- [ ] Interactive shell: busybox ash (or 42sh)
- [ ] Job control: process groups, sessions, Ctrl-C/Ctrl-Z. `HIGHEST_SIGNAL` is 17, SIGTSTP and SIGWINCH are above

### 4. Files and file systems
- [ ] `unlink`, `rmdir`, `rename` (must update the inode cache)
- [ ] `access`, `ftruncate`, `openat`, `O_EXCL` (needed by `mkstemp`)
- [ ] `pread`/`pwrite` with a non-zero offset
- [ ] tmpfs, mounted on `/tmp`
- [ ] ext2. FAT can't create names beyond 8.3, and 72 kernel source files exceed that. Preferred over FAT LFN writing
- [ ] Raise limits: 20 fds per process, 100 fds system-wide, 32 PIDs

### 5. Porting tools
- [ ] strace over HostLink
- [ ] mlibc stubs return `ENOSYS` instead of aborting the program
- [ ] Bad user pointers in syscalls return `EFAULT` instead of killing the process

### 6. First ports
- [ ] A small text editor
- [ ] `make`
- [ ] `nasm`
- [ ] tcc, as a warm-up before gcc

### 7. gcc
Built on Linux to run on BrebOS and target BrebOS (host = target = `i686-brebos`).
- [ ] binutils: `as` and `ld`
- [ ] GMP, MPFR, MPC
- [ ] `cc1` and the `gcc` driver: C hello world
- [ ] `cc1plus`: C++ hello world, then a program using the STL

`cc1plus` is about 45 MB (measured on the x86-64 cross build), plus its heap.

### 8. BrebOS builds BrebOS
- [ ] Page cache eviction, for long builds
- [ ] Compile one kernel file, then all of them
- [ ] Link `kernel.elf`
- [ ] Write it to a partition GRUB can boot (no need for `grub-mkrescue`)
- [ ] Boot it

### 9. Threads, then multi-core
- [ ] Thread/process split, `clone`, futexes, per-thread TLS (save/restore `gs`)
- [ ] gcc rebuilt with `thread_file='posix'`
- [ ] APIC, starting the other cores, per-CPU state, TLB shootdowns
- [ ] Turn the kernel section into a big kernel lock. Enough for `make -j`, as compiling is mostly userland CPU time
- [ ] Payoff: `make -j` inside BrebOS

## Side quests

### TCP and sockets (any time after step 1)
One project: the socket API dictates the TCP design.
- [ ] Send buffer and retransmission (data is freed right after being sent today)
- [ ] Check incoming sequence numbers, handle out of order segments (anything is ACKed today)
- [ ] Timers, real receive window, full state machine
- [ ] Socket syscalls: `socket`, `connect`, `bind`, `listen`, `accept`, `send`, `recv`, `poll`
- [ ] Move wget/HTTP to userland
- [ ] Later: HTTP server, SSH, `git clone` of the kernel sources from inside

### Others
- **Doom**: needs time, raw key up/down events and framebuffer access. Good milestone after step 3
- **procfs**, for `ps` and `top`
- **GUI**: shared memory, mouse, compositor
- **Sound**: AC97 or HDA
- **64-bit**: not for now. Huge change, and gcc fits in 32-bit
