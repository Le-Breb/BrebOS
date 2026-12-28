#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <iostream>

#include <sys/mman.h>
#include <sys/wait.h>

#define fail_with_err(format, ...) {fprintf(stderr, format __VA_OPT__(,) __VA_ARGS__); return 1;}
#define check(cond, name) {printf("%s: %s\n", (cond) ? "ok  " : "FAIL", name); fflush(stdout);}

static constexpr size_t page_size = 4096;
// Syscall stack start: below the process stack, itself right below the kernel. Not user accessible
static void* const syscall_stack = (void*)(0xC0000000 - 0x80000 - 0x2000);

// Reads len bytes at offset off with read(), and compares them with expected
static bool read_at(int fd, off_t off, const char* expected)
{
    char buf[64] = {};
    const size_t len = strlen(expected);
    if (lseek(fd, off, SEEK_SET) != off)
        return false;
    return read(fd, buf, len) == (ssize_t)len && !memcmp(buf, expected, len);
}

// Reads addr in a child process, returns the signal that killed the child, or 0 if it was not killed
static int access_signal(const void* addr)
{
    const pid_t pid = fork();
    if (pid == 0)
    {
        [[maybe_unused]] volatile char c = *(const volatile char*)addr;
        _exit(0);
    }
    int wstatus = 0;
    waitpid(pid, &wstatus, 0);
    return WIFSIGNALED(wstatus) ? WTERMSIG(wstatus) : 0;
}

