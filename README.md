<h2> <center> BrebOS </center> </h2>

## Table of contents

<details>
  <summary>Table of Contents</summary>
  <ol>
    <li>
      <a href="#introduction-🗒️">Introduction</a>
    </li>
    <li>
      <a href="#installation-🔨">Installation</a>
      <ul>
        <li><a href="#prerequisites">Prerequisites</a></li>
        <li><a href="#build">Build</a></li>
        <li><a href="#run-▶️">Run</a></li>
      </ul>
    </li>
    <li><a href="#what-can-i-do-with-brebos-❓">What can i do with BrebOS ?</a></li>
    <li><a href="#features-⚙️">Features</a></li>
    <li><a href="#roadmap-🛣️">Roadmap</a></li>

  </ol>
</details>

<!-- INTRODUCTION -->

## Introduction 🗒️

### What is it ?

BrebOS is a hand made x86 32 bits OS made for learning and fun!
It is designed to work under QEMU, but it has also successfully been tested on a Lenovo IdeaPad 320!<br>
BrebOS is written in C++ and ASM_x86.

![BrebOS demo: boot, then a few shell commands](docs/demo.gif)

### Creation process

I realized the setup of the kernel thanks to https://littleosbook.github.io/. Then, I used the developer's best friend,
Google, and more
particularly the os developer's best friend, https://wiki.osdev.org/. Those two friends combined with passion and
determination ended up creating *BrebOS* :D!

## Installation 🔨

### Prerequisites

Make sure you have the following packages installed on your machine:
- **make** | Build system
- **ninja-build** | Build system
- **meson** | Build system (mlibc)
- **git** | Fetches mlibc and busybox
- **wget** | Fetches binutils, autoconf and gcc sources
- **nasm** | ASM compiler
- **gcc** | C compiler
- **g++** | C++ compiler
- **mtools** | DOS disks utilities
- **dosfstools** | `mkfs.vfat`, formats disk images
- **fdisk** | `sfdisk`, partitions the bootable image
- **xorriso** | ISO manipulator
- **grub-pc-bin** / **grub-common** | Bootloader and `grub-mkrescue`
- **qemu-system-x86** | Emulator (provides `qemu-system-i386`)
- **qemu-utils** | `qemu-img`, creates disk images
- **dnsmasq** | DHCP server (only for `make run-tap`)
- **iptables** | NAT setup (only for `make run-tap`)
- **libgmp3-dev** | GCC build dependency
- **libmpc-dev** | GCC build dependency
- **libmpfr-dev** | GCC build dependency

The package names are the ones that I use on Ubuntu with `apt`. I guess most package names are similar on different package managers as those are very common packages, but it's up to you to find the correct package names to be used with your package manager. For GCC build dependencies, you can find more information [here](https://wiki.osdev.org/GCC_Cross-Compiler#Installing_Dependencies)

### Build

Run (inside the repo)
```sh
./utils/toolchain_setup.sh
```

⚠️This takes a while (~8min on my machine). You only need to run this once.⚠️ <br>
ℹ️ This does not install anything globally on your machine, everything is downloaded and built in the repo. ℹ️<br>

That script builds and installs:
- `mlibc`: a c standard library
- `libstdc++-v3` : a c++ standard library, built twice: once for userland, once freestanding for the kernel
- `i686-brebos-gcc`: a hosted compiler, aware of Brebos, mlibc and libstdc++ internals
- `binutils` and `autoconf` : required for building gcc and libstdc++-v3
- `busybox`: sources are cloned and configured, programs are built by `make`

Now you can build the project itself:
```sh
RELEASE=1 make
```

### Run ▶️

```sh
RELEASE=1 make run
```

