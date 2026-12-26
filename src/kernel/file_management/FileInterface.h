#ifndef BREBOS_FILEINTERFACE_H
#define BREBOS_FILEINTERFACE_H
#include "dentry.h"
#include "kstddef.h"
#include "../utils/shared_pointer.h"
#include "../core/memory/memory.h"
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

    // When read returns 0, should we wait for new data ?
    [[nodiscard]] virtual bool should_wait_for_data_on_read() const = 0;
    // When write returns 0, should we wait for free space ?
    [[nodiscard]] virtual bool should_wait_for_data_on_write() const = 0;
    [[nodiscard]] virtual int get_write_fd() const = 0;
    [[nodiscard]] virtual int get_read_fd() const = 0;
};

class File : public FileInterface
{
public:
    File(int fd, int flags, uint64_t offset, const SharedPointer<Inode>& inode);
    int read(void* buf, uint count) override;
    off_t lseek(off_t offset, int whence) override;
    int write(void* buf, uint count) override;
    int fstat(struct stat* statbuf) override;
    [[nodiscard]] bool should_wait_for_data_on_read() const override;
    [[nodiscard]] bool should_wait_for_data_on_write() const override;
    [[nodiscard]] int get_write_fd() const override;
    [[nodiscard]] int get_read_fd() const override;

    SharedPointer<Inode> inode;
};

class TTY : public FileInterface
{
public:
    enum Target
    {
        STDOUT, STDERR
    };
    Target target;

    TTY(int fd, int flags, Target target);
    int read(void* buf, uint count) override;
    off_t lseek(off_t offset, int whence) override;
    int write(void* buf, uint count) override;
    int fstat(struct stat* statbuf) override;
    [[nodiscard]] bool should_wait_for_data_on_read() const override;
    [[nodiscard]] bool should_wait_for_data_on_write() const override;
    [[nodiscard]] int get_write_fd() const override;
    [[nodiscard]] int get_read_fd() const override;
};

class Pipe : public FileInterface
{
    static constexpr uint BUF_SIZE_N_PAGES = 16;
    static constexpr uint BUF_SIZE = BUF_SIZE_N_PAGES * PAGE_SIZE;

    enum End {Read, Write};

    SharedPointer<CircularBuffer<char>> buf = nullptr;
    Pipe* other_end = nullptr;
    End end;

    Pipe(int rfd, int wrd, int flags, End end);
    void register_other_end(Pipe* other);
public:
    int read(void* buf, uint count) override;
    off_t lseek(off_t offset, int whence) override;
    int write(void* buf, uint count) override;
    int fstat(struct stat* statbuf) override;
    [[nodiscard]] bool should_wait_for_data_on_read() const override;
    [[nodiscard]] bool should_wait_for_data_on_write() const override;
    [[nodiscard]] int get_write_fd() const override;
    [[nodiscard]] int get_read_fd() const override;

    ~Pipe() override;

    static void create_pipe(int rfd, int wrd, int flags, Pipe* pipes[]);
};


#endif //BREBOS_FILEINTERFACE_H
