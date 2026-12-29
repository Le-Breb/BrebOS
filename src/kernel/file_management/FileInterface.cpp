#include "FileInterface.h"

#include "kstring.h"
#include "FS.h"
#include "../utils/comparison.h"
#include <errno.h>
#include <linux/limits.h>
#include "../core/fb.h"
#include <fcntl.h>

#include "../core/interrupts.h"
#include "../core/memory/memory.h"

char TTY::input[INPUT_SIZE];
volatile uint TTY::read_pos = 0;
volatile uint TTY::committed_pos = 0;
volatile uint TTY::write_pos = 0;
char TTY::echo[ECHO_SIZE];
uint TTY::echo_read_pos = 0;
uint TTY::echo_write_pos = 0;
WaitQueue TTY::read_queue{};

FileInterface::FileInterface(int fd, int flags, uint64_t offset, FileType type) : fd(fd), flags(flags), offset(offset), type(type)
{
}

bool FileInterface::is_readable() const
{
    const int access_mode = flags & O_ACCMODE;
    return access_mode == O_RDONLY || access_mode == O_RDWR;
}

bool FileInterface::is_writable() const
{
    const int access_mode = flags & O_ACCMODE;
    return access_mode == O_WRONLY || access_mode == O_RDWR;
}

File::File(int fd, int flags, uint64_t offset, const SharedPointer<Inode>& inode) : FileInterface(fd, flags, offset, FileType::File), inode(inode)
{

}

int File::read(void* buf, uint count)
{
    if (inode->type != Inode::File && inode->type != Inode::BlockDev)
        return -EINVAL; // Not a regular file nor a block device
    if (offset >= inode->size)
        return 0; // EOF
    count = (uint)min((uint64_t)count, inode->size - offset);

    // Read through the page cache, which correctly handles the fact that buf may be lazily allocated, which DMA isn't fond of
    if (!inode->read_cached(buf, offset, count).warn_is_ok())
        return -EIO; // IO error

    offset += count;

    return (int)count;
}

off_t File::lseek(off_t offset, int whence)
{
    // Check if whence is valid
    if (whence < 0 || whence > 2)
        return -EINVAL; // Invalid whence value

    // Compute the new offset based on whence
    const off_t ref = whence == SEEK_SET ? 0 :
        (off_t)(whence == SEEK_CUR ? this->offset : inode->size);
    off_t new_offset;
    if (__builtin_add_overflow(ref, offset, &new_offset))
        return -EOVERFLOW;

    // Check if the new offset is valid
    if (new_offset < 0)
        return -EINVAL; // Invalid offset
    if ((uint64_t)new_offset > inode->size)
    {
        printf_error("lseek called with an offset which would result in a new offset greater than file size. "
               "This is compliant with the man page, but BrebOS VFS does not support this.");
        return -EINVAL; // Invalid offset
    }

    // Apply the new offset
    this->offset = new_offset;

    return new_offset;
}

int File::write(void* buf, uint count)
{
    if (inode->type != Inode::File)
        return -EINVAL; // Not a regular file

    if (flags & O_APPEND)
        offset = inode->size;
    if (!count)
        return 0;

    // Grow the file if needed
    const uint64_t old_size = inode->size;
    if (offset + count > inode->size)
        if (!inode->fs->resize(inode.get(), offset + count).warn_is_ok())
            return -EIO; // IO error

    // Write in the page cache: the disk never reads buf directly, and pages are written back by sync
    uint processed_bytes = 0;
    while (processed_bytes < count)
    {
        const uint64_t pos = offset + processed_bytes;
        const uint64_t page_start = PAGE_ALIGN(pos);
        const uint offset_in_page = pos - page_start;
        const uint n = min(PAGE_SIZE - offset_in_page, count - processed_bytes); // Rest of the page, within the request

        // The previous content of an uncached page is only needed if some data of the file before it grew is not
        // overwritten
        const bool keeps_old_data = page_start < old_size &&
                                    (pos > page_start || pos + n < min(old_size, page_start + PAGE_SIZE));
        Memory::cached_page* page = TRY_OR(inode->get_cached_page(pos / PAGE_SIZE, keeps_old_data), nullptr);
        if (!page)
            return -EIO; // IO error

        // Past the old end of file, the page holds zeros or what the disk had there: zero it, so that a gap between the
        // old end of file and the written data reads as zeros
        const uint block_size = inode->fs->get_block_size();
        char* page_addr = (char*)PAGE_ADDR(page->kernel_pte);
        if (page_start + PAGE_SIZE > old_size)
        {
            const uint zero_from = max(old_size, page_start) - page_start;
            memset(page_addr + zero_from, 0, PAGE_SIZE - zero_from);
            // The zeros must reach the disk too, which still holds whatever the newly allocated clusters held
            page->dirty_blocks |= Memory::blocks_mask(zero_from, PAGE_SIZE - zero_from, block_size);
        }

        // Write data in cache
        memcpy(page_addr + offset_in_page, (char*)buf + processed_bytes, n);
        page->dirty_blocks |= Memory::blocks_mask(offset_in_page, n, block_size);

        // Mark page as dirty
        inode->cached_pages.set_mark(page->file_page_id, Inode::CacheMark::DIRTY);

        processed_bytes += n;
    }

    if (!Memory::dirty_inodes.contains(inode))
        Memory::dirty_inodes.add(inode);

    offset += count;

    return (int)count;
}