ℹ️ This does not require elevated privileges. See [Network](#network) for the alternative network setup, which does. ℹ️

## What can I do with BrebOS ❓

### Commands

Now that you have the kernel up and running, you can start executing commands. The kernel uses a shell made as a school
project (42sh, made in groups of 4 students), that I ported to BrebOS. <br>
The shell language is a subset of the Linux one. You should be able to use every basic shell syntax that exists in
Linux.<br>

As 42sh follows the Linux shell syntax, you can start a program simply by typing `<program_path> [argv1] [argv2] ...`.
`$PATH` is filled with `/bin`, where all programs are. Hence, to start `/bin/a_program`, simply write
`a_program`.

> ⚠️ 42sh does NOT run in interactive mode (yet ?). This means each command you make is independent of one
> another. Here's an example:
> ```shell
> $ pwd # /bin
> $ cd /a_dir
> $ pwd #/bin
> $ cd /a_dir; pwd # a_dir <- this works as 42sh is invoked only once
> ```

### Binaries

All programs are placed by the build system in `/bin` in the OS disk image. Under the hood, programs come from two places:
- `BrebOS/src/programs`: programs written by me, as well as your own programs (see next section).
- busybox: programs listed in `BrebOS/src/busybox_config/programs.list` directly come from busybox.

> Getting BusyBox programs running on BrebOS is one of my proudest achievements - it's a real stress test of everything the OS can do.

Here is the list of the main programs present:

| Command                              | Description                                    |
|--------------------------------------|------------------------------------------------|
| `q`                                  | Quit (Shutdown).                               |
| `ls <path>`                          | Lists files and directories at `path`.         |
| `tree <path>`                        | Shows the content of `path` as a tree.         |
| `mkdir <path/dir_name>`              | Creates the directory `dir_name` at `path`.    |
| `touch <dir_path/file_name>`         | Creates the file `file_name` at `dir_path`.    |
| `cat <path>`                         | Prints the content of the file at `path`.      |
| `head <path>` / `tail <path>`        | Prints the first / last lines of a file.       |
| `grep <pattern> <path>`              | Prints the lines of a file matching `pattern`. |
| `sort <path>`                        | Sorts the lines of a file.                     |
| `wc <path>`                          | Counts the lines, words and bytes of a file.   |
| `stat <path>`                        | Prints information about a file.               |
| `du <path>`                          | Prints the disk usage of `path`.               |
| `wget [-h hostname] [-p port] <uri>` | Downloads `uri` with `HTTP GET`.               |
| `cls`                                | Clears the screen.                             |

> `wget` connects to `www.example.com` on port 80 by default, e.g. `wget /`. HTTPS is not supported.

### Running your own programs inside BrebOS (How cool is this !? ◝(ᵔᗜᵔ)◜)

BrebOS can run C++ programs that *you* write, provided they respect the following conditions:

- Most of the standard libc is available. If something is not available, you will have a link error, indicating an undefined reference or undeclared function. You can also include `<ksyscalls.h>` in your programs, which you can find at `src/libk`. This is a small OS specific library which provides handy syscalls.
- The STL (C++ standard library) is available.
- Any C++ feature (normally) works, including RTTI and exceptions!

To add your program, simply follow the following steps:
- Run `./utils/program_manager.sh add <program_name>`. This creates the directory `src/programs/program_name`. The directory is set up with:
  - A dummy `program_name.cpp`. Modify it as you want.
  - A Makefile ready to compile your program. Feel free to modify the provided Makefile if needed.

That's all! Yep, you've read well, there's nothing else you have to do! The build system will automatically
add your program at `/bin` in BrebOS' disk. <br>
You can now run your program using `your_awesome_program_name` in BrebOS.

> You can also remove a program using `./utils/program_manager.sh remove program_name`

### Network

If you have knowledge in networking, you can play with network stuff. There are two ways of connecting the VM:

- `make run` uses QEMU's user networking: QEMU acts as a router and forwards the VM's traffic. It does not need any
  setup nor privileges, but the host cannot reach the VM.
- `make run-tap` uses a TAP interface and NAT to talk with the outer world. It gives full control over the network, but
  asks for elevated privileges. For host-VM communication, host PC has IP 192.168.100.1, and the VM dynamically gets its
  IP from dnsmasq, a DHCP server running locally, which is automatically started.

In both cases, the traffic is saved in `vm_traffic.pcap`, which can be opened with Wireshark. To watch it live:
```sh
tail -f -c +1 vm_traffic.pcap | wireshark -k -i -
```

### Debugging tools

A few Python scripts in `utils`, generated by Claude, help to work on the OS from the host. Run them with `-h` for all their options.

- `vm.py`: drives a headless VM from the command line: boot it, type commands, send keys...
- `hostlink.py`: reads the kernel's logs and the text on screen from the host, even after a crash.
- `dashboard.py`: live view of the processes and memory of the VM.
- `leakcheck.py`: runs a command many times in a fresh VM to find kernel memory leaks.

`hostlink.py` and `dashboard.py` look at the VM started by `vm.py`. Add `--run` to use the one started by `make run`.

## Features ⚙️

### Core ♥️

- **VBE Framebuffer 🖥️**
    - Manual pixel plotting
    - Double buffering
    - Font rendering
- **File System 📁**
    - ATA driver (taken from osdev.org, not implemented by me)
    - USB driver (half taken from [a series of youtube tutorials](https://www.youtube.com/watch?v=W0EqQiDSoxE&list=PLATP7rOKo3E82tBnMp90B4zejpWeAKlxn), half generated by Claude)
      - USB
      - BOT
      - SCSI
      - xHCI
    - Block device layer, splitting transfers to fit each driver's limits
    - SuperFloppy and MBR support
    - FAT32 support (read/write, mkdir, touch, FSInfo maintenance)
    - VFS which abstracts hardware/file_system specific details and provide a unified interface within the kernel.
        - dentry cache, with negative dentries and eviction
        - inode cache: a file never has two inodes
        - mount points, additional filesystems are automatically mounted at `/mnt/X`
        - devfs: block devices readable through `/dev/sdX`
    - Page cache
        - per inode, looked up through a radix tree
        - read/write go through it, only dirty blocks are written back
        - FAT tables and directories cached through the block device's own inode
- **Network stack 🖧**
    - E1000 Ethernet card driver (mainly taken from [here](https://wiki.osdev.org/Intel_Ethernet_i217))
    - Ethernet
    - IPV4
    - UDP
    - ICMP ping reply
    - ARP
    - DHCP
    - TCP (weak for now)
    - DNS
    - HTTP GET (normal and chunked responses)
- **Interrupts 🔔** (IDT, PIC)
- **PIT timer ⏱️** (scheduling, sleep)
- **PCI enumeration**

### Memory 🧠
- **Segmentation ✂️** (GDT setup)
- **Paging 🔀** (PDT, page tables)
- **Kernel heap 📦** (slab allocators)
- **mmap 🗺️** (anonymous and file backed, munmap, mprotect). Userland malloc is built on top of it
- **Lazy memory allocation 🥱** (actually allocate memory only when processes try to access it)
- **Shared pages 🤝** (Read-Only shared pages and Copy-On-Write)

### Processes </>

- **Userland 🙍🏻‍♂️** (processes run in ring 3, kernel in ring 0)
- **Preemptive scheduling ✋**
- **Syscalls 📞**
    - 'man page'-ish 🖹
      - execve/fork/exit
      - mmap/munmap/mprotect
      - open/read/write/close/lseek/fcntl/dup/dup2/pipe/isatty
      - stat/fstat/getdents
      - getcwd/chdir
      - kill/signal/sigaction/sigprocmask/sigreturn
      - getpid/waitpid
      - sleep
      - mkdir
      - sysconf (stub)
      - tcbset (TLS)
    - custom 🎨
      - touch
      - opendir
      - get_file_size/load_file
      - get_screen_dimensions/clear_screen/printf
      - lock/unlock framebuffer flushing
      - feh (display an RGB image)
      - get_key
      - shutdown
      - wget
      - GDB notify/unload ELF
      - debug_print
- **ELF support </>**
    - ELF loading and execution (ELF parsing, ELFs mapped with mmap)
    - ABI conforming stack layout
    - mlibc (libc)
    - dynamically linked programs, through an ELF interpreter (`ld.so`)
    - libstdc++-v3 (c++ standard library)
    - OS specific library (not mandatory) that provides handy syscalls wrappers
- **init → terminal → 42sh** process chain
- **42sh (Shell) 👨🏻‍💻**
    - command lists/compound lists
    - if/else
    - single quotes
    - comments
    - while/until/for
    - and or (&& ||)
    - negation (!)
    - double quotes and escape character
    - subshells
    - functions
    - builtins
        - true/false
        - echo
        - continue
        - break
        - pwd
        - cd
        - exit
        - unset
    - redirections
    - pipeline
    - command substitution
    - variables
        
### Bootloader
Hand made bootloader, that:
- enables A20 line
- switches from VGA to VBE for wider screen resolution and manual pixel plotting
- sets up a stack
- sets up a GDT
- loads a stage2 bootloader
- switches to protected mode
- jumps in stage2 bootloader
- stage2 then loads the kernel and jumps in it

> This custom bootloader is (sadly) currently not in use, as it does not retrieve the memory map provided by the BIOS,
> which the OS relies on. For now, the BrebOS uses grub instead.

### Misc ✚

- PS2 Keyboard driver ⌨
- Hosted cross-compiler
- BusyBox programs
- GDB integration: user ELFs symbols are loaded into GDB at runtime (`gdb_elf_loader.py`)

## Roadmap 🛣️

The main goal is **self-hosting**: running gcc inside BrebOS, then compiling the kernel inside BrebOS and booting the result.
A robust TCP stack, multithreading and multi-core are planned too.

See [roadmap.md](roadmap.md) for the detailed steps. Those are things I'm willing to do. Do not mistake it with things *I will* do.


