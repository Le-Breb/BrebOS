#include "fb.h"
#include "GDT.h"
#include "interrupts.h"
#include "memory/memory.h"
#include "memory/PageCache.h"
#include "system.h"
#include "../processes/scheduler.h"
#include "PIC.h"
#include "IDT.h"
#include "../file_management/VFS.h"
#include "../network/Network.h"
#include "../utils/profiling.h"

#define FPS 50

// Write message, flush framebuffer, execute operation, write ok
#define FLUSHED_FB_OK_OP(msg, op) { FB::write(msg); FB::flush(); (op); FB::ok(); FB::flush(); }
// Write message, execute operation, write ok
#define FB_OK_OP(msg, op) { FB::write(msg); (op); FB::ok(); }

extern "C" void _init(void); // NOLINT(*-reserved-identifier)

extern "C" bool fpu_init_asm_();

//Todo: Use higher precision timer
//Todo: Syscall concurrent safety (that's a goddamn huge task)
//Todo: Sanitize syscalls inputs (address ranges and permissions, value ranges)
//Todo: run 42sh in interactive mode (so that $PWD is preserved across commands)
// Todo: Some TERM or CORE signals should be catchable by processes. For example, SIGTERM simply asks processes
// to shut down, and OS terminates them only after a while if the process does not do it by itself
// Todo: make signals be able to interrupt sleep
// Todo: refactor scheduler
// Todo: more robust TCP stack
// Todo: add a deallocator for register_physical_data and identity_map and physically_aligned_malloc
// Todo: check global code review
// Todo: add an LRU cache for evictable dentries and free some space from there. Full virtual entries (like /dev/null) should have an additional refcount held by VFS to never be put in LRU
// Todo: textual system to communicate with host
// Todo: cache eviction
// Todo: FAT per-inode cluster chain cache (like Linux fs/fat/cache.c): each read still re-walks the chain from the first cluster, in memory (4 MiB cold read ~0.9 s)
// Todo: `cat /bin/seq | wc -c` GPFs in userland after 65536 bytes (eip 0x41210a03), predates the radix tree page cache
// Todo: devFS (in order to have /dev/sdX)
// Todo: load shared libs with mmap, make them shared between processes
// Todo: 64-bit file offsets: Inode::size, FS API offsets, FileInterface::offset and lseek are 32-bit (4 GiB limit, 2 GiB for lseek; device inodes are capped at 4 GiB)
// Todo: sleep until USB transfer completion instead of spinning in xHCI::wait_for_transfer_event (CPU busy and preemption locked during every disk read)
extern "C" int kmain(uint ebx) // Ebx contains GRUB's multiboot2 structure pointer
{
    Interrupts::disable_asm();

    Memory::init((multiboot_info_t*)ebx);

    _init(); // C-runtime initialization

    // Initialize framebuffer, so that we can use it and printf calls don't crash, which is preferable :D
    FB::init(FPS);

    FLUSHED_FB_OK_OP("Setting up GDT\n", GDT::init());

    FLUSHED_FB_OK_OP("Remapping PIC\n", PIC::init())

    FLUSHED_FB_OK_OP("Setting up IDT\n", IDT::init());

    FLUSHED_FB_OK_OP("Enabling interrupts\n", Interrupts::enable_asm())

    if (!fpu_init_asm_())
        irrecoverable_error("FPU not available");

    // Activates preemptive scheduling.
    // At this point, a kernel initialization process is created and will be preempted like any other process.
    // It will execute the remaining instructions until Scheduler::stop_kernel_init_process() is called.
    // Multiple processes can now run concurrently
    FLUSHED_FB_OK_OP("Activating preemptive scheduling\n", Scheduler::init());

    // Start refreshing the display every frame
    Scheduler::start_kernel_process((void*)FB::refresh_loop);

    FB_OK_OP("Discovering PCI devices\n", PCI::checkAllBuses());

#ifdef PROFILING
    Profiling::init();
#endif

    //FB_OK_OP("Initialize network card and stack\n", Network::init());

    FB_OK_OP("Initializing Virtual File System\n", VFS::init());
    Scheduler::start_kernel_process((void*)Memory::sync);

    // Network::run();

    const char* init_argv[] = {"/bin/init", nullptr};
    const char* init_envp[] = {nullptr};
    Scheduler::init_pid = Scheduler::exec("/bin/init", Memory::kernel_process->get_pid(), 1, init_argv, init_envp);

    // This makes the kernel initialization process end itself, thus ending kernel initialization
    Scheduler::stop_kernel_init_process();

    // Not supposed to be executed, but we never know...
    System::shutdown();
}