int File::fstat(struct stat* statbuf)
{
    statbuf->st_dev = inode->fs->get_device()->get_dev();
    statbuf->st_ino = inode->id;
    statbuf->st_mode = inode->mode;
    statbuf->st_nlink = inode->nlink;
    statbuf->st_uid = inode->uid;
    statbuf->st_gid = inode->gid;
    statbuf->st_rdev = 0;
    statbuf->st_size = (off_t)inode->size;
    statbuf->st_blksize = inode->fs->get_block_size();
    statbuf->st_blocks = inode->blocks;
    statbuf->st_atime = inode->atime;
    statbuf->st_mtime = inode->mtime;
    statbuf->st_ctime = inode->ctime;

    return 0;
}

void TTY::echo_key(char key)
{
    if (echo_write_pos - echo_read_pos < ECHO_SIZE)
        echo[echo_write_pos++ % ECHO_SIZE] = key;
}

void TTY::flush_echo()
{
    const InterruptsDisabled no_irq; // The interrupt handler writes to the buffer
    while (echo_read_pos != echo_write_pos)
        FB::write(&echo[echo_read_pos++ % ECHO_SIZE], 1);
}

void TTY::handle_key(char key)
{
    const uint used = write_pos - read_pos;

    if (key == '\b')
    {
        if (write_pos != committed_pos)
        {
            write_pos = write_pos - 1;
            echo_key(key);
        }
    }
    else if (key == '\n' || key == END_OF_INPUT)
    {
        if (used < INPUT_SIZE)
        {
            input[write_pos % INPUT_SIZE] = key;
            write_pos = write_pos + 1;
            committed_pos = write_pos;
            if (key == '\n')
                echo_key(key);
            read_queue.wake_all();
        }
    }
    else if (used < INPUT_SIZE - 1) // Keep room to end the line
    {
        input[write_pos % INPUT_SIZE] = key;
        write_pos = write_pos + 1;
        echo_key(key);
    }

    // The key has been handled, but nobody will wake up for it
    if (read_pos == committed_pos)
        FB::request_ready_signal();
}

TTY::TTY(int fd, int flags, Target target) : FileInterface(fd, flags, 0, FileType::TTY), target(target)
{
}

int TTY::read(void* buf, uint count)
{
    if (!count)
        return 0;

    const int err = read_queue.wait([]
    {
        if (read_pos != committed_pos)
            return true;
        // Tell the host that the system is idle, waiting for user input, once the display is up to date
        FB::request_ready_signal();
        return false;
    });
    if (err)
        return err;

    const uint end = committed_pos;
    uint pos = read_pos;
    uint num = 0;
    char key = '\0';
    while (pos != end && num < count && key != '\n')
    {
        key = input[pos % INPUT_SIZE];
        if (key == END_OF_INPUT)
            break;
        ((char*)buf)[num++] = key;
        pos++;
    }
    // Ctrl-D makes read return what was typed so far, without a line break. On an empty line that is 0 bytes, i.e. end of file
    if (pos != end && key != '\n' && input[pos % INPUT_SIZE] == END_OF_INPUT)
        pos++;
    read_pos = pos;

    return (int)num;
}

off_t TTY::lseek([[maybe_unused]] off_t offset, [[maybe_unused]] int whence)
{
    return -ESPIPE; // A TTY cannot be sought
}

int TTY::write(void* buf, uint count)
{
    flush_echo(); // What was typed before comes first

    if (target == STDERR)
        FB::set_fg(FB_RED);
    FB::write((char*)buf, count);
    if (target == STDERR)
        FB::set_fg(FB_WHITE);

    return (int)count;
}

