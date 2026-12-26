#ifndef INCLUDE_FB_H
#define INCLUDE_FB_H

/* The I/O ports */
#include <kstddef.h>

#include <stdint.h>
#include "../utils/PSF.h"
#include <stdarg.h>

#define FB_BLACK        0x000000
#define FB_BLUE         0x0000AA
#define FB_GREEN        0x00AA00
#define FB_CYAN         0x00AAAA
#define FB_RED          0xAA0000
#define FB_MAGENTA      0xAA00AA
#define FB_BROWN        0xAA5500
#define FB_LIGHTGREY    0xAAAAAA
#define FB_LIGHTGRAY    0xAAAAAA
#define FB_DARKGREY     0x555555
#define FB_DARKGRAY     0x555555
#define FB_LIGHTBLUE    0x5555FF
#define FB_LIGHTGREEN   0x55FF55
#define FB_LIGHTCYAN    0x55FFFF
#define FB_LIGHTRED     0xFF5555
#define FB_LIGHTMAGENTA 0xFF55FF
#define FB_YELLOW       0xFFFF55
#define FB_WHITE        0xFFFFFF

#define CURSOR_END_LINE 0x0B
#define CURSOR_BEGIN_LINE 0x0A

#define WHITE_COLOR 0xFFFFFF
#define BLACK_COLOR 0

#define FLUSH_LOCKED_ACTION(ret, action) {\
FB::lock_flushing(); \
(ret) = (action); \
FB::unlock_flushing(); \
}

typedef unsigned char uchar;

class FB
{
    struct cell
    {
        uint32_t fb, bg;
        uint8_t c;
    };

    static uint32_t* fb;

    static uint caret_x, caret_y;
    static uint32_t FG, BG;

    static uint fb_width, fb_height, fb_pitch;
    static uint n_row;
    static uint characters_per_line;
    static uint characters_per_col;

    static uint dirty_start_y, dirty_end_y;
    static uint dirty_start_x, dirty_end_x;

    static uint fps;

    static cell* fb_shadow;
    static uint shadow_lim;
    static uint shadow_start;

    // What is currently on screen, indexed by screen position. Lets flush skip unchanged cells.
    static cell* fb_front;
    // Never stored by putchar (clamped below 255): an invalidated front cell matches nothing
    static constexpr uint8_t INVALID_CELL = 255;

    static bool lock_flush;
    static volatile bool ready_signal_requested;
    static bool show_cursor;

    static PSF1_font* font;
    static uint32_t* r_font;
    static char* glyphs;

    static uint progress_bar_height;
    static char progress_bar_percentage;
    static const void* progress_bar_owner;
    static constexpr char progress_char = (char)129;

    static void update_dirty_rect();

    // putchar, without sending the character to the host
    static void draw_char(unsigned short int c);

    // Only erases on screen: use putchar('\b') to delete a character
    static void delchar();

    static bool renders_same(const cell& a, const cell& b);

    /**
     * Force the next flushes to redraw the cells in [x0, x1) x [y0, y1), after something drew over them
     */
    static void invalidate_front(uint x0, uint y0, uint x1, uint y1);
public:
    /**
     * Draws a w*h rgb image on the framebuffer.
     * @note This directly writes in fb, bypassing the shadow buffer. Thus, flushing may overwrite parts of the image.
     * @param rgb rgb buffer
     * @param w width
     * @param h height
     */
    static void draw_rgb(const unsigned char* rgb, uint w, uint h);
    /**
     * Continuously refreshes the framebuffer (ie the display)
     * @details Draws the cursor, the progress bar, and the dirty rectangle
     */
    [[noreturn]]
    static void refresh_loop();

    /**
     * @return false if flushing is locked (nothing was drawn)
     */
    static bool flush();

    // Writes "READY" to the QEMU debug console once everything written so far is displayed (see utils/vm.py)
    static void request_ready_signal() { ready_signal_requested = true; }

    static void lock_flushing();

    static void unlock_flushing();

    static void init(uint fps);

    /**
     * Set foreground color
     * @param fg foreground code
     */
    static void set_fg(uint32_t fg);

    /**
     * Set background color
     * @param bg foreground code
     */
    static void set_bg(uint32_t bg);


    /**
     * Writes a character in the framebuffer at current cursor position. Scroll if needed.
    *
    * @param c The character
    */
    static void putchar(unsigned short int c);

    /** Clear the screen */
    static void clear_screen();

    /**
     * Clears the screen and draws a message inside a bordered box, centered both horizontally and vertically, then
     * flushes it to the display. Intended for full-screen notices (eg. shutdown screen) rather than regular console
     * output.
     * @param message message to display
     * @param fg text/border color
     * @param bg background color
     */
    static void draw_fullscreen_message(const char* message, uint32_t fg = FB_LIGHTGREY, uint32_t bg = FB_BLACK);