int main()
{
    const int fd = open("/text-file.txt", O_RDWR);
    struct stat statbuf;
    if (fstat(fd, &statbuf) < 0)
        fail_with_err("fstat failed")

    // Nothing cached yet: read is served from disk
    check(read_at(fd, 0, "this is a text file :D"), "read from disk")

    // Nothing cached yet: write goes to disk
    check(lseek(fd, 19, SEEK_SET) == 19 && write(fd, "_", 1) == 1, "write to uncached page")
    check(read_at(fd, 19, "_"), "read sees write to uncached page")

    void* mfile = mmap(nullptr, statbuf.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mfile == MAP_FAILED)
        fail_with_err("mmap failed")
    *(char*)mfile = 'h';
    // Page is cached and dirty, not synced yet: read must see the mapped write
    check(read_at(fd, 0, "hhis"), "read sees mapped write before sync")
    sleep(3); // Let the sync run and write-protect the page
    ((char*)mfile)[1] = 'H'; // Must fault again, marking the page dirty
    sleep(3); // Let the second write reach the disk

    // A dirty page must survive its unmapping, and be written back by the next sync
    ((char*)mfile)[2] = 'I';
    check(munmap(mfile, statbuf.st_size) == 0, "munmap file mapping")
    check(read_at(fd, 1, "HI"), "small unaligned read from cache")
    errno = 0;
    char eof_buf[4];
    check(lseek(fd, 0, SEEK_END) == statbuf.st_size && read(fd, eof_buf, sizeof(eof_buf)) == 0, "read at EOF returns 0")

    // Accessing an unmapped page must kill the process. Pages are mapped at a high fixed address, as allocations
    // (e.g. made by printf) are served from the lowest free address and may legitimately reuse a low unmapped one
    const auto access_kills = [](void* addr) {
        const pid_t pid = fork();
        if (pid == 0)
        {
            [[maybe_unused]] volatile char c = *(volatile char*)addr;
            _exit(0);
        }
        int wstatus = 0;
        waitpid(pid, &wstatus, 0);
        return WIFSIGNALED(wstatus) && WTERMSIG(wstatus) == SIGSEGV;
    };
    void* const fixed = (void*)0x50000000;
    check(mmap(fixed, page_size, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0) == fixed, "fixed file mmap")
    check(!access_kills(fixed), "access to mapped file page does not kill the process")
    check(munmap(fixed, page_size) == 0, "munmap fixed file mapping")
    check(access_kills(fixed), "access after file munmap kills the process")
    check(mmap(fixed, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED | MAP_ANONYMOUS, -1, 0) == fixed, "fixed anon mmap")
    *(volatile char*)fixed = 'x';
    check(!access_kills(fixed), "access to mapped anon page does not kill the process")
    check(munmap(fixed, page_size) == 0, "munmap fixed anon mapping")
    check(access_kills(fixed), "access after anon munmap kills the process")

    // Page is still cached: a new mapping must see the data written through the previous one
    sleep(3);
    char* remap = (char*)mmap(nullptr, statbuf.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    check(remap != MAP_FAILED && remap[0] == 'h' && remap[1] == 'H' && remap[2] == 'I', "remap sees previous writes")
    check(munmap(remap, statbuf.st_size) == 0, "munmap remap")

    // MAP_PRIVATE: writes are only seen by the process, they must never reach the file
    char* priv = (char*)mmap(nullptr, statbuf.st_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    check(priv != MAP_FAILED && priv[0] == 'h', "private mapping sees file content")
    priv[3] = 'P';
    char* shared = (char*)mmap(nullptr, statbuf.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    check(shared != MAP_FAILED && priv[3] == 'P' && shared[3] == 's', "private write not seen by a shared mapping")
    check(read_at(fd, 3, "s"), "private write not seen by read")

    // A private copy made read-only then writable again must keep its content
    check(mprotect(priv, page_size, PROT_READ) == 0 && mprotect(priv, page_size, PROT_READ | PROT_WRITE) == 0,
          "mprotect private page")
    priv[6] = 'Q';
    check(priv[3] == 'P' && priv[6] == 'Q' && shared[6] == 's', "private copy kept its content after mprotect")

    // Exactly one of MAP_SHARED and MAP_PRIVATE is required, and anonymous shared memory is not supported yet
    errno = 0;
    check(mmap(nullptr, page_size, PROT_READ, MAP_SHARED | MAP_PRIVATE, fd, 0) == MAP_FAILED && errno == EINVAL,
          "MAP_SHARED | MAP_PRIVATE refused")
    errno = 0;
    check(mmap(nullptr, page_size, PROT_READ, MAP_SHARED | MAP_ANONYMOUS, -1, 0) == MAP_FAILED && errno == EINVAL,
          "MAP_SHARED | MAP_ANONYMOUS refused")

    // A writable shared mapping requires a fd open for writing, a private one does not
    const int rofd = open("/text-file.txt", O_RDONLY);
    errno = 0;
    check(mmap(nullptr, page_size, PROT_READ | PROT_WRITE, MAP_SHARED, rofd, 0) == MAP_FAILED && errno == EACCES,
          "writable shared mapping of a read-only fd refused")
    void* romap = mmap(nullptr, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE, rofd, 0);
    check(romap != MAP_FAILED && munmap(romap, page_size) == 0, "writable private mapping of a read-only fd")

    // mprotect must not bypass that check
    romap = mmap(nullptr, page_size, PROT_READ, MAP_SHARED, rofd, 0);
    errno = 0;
    check(romap != MAP_FAILED && mprotect(romap, page_size, PROT_READ | PROT_WRITE) == -1 && errno == EACCES,
          "mprotect write on a shared mapping of a read-only fd refused")
    check(munmap(romap, page_size) == 0, "munmap read-only shared mapping")
    romap = mmap(nullptr, page_size, PROT_READ, MAP_PRIVATE, rofd, 0);
    check(romap != MAP_FAILED && mprotect(romap, page_size, PROT_READ | PROT_WRITE) == 0 && munmap(romap, page_size) == 0,
          "mprotect write on a private mapping of a read-only fd")
    close(rofd);

    // fork: a shared page stays shared between parent and child
    shared[5] = 'p';
    const pid_t shared_child = fork();
    if (shared_child == 0)
    {
        const bool sees_parent = shared[5] == 'p';
        shared[4] = 'C';
        _exit(sees_parent ? 0 : 1);
    }
    int wstatus = 0;
    waitpid(shared_child, &wstatus, 0);
    check(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0, "shared page: child sees parent write")
    check(shared[4] == 'C', "shared page: parent sees child write")
    check(read_at(fd, 4, "Cp"), "read sees shared writes from both processes")

    // write to a cached page: shared mappings and read must see it
    check(lseek(fd, 8, SEEK_SET) == 8 && write(fd, "W", 1) == 1, "write to cached page")
    check(shared[8] == 'W' && read_at(fd, 8, "W"), "mapping and read see write to cached page")

    // Appending while the last page is cached must grow the file
    check(lseek(fd, 0, SEEK_END) == statbuf.st_size && write(fd, "!!", 2) == 2, "append to cached page")
    struct stat grown;
    check(fstat(fd, &grown) == 0 && grown.st_size == statbuf.st_size + 2, "append grew the file")
    check(read_at(fd, statbuf.st_size, "!!") && shared[statbuf.st_size] == '!', "read and mapping see appended bytes")

    // fork: a private page is a snapshot, writes are not shared
    priv[7] = 'a';
    const pid_t private_child = fork();
    if (private_child == 0)
    {
        const bool sees_snapshot = priv[7] == 'a';
        priv[7] = 'b';
        _exit(sees_snapshot ? 0 : 1);
    }
    waitpid(private_child, &wstatus, 0);
    check(WIFEXITED(wstatus) && WEXITSTATUS(wstatus) == 0, "private page: child sees parent pre-fork write")
    check(priv[7] == 'a', "private page: parent does not see child write")
    check(shared[7] == ' ', "private writes never reach the file")

    check(munmap(priv, statbuf.st_size) == 0 && munmap(shared, statbuf.st_size) == 0, "munmap private and shared")

    // Invalid arguments
    errno = 0;
    check(munmap((char*)page_size + 1, page_size) == -1 && errno == EINVAL, "unaligned address refused")
    errno = 0;
    check(munmap((void*)page_size, 0) == -1 && errno == EINVAL, "null length refused")
    errno = 0;
    check(munmap((void*)0xC0000000, page_size) == -1 && errno == EINVAL, "kernel address refused")
    errno = 0;
    check(munmap((void*)0xBFFFF000, 2 * page_size) == -1 && errno == EINVAL, "range reaching kernel refused")
    errno = 0;
    check(munmap(syscall_stack, 2 * page_size) == -1 && errno == EINVAL, "syscall stack refused")

    // Partial unmapping of a file mapping splits it: remaining part must still work
    char* partial = (char*)mmap(nullptr, 2 * page_size, PROT_READ, MAP_PRIVATE, fd, 0);
    check(munmap(partial + page_size, page_size) == 0, "partial file munmap")
    check(partial[0] == 'h', "remaining part still readable")
    check(munmap(partial, page_size) == 0, "munmap remaining part")

    // Small anonymous mappings are page aligned and never share a page
    char* small1 = (char*)mmap(nullptr, 100, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    char* small2 = (char*)mmap(nullptr, 100, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(small1 != MAP_FAILED && small2 != MAP_FAILED && !((uintptr_t)small1 % page_size) &&
          !((uintptr_t)small2 % page_size) && small1 != small2, "small anon mappings are page aligned")
    small2[0] = 'y';
    check(munmap(small1, 100) == 0 && small2[0] == 'y', "munmap of a small mapping spares its neighbour")
    check(munmap(small2, 100) == 0, "munmap second small mapping")

    // Anonymous mappings can be partially unmapped and protected: they are split at page boundaries
    char* anon = (char*)mmap(nullptr, 3 * page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    anon[0] = anon[page_size] = anon[2 * page_size] = 'x';
    check(munmap(anon + page_size, page_size) == 0, "partial anon munmap")
    check(anon[0] == 'x' && anon[2 * page_size] == 'x', "pages around the hole left untouched")
    check(mprotect(anon, page_size, PROT_READ) == 0 && anon[0] == 'x', "partial anon mprotect")
    check(munmap(anon, 3 * page_size) == 0, "anon munmap over a hole")

    // Unmapping nothing is not an error, and freed address space must be reusable
    check(munmap(anon, 3 * page_size) == 0, "munmap of nothing")
    char* reuse = (char*)mmap(nullptr, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(reuse != MAP_FAILED && reuse[0] == 0, "new mapping is zeroed")
    check(munmap(reuse, page_size) == 0, "munmap new mapping")

    close(fd);

    // Truncation, on a dedicated 2 pages file whose pages are both cached
    const int tfd = open("/trunc.txt", O_CREAT | O_RDWR | O_TRUNC, 0777);
    char as[6000];
    memset(as, 'A', sizeof(as));
    check(tfd >= 0 && write(tfd, as, sizeof(as)) == sizeof(as), "create 2 pages file")
    char* t = (char*)mmap(nullptr, 2 * page_size, PROT_READ | PROT_WRITE, MAP_SHARED, tfd, 0);
    check(t != MAP_FAILED && t[0] == 'A' && t[5000] == 'A', "both pages cached")
    t[10] = 'x'; // Page 0: mapped, writable and dirty when truncated
    check(munmap(t + page_size, page_size) == 0, "unmap page 1") // Page 1: cached but not mapped when truncated

    // O_TRUNC truncates to 0
    const int tfd2 = open("/trunc.txt", O_RDWR | O_TRUNC);
    struct stat tstat;
    char tbuf[4];
    check(tfd2 >= 0 && fstat(tfd2, &tstat) == 0 && tstat.st_size == 0, "O_TRUNC empties the file")
    check(read(tfd2, tbuf, sizeof(tbuf)) == 0, "read after truncation returns 0")
    // Page 0 is now entirely past EOF: truncation unmapped it, accessing it raises SIGBUS (POSIX)
    check(access_signal(t) == SIGBUS, "access to mapped page past EOF raises SIGBUS")

    // Growing the file again must not bring back old data. Page 0 is within the file again: the mapping reloads it
    check(write(tfd2, "BB", 2) == 2, "grow truncated file")
    check(read_at(tfd2, 0, "BB") && t[0] == 'B' && t[1] == 'B' && t[2] == 0 && t[10] == 0,
          "old data does not reappear after growing")

    // Writes through the mapping keep working, and are tracked
    t[1] = 'Z';
    check(read_at(tfd2, 0, "BZ"), "write through mapping after truncation")
    check(munmap(t, page_size) == 0, "munmap truncated file mapping")

    // Mapping larger than the file: pages entirely past EOF raise SIGBUS, the last partial page reads zeros past EOF
    char* big = (char*)mmap(nullptr, 2 * page_size, PROT_READ, MAP_SHARED, tfd2, 0);
    check(big != MAP_FAILED && big[0] == 'B' && big[2] == 0, "last page reads zeros past EOF")
    check(access_signal(big + page_size) == SIGBUS, "access to page past EOF of a larger mapping raises SIGBUS")
    check(munmap(big, 2 * page_size) == 0, "munmap larger mapping")

    close(tfd2);
    close(tfd);

    // Restore the text file as the Makefile creates it, so that the test can run again, even after a reboot
    static constexpr char original[] = "this is a text file :D\n";
    const int rfd = open("/text-file.txt", O_RDWR | O_TRUNC);
    check(rfd >= 0 && write(rfd, original, sizeof(original) - 1) == sizeof(original) - 1, "restore text file")
    close(rfd);
    sleep(2); // Let the sync write it back

    return 0;
}