int TTY::fstat([[maybe_unused]] struct stat* statbuf)
{
    statbuf->st_dev = TTY_DEV;
    statbuf->st_ino = -1; // TTYs do not have an inode for now, it may be interesting to investigate why its != from Unix
    statbuf->st_mode = S_IFCHR | 0b110110110; // Character device, read-writable by anybody
    statbuf->st_nlink = 1;
    statbuf->st_uid = 0;
    statbuf->st_gid = 0;
    statbuf->st_rdev = 0; // As there's only one terminal to date, it does not matter
    statbuf->st_size = 0;
    statbuf->st_blksize = 0;
    statbuf->st_blocks = 0;
    statbuf->st_atime = 0;
    statbuf->st_mtime = 0;
    statbuf->st_ctime = 0;

    return 0;
}

Pipe::Shared::Shared() :
    buffer(BUF_SIZE, (CircularBuffer<char>::mem_allocator)([](uint size){return Memory::calloca(1, size, true);}))
{
}

Pipe::Pipe(int rfd, int wrd, int flags, End end) : FileInterface(end == End::Read ? rfd : wrd, flags, 0, FileType::Pipe),
                                                   end(end)
{
    if (end == Write)
        shared = SharedPointer<Shared>(new Shared());
}

void Pipe::register_other_end(Pipe* other)
{
    if ((end == Read && other->end != Write) || (end == Write && other->end != Read))
        irrecoverable_error("Creating a pipe with wrong type of ends");

    other_end = other;
    if (end == Read)
        shared = other->shared;
}

int Pipe::read(void* buf, uint count)
{
    if (end != Read)
        return -EINVAL; // Unsuitable for reading
    if (!count)
        return 0;

    if (const int err = shared->readers.wait([&] { return !shared->buffer.empty() || !other_end; }))
        return err;

    const CircularBuffer<char>::section* sections = shared->buffer.read(count);
    memcpy(buf, sections[0].beg, sections[0].size);
    memcpy((char*)buf + sections[0].size, sections[1].beg, sections[1].size);

    const size_t read = sections[0].size + sections[1].size;
    delete sections;

    if (read)
        shared->writers.wake_all();

    return (int)read;
}

off_t Pipe::lseek([[maybe_unused]] off_t offset, [[maybe_unused]] int whence)
{
    return -ESPIPE; // Pipes cannot be sought
}

int Pipe::write(void* buf, uint count)
{
    if (end != Write)
        return -EINVAL; // Unsuitable for writing

    // POSIX: writes of up to PIPE_BUF bytes must not be interleaved with others, so wait until they fit at once
    const size_t min_space = count <= PIPE_BUF ? count : 1;

    uint written = 0;
    while (written < count)
    {
        const int err = shared->writers.wait([&]
        {
            return shared->buffer.get_free_space() >= min_space || !other_end;
        });
        if (err)
            return written ? (int)written : err;
        if (!other_end) // Read end is closed
            return written ? (int)written : -EPIPE;

        written += shared->buffer.write((char*)buf + written, count - written);
        shared->readers.wake_all();
    }

    return (int)written;
}

int Pipe::fstat(struct stat* statbuf)
{
    statbuf->st_dev = PIPE_DEV;
    statbuf->st_ino = -1; // Pipes do not have an inode for now, it may be interesting to investigate why its != from Unix
    statbuf->st_mode = S_IFIFO | 0b110110110; // Fifo, read-writable by anybody (as it targets the pipe, not the read/write end)
    statbuf->st_nlink = 1;
    statbuf->st_uid = 0;
    statbuf->st_gid = 0;
    statbuf->st_rdev = 0;
    statbuf->st_size = 0;
    statbuf->st_blksize = 0;
    statbuf->st_blocks = 0;
    statbuf->st_atime = 0;
    statbuf->st_mtime = 0;
    statbuf->st_ctime = 0;

    return 0;
}

Pipe::~Pipe()
{
    // Register our destruction in other end of the pipe
    if (other_end != nullptr)
    {
        other_end->other_end = nullptr;
        shared->readers.wake_all();
        shared->writers.wake_all();
    }
}

void Pipe::create_pipe(int rfd, int wrd, int flags, Pipe* pipes[])
{
    Pipe* rp = new Pipe(rfd, wrd, flags | O_RDONLY, Read);
    Pipe* wp = new Pipe(rfd, wrd, flags | O_WRONLY, Write);
    rp->register_other_end(wp);
    wp->register_other_end(rp);
    pipes[0] = rp;
    pipes[1] = wp;
}