    /** Write a string
     *
     * @param buf String to print
     */
    static void write(const char* buf);

    static void write(const char* buf, uint len);

    /** Write an ok decorator without trailing newline */
    static void ok_decorator();

    /** Write a fatal decorator without trailing newline */
    static void error_decorator();

    /** Write an error decorator without trailing newline */
    static void fatal_error_decorator();

    /** Write an info decorator without trailing newline*/
    static void info_decorator();

    /** Write an warm decorator without trailing newline*/
    static void warn_decorator();

    /** Write an ok decorator */
    static void ok();

    /** Write a fatal error decorator */
    static void fatal_error();

    /** Write an error decorator */
    static void error();

    /** Write an info decorator */
    static void info();

    /** Write an info decorator */
    static void warn();

    /** Scroll one line up  */
    static void scroll(uint n);

    /**
     * Updates the percentage displayed by the progress bar
     * @param new_percentage new percentage to display
     * @param id unique identifier
     */
    static void update_progress_bar(char new_percentage, const void* id);

    /**
     * Try to obtain ownership over the progress bar. If the bar is used, does nothing. Otherwise, the bar owner is
     * set to id. This id will be needed for any further interaction with the bar.
     * @param id unique identifier
     * @return whether bar was successfully acquired
     */
    static bool try_acquire_progress_bar(const void* id);

    /**
     * Indicate that we do not need the progress bar anymore.
     * @param id unique identifier used to acquire the bar
     * @note This function can be called even if try_acquire_progress_bar failed
     */
    static void release_progres_bar(const void* id);

    struct vbe_mode_info_structure {
        uint16_t attributes;		// deprecated, only bit 7 should be of interest to you, and it indicates the mode supports a linear frame buffer.
        uint8_t window_a;			// deprecated
        uint8_t window_b;			// deprecated
        uint16_t granularity;		// deprecated; used while calculating bank numbers
        uint16_t window_size;
        uint16_t segment_a;
        uint16_t segment_b;
        uint32_t win_func_ptr;		// deprecated; used to switch banks from protected mode without returning to real mode
        uint16_t pitch;			// number of bytes per horizontal line
        uint16_t width;			// width in pixels
        uint16_t height;			// height in pixels
        uint8_t w_char;			// unused...
        uint8_t y_char;			// ...
        uint8_t planes;
        uint8_t bpp;			// bits per pixel in this mode
        uint8_t banks;			// deprecated; total number of banks in this mode
        uint8_t memory_model;
        uint8_t bank_size;		// deprecated; size of a bank, almost always 64 KB but may be 16 KB...
        uint8_t image_pages;
        uint8_t reserved0;

        uint8_t red_mask;
        uint8_t red_position;
        uint8_t green_mask;
        uint8_t green_position;
        uint8_t blue_mask;
        uint8_t blue_position;
        uint8_t reserved_mask;
        uint8_t reserved_position;
        uint8_t direct_color_attributes;

        uint32_t framebuffer;		// physical address of the linear frame buffer; write here to draw to the screen
        uint32_t off_screen_mem_off;
        uint16_t off_screen_mem_size;	// size of memory in the framebuffer but not being displayed on the screen
        uint8_t reserved1[206];
    } __attribute__ ((packed));
};

/**
 * Prints a formatted string the same way the usual printf would.
 * This function has the same name as in libc, which the kernel is linked to.
 * However, libc printf uses a syscall to display a character, while this function doesn't.
 * Hopefully, there is no compilation conflict, and kernel calls to printf execute this function, not the one in libc.
 * This function is way faster than the libc version as it bypasses syscalls (we're already in the kernel, no need for
 * syscalls).
 * If libc printf was called, this would be very bad as we'd have syscalls calling syscalls (a syscall that calls printf
 * which uses syscalls). This would be very poor and stupid in terms of performance, and would probably not run
 * properly (I guess ?)
 */
__attribute__ ((format (printf, 1, 2))) int printf(const char* format, ...);

__attribute__ ((format (printf, 1, 2))) int printf_error(const char* format, ...);

__attribute__ ((format (printf, 1, 2))) int printf_info(const char* format, ...);

__attribute__((format(printf, 2, 3))) int sprintf(char* str, const char *format, ...);

[[noreturn]]
__attribute__ ((format (printf, 1, 2))) int irrecoverable_error(const char* format, ...);

__attribute__ ((format (printf, 1, 2))) int printf_warn(const char* format, ...);

[[noreturn]]
void irrecoverable_error_aux(const char* format, va_list list);

int printf_error_aux(const char* format, va_list list);

int sprintf_aux(char* str, const char* format, va_list list);

int kvprintf(const char* format, void (*output_char_func)(char, int*), void (*output_string_func)(const char*, int*), va_list list);
#endif /* INCLUDE_FB_H */
