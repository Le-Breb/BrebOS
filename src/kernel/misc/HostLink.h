#pragma once

#include <kstddef.h>
#include <stdint.h>

/**
 * Sends lines of text to the host, through a ring buffer that the host reads straight from the guest RAM (which QEMU
 * backs with a file, see utils/hostlink.py). Never blocks nor allocates: the oldest lines are overwritten.
 *
 * Line format: "@<channel> <uptime ms> <payload>\n". Non-printable characters and backslashes are escaped in payloads.
 */
class HostLink
{
public:
    enum class Channel
    {
        Console, // Text written to the framebuffer
        System, // Kernel events
        Process, // Process creation, replacement and termination
        Stat, // Periodic snapshots, see Stats. Uses its own ring so that they do not push the rest out
    };

    // Must be called before anything else, does not need any other kernel subsystem
    static void init();

    // Sends one line. Truncated if longer than MAX_LINE.
    __attribute__((format(printf, 2, 3)))
    static void printf(Channel channel, const char* format, ...);

    // Console text is sent when a line is complete or when flush_console is called
    static void console_putchar(char c);
    static void flush_console();

private:
    // Must be a power of two, as positions wrap around at 2^32.
    // Keep it small: GRUB puts the multiboot info ~1.7 MiB after the kernel, and it must stay below 4 MiB
    static constexpr uint MAIN_RING_SIZE = 1 << 18;
    static constexpr uint STAT_RING_SIZE = 1 << 16;
    static constexpr uint MAX_LINE = 2048;
    static constexpr uint CONSOLE_BUF_SIZE = 256;

    // Layout known by utils/hostlink.py, which finds rings by looking for the magic at the beginning of each page
    struct alignas(4096) RingHeader
    {
        char magic[8];
        uint32_t size;
        uint32_t boot_id; // Differs at each boot, so that the host notices resets
        // Positions only increase, the matching data offset is position % size
        volatile uint32_t head; // End of the last complete line
        volatile uint32_t tail; // Data before this position may be overwritten
        char name[8];
    };

    template <uint Size>
    struct Ring
    {
        RingHeader header;
        char data[Size];
    };

    static Ring<MAIN_RING_SIZE> main_ring;
    static Ring<STAT_RING_SIZE> stat_ring;
    static RingHeader* ring; // Ring of the line being written
    static uint write_pos;
    static char console_buf[CONSOLE_BUF_SIZE];
    static uint console_len;

    static void init_ring(RingHeader& header, const char* name, uint size);

    // These must be called with interrupts disabled
    static void begin_line(Channel channel);
    static void end_line();
    static void put_raw(char c);
    static void put_escaped(char c);
    static void send_console();

    // kvprintf callbacks
    static void printf_char(char c, int* count);
    static void printf_string(const char* str, int* count);
};
