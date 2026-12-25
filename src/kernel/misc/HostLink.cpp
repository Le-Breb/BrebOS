#include "HostLink.h"

#include <kstring.h>
#include <stdarg.h> // NOLINT(*-deprecated-headers)

#include "../core/fb.h"
#include "../core/PIT.h"
#include "../core/system.h"

#define COMPILER_BARRIER() __asm__ volatile("" : : : "memory")

alignas(4096) HostLink::Ring HostLink::ring;
uint HostLink::write_pos = 0;
char HostLink::console_buf[CONSOLE_BUF_SIZE];
uint HostLink::console_len = 0;

namespace
{
    // Keeps lines from interleaving
    class InterruptGuard
    {
        uint eflags;

    public:
        InterruptGuard() { __asm__ volatile("pushf; pop %0; cli" : "=r"(eflags) : : "memory"); }
        ~InterruptGuard() { __asm__ volatile("push %0; popf" : : "r"(eflags) : "memory", "cc"); }
        InterruptGuard(const InterruptGuard&) = delete;
        InterruptGuard& operator=(const InterruptGuard&) = delete;
    };

    const char* channel_name(HostLink::Channel channel)
    {
        switch (channel)
        {
            case HostLink::Channel::Console: return "con";
            case HostLink::Channel::System: return "sys";
        }
        return "?";
    }
}

void HostLink::init()
{
    ring.size = RING_SIZE;
    ring.boot_id = (uint32_t)System::rdtsc();
    COMPILER_BARRIER();
    // Written last: the host only looks at the ring once the magic is there. Not a single literal, so that the magic
    // cannot be found elsewhere in the kernel image
    memcpy(ring.magic, "BREB", 4);
    memcpy(ring.magic + 4, "LINK", 4);

    printf(Channel::System, "boot");
}

void HostLink::put_raw(char c)
{
    ring.data[write_pos++ % RING_SIZE] = c;
}

void HostLink::put_escaped(char c)
{
    // Leave room for the longest escape sequence and the final line break
    if (write_pos - ring.head > MAX_LINE - 5)
        return;

    if (c == '\\')
    {
        put_raw('\\');
        put_raw('\\');
    }
    else if (c == '\n')
    {
        put_raw('\\');
        put_raw('n');
    }
    else if (c >= ' ' && c <= '~')
        put_raw(c);
    else
    {
        constexpr char digits[] = "0123456789abcdef";
        put_raw('\\');
        put_raw('x');
        put_raw(digits[(uint8_t)c >> 4]);
        put_raw(digits[c & 0xF]);
    }
}

void HostLink::begin_line(Channel channel)
{
    write_pos = ring.head;

    // Tell the host what is about to be overwritten before doing it
    if (const uint max_end = write_pos + MAX_LINE; max_end - ring.tail > RING_SIZE)
        ring.tail = max_end - RING_SIZE;
    COMPILER_BARRIER();

    put_raw('@');
    for (const char* name = channel_name(channel); *name; name++)
        put_raw(*name);
    put_raw(' ');

    char digits[10];
    uint n = 0;
    uint ms = PIT::get_tick() * CLOCK_TICK_MS;
    do
        digits[n++] = (char)('0' + ms % 10);
    while (ms /= 10);
    while (n)
        put_raw(digits[--n]);
    put_raw(' ');
}

void HostLink::end_line()
{
    put_raw('\n');
    COMPILER_BARRIER();
    ring.head = write_pos;
}

void HostLink::printf_char(char c, int* count)
{
    put_escaped(c);
    *count += 1;
}

void HostLink::printf_string(const char* str, int* count)
{
    for (; *str; str++)
        printf_char(*str, count);
}

void HostLink::printf(Channel channel, const char* format, ...)
{
    const InterruptGuard guard;

    va_list list;
    va_start(list, format);
    begin_line(channel);
    kvprintf(format, printf_char, printf_string, list);
    end_line();
    va_end(list);
}

void HostLink::send_console()
{
    if (!console_len)
        return;

    begin_line(Channel::Console);
    for (uint i = 0; i < console_len; i++)
        put_escaped(console_buf[i]);
    end_line();
    console_len = 0;
}

void HostLink::console_putchar(char c)
{
    const InterruptGuard guard;

    console_buf[console_len++] = c;
    if (c == '\n' || console_len == CONSOLE_BUF_SIZE)
        send_console();
}

void HostLink::flush_console()
{
    const InterruptGuard guard;
    send_console();
}
