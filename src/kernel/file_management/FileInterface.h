#ifndef BREBOS_FILEINTERFACE_H
#define BREBOS_FILEINTERFACE_H
#include "dentry.h"
#include "kstddef.h"
#include "../utils/shared_pointer.h"
#include "../core/memory/memory.h"
#include "../processes/WaitQueue.h"
#include "../utils/circular_buffer.h"

#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

#define TTY_DEV 25 // fstat st_dev for TTYs (set arbitrarily, this is what I get when fstating stdout on my machine)
#define PIPE_DEV 14 // fstat st_dev for pipes (set arbitrarily, this is what I get when fstating a pipe on my machine)

class FileInterface {
public:
    int fd;
    int flags;
    uint64_t offset;
    int rc = 0;

    enum FileType
    {
        BlockDevice,
        File,
        Pipe,
        TTY
    };
    FileType type;

    virtual ~FileInterface() = default;
    explicit FileInterface(int fd, int flags, uint64_t offset, FileType type);

    // Whether the access mode allows the operation
    [[nodiscard]] bool is_readable() const;
    [[nodiscard]] bool is_writable() const;

    virtual int read(void* buf, uint count) = 0;
    virtual off_t lseek(off_t offset, int whence) = 0;
    virtual int write(void* buf, uint count) = 0;
    virtual int fstat(struct stat* statbuf) = 0;
};

class File : public FileInterface
{
public:
    File(int fd, int flags, uint64_t offset, const SharedPointer<Inode>& inode);
    int read(void* buf, uint count) override;
    off_t lseek(off_t offset, int whence) override;
    int write(void* buf, uint count) override;
    int fstat(struct stat* statbuf) override;

    SharedPointer<Inode> inode;
};

/**
 * The console. All TTY objects share the same input, edited line by line: a line can be read once it is complete
 */
class TTY : public FileInterface
{
    static constexpr uint INPUT_SIZE = 4096; // Power of 2, as positions wrap around
    static constexpr uint ECHO_SIZE = 256; // Same

    // Ring buffer. Positions only get reduced modulo its size when accessing it:
    // [read_pos, committed_pos) contains complete lines, [committed_pos, write_pos) the one being edited
    static char input[INPUT_SIZE];
    static volatile uint read_pos;
    static volatile uint committed_pos;
    static volatile uint write_pos;

    // Keys to display. The interrupt handler can't do it, as it may have interrupted a write to the framebuffer
    static char echo[ECHO_SIZE];
    static uint echo_read_pos;
    static uint echo_write_pos;

    static WaitQueue read_queue; // Processes waiting for a line

    static void echo_key(char key);
public:
    enum Target
    {
        STDIN, STDOUT, STDERR
    };
    Target target;
    static constexpr char END_OF_INPUT = 4; // Ctrl-D

    TTY(int fd, int flags, Target target);
    int read(void* buf, uint count) override;
    off_t lseek(off_t offset, int whence) override;
    int write(void* buf, uint count) override;
    int fstat(struct stat* statbuf) override;

    static void handle_key(char key);
    static void flush_echo();
};

class Pipe : public FileInterface
{
    static constexpr uint BUF_SIZE_N_PAGES = 16;
    static constexpr uint BUF_SIZE = BUF_SIZE_N_PAGES * PAGE_SIZE;

    enum End {Read, Write};

    // Common to both ends
    struct Shared
    {
        CircularBuffer<char> buffer;
        WaitQueue readers; // Waiting for data, or for the write end to be closed
        WaitQueue writers; // Waiting for free space, or for the read end to be closed

        Shared();
    };

    SharedPointer<Shared> shared = nullptr;
    Pipe* other_end = nullptr; // nullptr once closed
    End end;

    Pipe(int rfd, int wrd, int flags, End end);
    void register_other_end(Pipe* other);
public:
    int read(void* buf, uint count) override;
    off_t lseek(off_t offset, int whence) override;
    int write(void* buf, uint count) override;
    int fstat(struct stat* statbuf) override;

    ~Pipe() override;

    static void create_pipe(int rfd, int wrd, int flags, Pipe* pipes[]);
};


#endif //BREBOS_FILEINTERFACE_H
