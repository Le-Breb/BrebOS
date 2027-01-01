#include "fb.h"

#include <kctype.h>
#include <stdarg.h> // NOLINT(*-deprecated-headers)
#include <wctype.h> // NOLINT(*-deprecated-headers)
#include <kstring.h>

#include "memory/memory.h"
#include "PIT.h"
#include "interrupts.h"
#include "keyboard.h"
#include "system.h"
#include "../misc/debugcon.h"
#include "../misc/HostLink.h"
#include "../file_management/FileInterface.h"

extern char _binary_Lat15_VGA16_psf_start[]; // NOLINT(*-reserved-identifier)

uint32_t* FB::fb = nullptr;

uint FB::caret_x = 0;
uint FB::caret_y = 0;
uint32_t FB::FG = FB_WHITE;
uint32_t FB::BG = FB_BLACK;

uint FB::fb_width = 0;
uint FB::fb_height = 0;
uint FB::fb_pitch = 0;
uint FB::n_row = 0;
uint FB::characters_per_line = 0;
uint FB::characters_per_col = 0;

uint FB::dirty_start_y = 0;
uint FB::dirty_start_x = 0;
uint FB::dirty_end_y = 0;
uint FB::dirty_end_x = 0;

uint FB::fps = 0;

// Copy of framebuffer for double buffering. Whenever we want to read some pixel, we use this buffer instead of fb.
// That way, we gain a lot ot time :D
FB::cell* FB::fb_shadow = nullptr;
uint FB::shadow_lim = 0;
uint FB::shadow_start = 0;

FB::cell* FB::fb_front = nullptr;

bool FB::lock_flush = false;
volatile bool FB::ready_signal_requested = false;
bool FB::show_cursor = false;

PSF1_font* FB::font = (PSF1_font*)_binary_Lat15_VGA16_psf_start;
uint32_t* FB::r_font = nullptr;
char* FB::glyphs = (char*)((PSF1_font*)_binary_Lat15_VGA16_psf_start + 1);

uint FB::progress_bar_height = 0;
char FB::progress_bar_percentage = 0;
const void* FB::progress_bar_owner = nullptr;


void FB::scroll(uint n)
{
	shadow_start = (shadow_start + n * characters_per_line) % shadow_lim;

	// Clear the last n lines
	uint shadow_row_base_off = shadow_start + (characters_per_col - n) * characters_per_line;
	for (uint y = 0; y < n; y++)
	{
		auto shadow_off = shadow_row_base_off + y * characters_per_line;
		if (shadow_off >= shadow_lim)
			shadow_off -= shadow_lim;

		cell* shadow_row = fb_shadow + shadow_off;
		for (uint x = 0; x < characters_per_line; x++)
			shadow_row[x].c = '\0';
	}

	caret_y -= n;
	dirty_start_y = dirty_start_x = 0;
	dirty_end_y = characters_per_col;
	dirty_end_x = characters_per_line;
}

void FB::delchar()
{
	if (!caret_x && !caret_y)
		return;

	// Go back to the end of the previous line if needed
	if (!caret_x)
	{
		caret_y--;
		caret_x = characters_per_line;
	}
	caret_x--;

	// Erase the character. draw_char moves the caret, possibly to the next line
	const uint x = caret_x, y = caret_y;
	draw_char(' ');
	caret_x = x;
	caret_y = y;
}

void FB::update_progress_bar(char new_percentage, const void* id)
{
	if (id != progress_bar_owner)
		return;

	progress_bar_percentage = new_percentage;
}

bool FB::try_acquire_progress_bar(const void* id)
{
	if (progress_bar_owner)
		return false;

	progress_bar_owner = id;
	return true;
}

void FB::release_progres_bar(const void* id)
{
	if (progress_bar_owner != id)
		return;

	dirty_start_y = 0;
	dirty_end_y = dirty_end_y > 1 ? dirty_end_y : 1;
	dirty_start_x = 0;
	dirty_end_x = characters_per_line;
	invalidate_front(0, 0, characters_per_line, 1);
	progress_bar_owner = nullptr;
}

#define PUTCHAR_PIXEL(fb_dst, shadow_dst, col, px_x) \
{\
fb_dst[px_x] = col;\
shadow_dst[px_x] = col;\
}


void FB::putchar(unsigned short int c)
{
	HostLink::console_putchar((char)c);
	draw_char(c);
}

void FB::draw_char(
	/* note that this is int, not char as it's a unicode character */
	unsigned short int c)
{
	// Write default character is not ASCII
	if (c >= 255)
		c = 0xDB;

	// Spaces are stored as empty cells, so flush sees them as equal
	auto cc = c == ' ' ? (uint8_t)'\0' : (uint8_t)c;

	// Delete character
	if (c == '\b')
	{
		delchar();
		return;
	}

	// Handle line break
	if (c == '\n')
	{
		update_dirty_rect();
		caret_y++;
		caret_x = 0;

		// Scroll if buffer full
		if (caret_y >= characters_per_col)
			scroll(1);

		return;
	}

	update_dirty_rect();

	// Write character
	auto shadow_off = shadow_start + caret_y * characters_per_line + caret_x;
	if (shadow_off >= shadow_lim)
		shadow_off -= shadow_lim;
	fb_shadow[shadow_off] = {FG, BG, cc};

	// Advance to next character
	caret_x++;

	// Go to next line if needed
	if (caret_x == characters_per_line)
	{
		caret_y++;
		caret_x = 0;

		// Scroll if buffer full
		if (caret_y >= characters_per_col)
			scroll(1);
		else
			update_dirty_rect();
	}
	else
		update_dirty_rect();
}

void FB::lock_flushing()
{
	lock_flush = true;
}

void FB::unlock_flushing()
{
	lock_flush = false;
	flush();
}

void FB::clear_screen()
{
	HostLink::console_putchar('\f');

    for (uint i = 0; i < shadow_lim; i++)
	    fb_shadow[i] = {FG, BG, '\0'};

    caret_x = caret_y = 0;
	dirty_start_x = dirty_start_y = 0;
	dirty_end_x = characters_per_line;
	dirty_end_y = characters_per_col;
}

void FB::draw_fullscreen_message(const char* message, uint32_t fg, uint32_t bg)
{
	set_fg(fg);
	set_bg(bg);
	clear_screen();

	auto len = (uint)strlen(message);
	uint box_w = len + 4; // borders + 1 space padding on each side
	if (box_w > characters_per_line)
		box_w = characters_per_line;
	uint box_h = 5; // top border, blank, text, blank, bottom border
	uint box_x = (characters_per_line - box_w) / 2;
	uint box_y = (characters_per_col - box_h) / 2;

	caret_x = box_x;
	caret_y = box_y;
	draw_char('+');
	for (uint i = 0; i < box_w - 2; i++)
		draw_char('-');
	draw_char('+');

	caret_x = box_x;
	caret_y = box_y + 1;
	draw_char('|');
	caret_x = box_x + box_w - 1;
	draw_char('|');

	caret_x = box_x;
	caret_y = box_y + 2;
	draw_char('|');
	draw_char(' ');
	write(message);
	draw_char(' ');
	draw_char('|');

	caret_x = box_x;
	caret_y = box_y + 3;
	draw_char('|');
	caret_x = box_x + box_w - 1;
	draw_char('|');

	caret_x = box_x;
	caret_y = box_y + 4;
	draw_char('+');
	for (uint i = 0; i < box_w - 2; i++)
		draw_char('-');
	draw_char('+');

	flush();
}

void FB::write(const char* buf)
{
	auto len = strlen(buf);
	for (uint i = 0; i < len; i++)
		putchar(buf[i]);
}

void FB::write(const char* buf, uint len)
{
	for (uint i = 0; i < len; i++)
		putchar(buf[i]);
}

void FB::ok()
{
    ok_decorator();
    putchar('\n');
}

void FB::fatal_error()
{
	fatal_error_decorator();
	putchar('\n');
}

void FB::error()
{
    error_decorator();
    putchar('\n');
}

void FB::info()
{
    info_decorator();
    putchar('\n');
}

void FB::warn()
{
    warn_decorator();
    putchar('\n');
}

#define decorator(text, color) \
	putchar('['); \
	set_fg(color); \
	write(#text); \
	set_fg(FB_WHITE); \
	putchar(']');

void FB::ok_decorator()
{
	decorator(OK, FB_GREEN);
}

void FB::error_decorator()
{
	decorator(ERROR, FB_RED);
}

void FB::fatal_error_decorator()
{
	decorator(FATAL ERROR, FB_RED);
}

void FB::info_decorator()
{
	decorator(INFO, FB_BLUE);
}

void FB::warn_decorator()
{
	decorator(WARN, FB_BROWN);
}

void FB::set_fg(uint32_t fg)
{
    FG = fg;
}

void FB::set_bg(uint32_t bg)
{
    BG = bg;
}

bool FB::renders_same(const cell& a, const cell& b)
{
	// Empty cells only show their bg
	return a.c == b.c && a.bg == b.bg && (a.c == '\0' || a.fb == b.fb);
}

void FB::invalidate_front(uint x0, uint y0, uint x1, uint y1)
{
	x1 = x1 < characters_per_line ? x1 : characters_per_line;
	y1 = y1 < characters_per_col ? y1 : characters_per_col;

	for (uint y = y0; y < y1; y++)
		for (uint x = x0; x < x1; x++)
			fb_front[y * characters_per_line + x].c = INVALID_CELL;
}

void FB::update_dirty_rect()
{
	dirty_start_y = caret_y < dirty_start_y ? caret_y : dirty_start_y;
	dirty_end_y = caret_y + 1 > dirty_end_y ? caret_y + 1 : dirty_end_y;
	dirty_start_x = caret_x < dirty_start_x ? caret_x : dirty_start_x;
	dirty_end_x = caret_x + 1 > dirty_end_x ? caret_x + 1 : dirty_end_x;
}

void FB::draw_rgb(const unsigned char* rgb, uint w, uint h)
{
	uint i = 0;
	for (uint y = 0; y < h; y++)
	{
		for (uint x = 0; x < w ; x++)
		{
			auto pixel_index = (y * w + x) * 3;
			auto r = rgb[pixel_index + 0];
			auto g = rgb[pixel_index + 1];
			auto b = rgb[pixel_index + 2];
			fb[i++] = 0xff000000 | (r << 16) | (g << 8) | b;

			//i %= fb_width * fb_height;
		}

		i += fb_width - w;
		//i %= fb_width * fb_height;
	}

	invalidate_front(0, 0, (w + 7) / 8, (h + font->characterSize - 1) / font->characterSize);
}

[[noreturn]]
void FB::refresh_loop()
{
	// Cursor is shown during one second, hidden the second one, and then ticks are reset
	static const uint frame_duration = 1000 / fps;
	static uint tick = 0;

	while (true)
	{
		show_cursor = tick <= fps;
		PIT::sleep(frame_duration - CLOCK_TICK_MS); // Sleeping lasts up to one tick longer

		// Consume the request before flushing: everything written before it was made is then part of this flush
		const bool ready_requested = ready_signal_requested;
		ready_signal_requested = false;
		TTY::flush_echo();
		if (flush())
		{
			if (ready_requested)
			{
				HostLink::printf(HostLink::Channel::System, "ready");
				debugcon_puts("READY\n");
			}
		}
		else if (ready_requested)
			ready_signal_requested = true; // Flush skipped, retry on next frame

		tick++;
		if (tick == 2 * fps) // % 2 * FPs
			tick = 0;
	}
}

bool FB::flush()
{
	HostLink::flush_console();

	if (lock_flush)
		return false;

	auto cursor_shadow_off = shadow_start + caret_y * characters_per_line + caret_x;
	if (cursor_shadow_off >= shadow_lim)
		cursor_shadow_off -= shadow_lim;

	// Draw cursor
	if (show_cursor)
		fb_shadow[cursor_shadow_off] = {FG, BG, '_'};

	// Compute fb base offsets
	auto fb_y_off = dirty_start_y * font->characterSize * n_row;
	auto fb_x_off = dirty_start_x * 8;
	auto fb_start = fb + fb_y_off + fb_x_off;

	// Compute shadow base offsets
	auto shadow_y_off = dirty_start_y * characters_per_line + shadow_start;
	auto shadow_off = shadow_y_off + dirty_start_x;

	// Compute dirty rectangle dimensions
	auto n_y = dirty_end_y - dirty_start_y;
	auto n_x = dirty_end_x - dirty_start_x;

	for (uint y = 0; y < n_y; y++)
	{
		// Compute shadow row offset
		auto shadow_y_off2 = shadow_off + y * characters_per_line;
		if (shadow_y_off2 >= shadow_lim)
			shadow_y_off2 -= shadow_lim;
		auto front_row = fb_front + (dirty_start_y + y) * characters_per_line + dirty_start_x;
		// Compute fb row offset
		auto by = y * font->characterSize;

		for (uint x = 0; x < n_x; x++)
		{
			// Get cell info
			auto cell = fb_shadow[shadow_y_off2 + x];

			// Skip cells already on screen
			if (renders_same(cell, front_row[x]))
				continue;
			front_row[x] = cell;

			uint8_t c = cell.c;
			auto fg = cell.fb;
			auto bg = cell.bg;
			auto glyph = &r_font[c * font->characterSize * 8];

			// Compute column offset
			auto x8 = x * 8;

			// Draw character
			for (uint px_y = 0; px_y < font->characterSize; px_y++)
			{
				auto bytes = glyph + px_y * 8; // Get glyph row
				auto fb_dst = &fb_start[(by + px_y) * n_row + x8]; // Get fb row

				// Write pixels
				fb_dst[0] = bytes[0] ? fg : bg;
				fb_dst[1] = bytes[1] ? fg : bg;
				fb_dst[2] = bytes[2] ? fg : bg;
				fb_dst[3] = bytes[3] ? fg : bg;
				fb_dst[4] = bytes[4] ? fg : bg;
				fb_dst[5] = bytes[5] ? fg : bg;
				fb_dst[6] = bytes[6] ? fg : bg;
				fb_dst[7] = bytes[7] ? fg : bg;
			}
		}
	}

	 // Erase cursor from shadow as it is temporary
	fb_shadow[cursor_shadow_off] = {FG, BG, '\0'};

	// Reset dirty rectangle dimensions
	dirty_start_x = caret_x;
	dirty_start_y = caret_y;
	dirty_end_y = caret_y + 1;
	dirty_end_x = caret_x + 1;

	// Draw progress bar if needed
	if (progress_bar_owner)
	{
		// Draw bar
		const uint n_full = (uint)((float)progress_bar_percentage * (float)fb_width / 100.f);
		for (uint y = 0; y < progress_bar_height; y++)
		{
			for (uint x = 0; x < n_full; x++)
				fb[y * n_row + x] = FG;
			// Clear the rest ot the line
			for (uint i = n_full; i < fb_width; i++)
				fb[y * n_row + i] = BG;
		}
	}

	return true;
}

void FB::init(uint fps)
{
	uint framebuffer_addr = 0;
	if (Multiboot::is_used)
	{
		auto fb_tag = (multiboot_tag_framebuffer*)Multiboot::get_tag(MULTIBOOT_TAG_TYPE_FRAMEBUFFER);

		if (!fb_tag)
			irrecoverable_error("Cannot find framebuffer multiboot tag");
		if (fb_tag->framebuffer_type != MULTIBOOT_FRAMEBUFFER_TYPE_RGB)
			irrecoverable_error("Framebuffer is not in RGB mode");
		/*if (fb_tag->framebuffer_type != MULTIBOOT_FRAMEBUFFER_TYPE_EGA_TEXT)
			irrecoverable_error("Framebuffer is not in EGA text mode");*/
		if (fb_tag->framebuffer_bpp != 32)
			irrecoverable_error("Framebuffer has bpp != 32");

		auto rgb_tag = (multiboot_tag_framebuffer_rgb*)(fb_tag + 1);

		if (rgb_tag->framebuffer_red_field_position != 16 || rgb_tag->framebuffer_red_mask_size != 8 ||
			rgb_tag->framebuffer_green_field_position != 8 || rgb_tag->framebuffer_green_mask_size != 8 ||
			rgb_tag->framebuffer_blue_field_position != 0 || rgb_tag->framebuffer_blue_mask_size != 8)
			irrecoverable_error("Unsupported RGB layout");

		fb_width = fb_tag->framebuffer_width;
		fb_height = fb_tag->framebuffer_height;
		fb_pitch = fb_tag->framebuffer_pitch;
		framebuffer_addr = fb_tag->framebuffer_addr;
	}
	else
	{
		uint fb_mode_info_buffer_addr = Memory::phys_to_virt_addr(Memory::FB_MODE_INFO_ADDR_WHEN_CUSTOM_BOOTLOADER_USED).expect("%s: phys_to_virt_addr failed", __PRETTY_FUNCTION__);
		auto mode_info = (vbe_mode_info_structure*)fb_mode_info_buffer_addr;
		fb_width = mode_info->width;
		fb_height = mode_info->height;
		fb_pitch = mode_info->pitch;
		framebuffer_addr = mode_info->framebuffer;
	}

	n_row = fb_pitch / sizeof(uint32_t);

	auto fb_size = fb_pitch * fb_height;
	if (!((fb = (uint32_t*)Memory::register_physical_data(framebuffer_addr, fb_size))))
		irrecoverable_error("Cannot map framebuffer");

	progress_bar_height = font->characterSize / 2;
	characters_per_line = fb_width / 8;
	characters_per_col = fb_height / font->characterSize;
	shadow_lim = characters_per_line * characters_per_col;
	fb_shadow = new cell[shadow_lim];
	fb_front = new cell[shadow_lim];
	invalidate_front(0, 0, characters_per_line, characters_per_col);
	FB::fps = fps;

	FG = WHITE_COLOR;
	BG = BLACK_COLOR;

	// Initialize rasterized font
	r_font = new uint32_t[font->characterSize * 8 * 255];
	for (uint i = 0; i < 255; i++)
	{
		auto glyph = &glyphs[i * font->characterSize];
		auto i_off = i * font->characterSize * 8;
		for (uint y = 0; y < font->characterSize; y++)
		{
			auto line = glyph[y];
			auto dest = &r_font[i_off + y * 8];
			dest[0] = line & 0x80 ? FG : BG;
			dest[1] = line & 0x40 ? FG : BG;
			dest[2] = line & 0x20 ? FG : BG;
			dest[3] = line & 0x10 ? FG : BG;
			dest[4] = line & 0x08 ? FG : BG;
			dest[5] = line & 0x04 ? FG : BG;
			dest[6] = line & 0x02 ? FG : BG;
			dest[7] = line & 0x01 ? FG : BG;
		}
	}

	// Make character 0 representation to be empty
	memset(r_font, 0, font->characterSize * 8 * sizeof(uint32_t));

    /*outb(FB_COMMAND_PORT, CURSOR_END_LINE); // set the cursor end line to 15
    outb(FB_DATA_PORT, 0x0F);

    outb(FB_COMMAND_PORT, CURSOR_BEGIN_LINE); // set the cursor start line to 14 and enable cursor visibility
    outb(FB_DATA_PORT, 0x0E);*/
	HostLink::printf(HostLink::Channel::System, "screen cols=%u rows=%u", characters_per_line, characters_per_col);
    clear_screen();
}

char* k__int_str(intmax_t i, char b[], int base, uint plusSignIfNeeded, uint spaceSignIfNeeded,
                 int paddingNo, uint justify, uint zeroPad)
{
    char digit[32] = {0};
    memset(digit, 0, 32);
    strcpy(digit, "0123456789");

    if (base == 16)
    {
        strcat(digit, "ABCDEF");
    }
    else if (base == 17)
    {
        strcat(digit, "abcdef");
        base = 16;
    }

    char* p = b;
    if (i < 0)
    {
        *p++ = '-';
        i *= -1;
    }
    else if (plusSignIfNeeded)
    {
        *p++ = '+';
    }
    else if (!plusSignIfNeeded && spaceSignIfNeeded)
    {
        *p++ = ' ';
    }

    intmax_t shifter = i;
    do
    {
        ++p;
        shifter = shifter / base;
    }
    while (shifter);

    *p = '\0';
    do
    {
        *--p = digit[i % base];
        i = i / base;
    }
    while (i);

    int padding = paddingNo - (int)strlen(b);
    if (padding < 0) padding = 0;

    if (justify)
    {
        while (padding--)
        {
            if (zeroPad)
            {
                b[strlen(b)] = '0';
            }
            else
            {
                b[strlen(b)] = ' ';
            }
        }
    }
    else
    {
        char a[256] = {0};
        while (padding--)
        {
            if (zeroPad)
            {
                a[strlen(a)] = '0';
            }
            else
            {
                a[strlen(a)] = ' ';
            }
        }
        strcat(a, b);
        strcpy(b, a);
    }

    return b;
}

int kvprintf(const char* format, void (*output_char_func)(char, int*), void (*output_string_func)(const char*, int*), va_list list)
{
	int chars = 0;
	char intStrBuffer[256] = {0};

	for (int i = 0; format[i]; ++i)
	{

		char specifier = '\0';
		char length = '\0';

		int lengthSpec = 0;
		int precSpec = 0;
		uint leftJustify = 0;
		uint zeroPad = 0;
		uint spaceNoSign = 0;
		uint altForm = 0;
		uint plusSign = 0;
		uint emode = 0;
		int expo = 0;

		if (format[i] == '%')
		{
			++i;

			uint extBreak = 0;
			while (1)
			{

				switch (format[i])
				{
					case '-':
						leftJustify = 1;
						++i;
						break;

					case '+':
						plusSign = 1;
						++i;
						break;

					case '#':
						altForm = 1;
						++i;
						break;

					case ' ':
						spaceNoSign = 1;
						++i;
						break;

					case '0':
						zeroPad = 1;
						++i;
						break;

					default:
						extBreak = 1;
						break;
				}

				if (extBreak) break;
			}

			while (isdigit(format[i]))
			{
				lengthSpec *= 10;
				lengthSpec += format[i] - 48;
				++i;
			}

			if (format[i] == '*')
			{
				lengthSpec = va_arg(list, int);
				++i;
			}

			if (format[i] == '.')
			{
				++i;
				while (isdigit(format[i]))
				{
					precSpec *= 10;
					precSpec += format[i] - 48;
					++i;
				}

				if (format[i] == '*')
				{
					precSpec = va_arg(list, int);
					++i;
				}
			}
			else
			{
				precSpec = 6;
			}

			if (format[i] == 'h' || format[i] == 'l' || format[i] == 'j' ||
				format[i] == 'z' || format[i] == 't' || format[i] == 'L')
			{
				length = format[i];
				++i;
				if (format[i] == 'h')
				{
					length = 'H';
				}
				else if (format[i] == 'l')
				{
					length = 'q';
					++i;
				}
			}
			specifier = format[i];

			memset(intStrBuffer, 0, 256);

			int base = 10;
			if (specifier == 'o')
			{
				base = 8;
				specifier = 'u';
				if (altForm)
				{
					output_string_func("0", &chars);
				}
			}
			if (specifier == 'p')
			{
				base = 16;
				length = 'z';
				specifier = 'u';
			}
			switch (specifier)
			{
				case 'X':
					base = 16;
					// fallthrough
				case 'x':
					base = base == 10 ? 17 : base;
					if (altForm)
					{
						output_string_func("0x", &chars);
					}
					// fallthrough
				case 'u':
				{
					switch (length)
					{
						case 0:
						{
							uint integer = va_arg(list, uint);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						case 'H':
						{
							unsigned char integer = (unsigned char) va_arg(list, uint);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						case 'h':
						{
							unsigned short int integer = va_arg(list, uint);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						case 'l':
						{
							unsigned long integer = va_arg(list, unsigned long);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						case 'q':
						{
							unsigned long long integer = va_arg(list, unsigned long long);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						case 'j':
						{
							uintmax_t integer = va_arg(list, uintmax_t);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						case 'z':
						{
							size_t integer = va_arg(list, size_t);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						case 't':
						{
							ptrdiff_t integer = va_arg(list, ptrdiff_t);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						default:
							break;
					}
					break;
				}

				case 'd':
				case 'i':
				{
					switch (length)
					{
						case 0:
						{
							int integer = va_arg(list, int);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						case 'H':
						{
							signed char integer = (signed char) va_arg(list, int);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						case 'h':
						{
							short int integer = va_arg(list, int);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						case 'l':
						{
							long integer = va_arg(list, long);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						case 'q':
						{
							long long integer = va_arg(list, long long);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						case 'j':
						{
							intmax_t integer = va_arg(list, intmax_t);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						case 'z':
						{
							size_t integer = va_arg(list, size_t);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						case 't':
						{
							ptrdiff_t integer = va_arg(list, ptrdiff_t);
							k__int_str(integer, intStrBuffer, base, plusSign, spaceNoSign, lengthSpec, leftJustify,
									  zeroPad);
							output_string_func(intStrBuffer, &chars);
							break;
						}
						default:
							break;
					}
					break;
				}

				case 'c':
				{
					if (length == 'l')
					{
						output_char_func(va_arg(list, wint_t), &chars);
					}
					else
					{
						output_char_func(va_arg(list, int), &chars);
					}

					break;
				}

				case 's':
				{
					output_string_func(va_arg(list, char*), &chars);
					break;
				}

				case 'n':
				{
					switch (length)
					{
						case 'H':
							*(va_arg(list, signed char*)) = chars;
							break;
						case 'h':
							*(va_arg(list, short int*)) = chars;
							break;

						case 0:
						{
							int* a = va_arg(list, int*);
							*a = chars;
							break;
						}

						case 'l':
							*(va_arg(list, long*)) = chars;
							break;
						case 'q':
							*(va_arg(list, long long*)) = chars;
							break;
						case 'j':
							*(va_arg(list, intmax_t*)) = chars;
							break;
						case 'z':
							*(va_arg(list, size_t*)) = chars;
							break;
						case 't':
							*(va_arg(list, ptrdiff_t*)) = chars;
							break;
						default:
							break;
					}
					break;
				}

				case 'e':
				case 'E':
					emode = 1;
					// fallthrough

				case 'f':
				case 'F':
				case 'g':
				case 'G':
				{
					double floating = va_arg(list, double);

					const uint negative = floating < 0;
					if (negative)
					{
						floating = -floating;
					}

					if (emode && floating != 0)
					{
						while (floating >= 10)
						{
							floating /= 10;
							++expo;
						}
						while (floating < 1)
						{
							floating *= 10;
							--expo;
						}
					}

					// Round once on the scaled value so that carries propagate into the integer part (0.999 -> 1.00)
					intmax_t scale = 1;
					for (int p = 0; p < precSpec; ++p)
					{
						scale *= 10;
					}
					intmax_t scaled = (intmax_t) (floating * (double) scale + 0.5);
					if (emode && scaled >= 10 * scale)
					{
						// Rounding produced 10.xx: renormalize
						scaled /= 10;
						++expo;
					}
					const intmax_t intPart = scaled / scale;
					const intmax_t decPlaces = scaled % scale;

					const char sign = negative ? '-' : plusSign ? '+' : spaceNoSign ? ' ' : 0;

					// Build the whole number in a buffer so that width/justification apply to all of it
					char floatBuffer[256] = {0};
					uint len = 0;
					if (sign)
					{
						floatBuffer[len++] = sign;
					}
					const uint digitsStart = len;

					k__int_str(intPart, intStrBuffer, 10, 0, 0, 0, 0, 0);
					strcpy(floatBuffer + len, intStrBuffer);
					len += strlen(intStrBuffer);

					if (precSpec || altForm)
					{
						floatBuffer[len++] = '.';
					}
					if (precSpec)
					{
						k__int_str(decPlaces, intStrBuffer, 10, 0, 0, precSpec, 0, 1);
						strcpy(floatBuffer + len, intStrBuffer);
						len += strlen(intStrBuffer);
					}

					if (emode)
					{
						floatBuffer[len++] = specifier;
						floatBuffer[len++] = expo < 0 ? '-' : '+';
						k__int_str(expo < 0 ? -expo : expo, intStrBuffer, 10, 0, 0, 2, 0, 1);
						strcpy(floatBuffer + len, intStrBuffer);
						len += strlen(intStrBuffer);
					}

					int padding = lengthSpec - (int) len;
					if (leftJustify)
					{
						output_string_func(floatBuffer, &chars);
						while (padding-- > 0)
						{
							output_char_func(' ', &chars);
						}
					}
					else if (zeroPad)
					{
						// Zeros go between the sign and the digits
						if (sign)
						{
							output_char_func(sign, &chars);
						}
						while (padding-- > 0)
						{
							output_char_func('0', &chars);
						}
						output_string_func(floatBuffer + digitsStart, &chars);
					}
					else
					{
						while (padding-- > 0)
						{
							output_char_func(' ', &chars);
						}
						output_string_func(floatBuffer, &chars);
					}

					break;
				}

				case '%':
					output_char_func('%', &chars);
					break;

				case 'a':
				case 'A':
					//ACK! Hexadecimal floating points...
					break;

				default:
					break;
			}

		}
		else
		{
			output_char_func(format[i], &chars);
		}
	}

	return chars;
}

#define string_method_of_char_method_name(method) method##_string

#define string_version_of_char_method(method_name) \
	void string_method_of_char_method_name(method_name)(const char* c, int* a) \
	{ \
		for (int i = 0; c[i]; ++i) \
		{ \
			method_name(c[i], a); \
		} \
	}

void kprintf_output(char c, int* a)
{
	FB::putchar(c);
	*a += 1;
}

string_version_of_char_method(kprintf_output)

static char* ksprintf_buf = nullptr;
void ksprintf_output(char c, int* a)
{
  	*ksprintf_buf++ = c;
    *a += 1;
}

string_version_of_char_method(ksprintf_output)

#define output_funcs(method_name) method_name, string_method_of_char_method_name(method_name)

__attribute__ ((format (printf, 1, 2))) int printf(const char* format, ...)
{
	va_list list;
	va_start (list, format);
	int i = kvprintf(format, output_funcs(kprintf_output), list);
	va_end (list);
	return i;
}

int sprintf_aux(char* str, const char* format, va_list list)
{
  	ksprintf_buf = str;
	const int i = kvprintf(format, output_funcs(ksprintf_output), list);
	ksprintf_buf = nullptr;
	return i;
}

__attribute__((format(printf, 2, 3))) int sprintf(char* str, const char *format, ...)
{
	va_list list;
	va_start (list, format);
	int i = sprintf_aux(str, format, list);
	va_end (list);
	return i;
}

#define MSG_PRINTF(type, format) { \
    FB::type##_decorator(); \
    FB::putchar(' '); \
    va_list list; \
    va_start(list, format); \
    int i = kvprintf(format, output_funcs(kprintf_output), list); \
    va_end(list); \
    FB::putchar(' '); \
    FB::type(); \
    return i; \
}

__attribute__ ((format (printf, 1, 2))) int printf_error(const char* format, ...)
{
    MSG_PRINTF(error, format)
}

int printf_error_aux(const char* format, va_list list)
{
    FB::error_decorator();
    FB::putchar(' ');
    const int i = kvprintf(format, output_funcs(kprintf_output), list);
    FB::putchar(' ');
    FB::error();
    return i;
}

__attribute__ ((format (printf, 1, 2))) int printf_info(const char* format, ...)
{
    MSG_PRINTF(info, format)
}

int printf_warn(const char* format, ...)
{
    MSG_PRINTF(warn, format)
}

[[noreturn]]
void irrecoverable_error_aux(const char* format, va_list list)
{
	Interrupts::disable_asm(); // Nothing else must run from now on

	FB::fatal_error_decorator();
	FB::putchar(' ');
	kvprintf(format, output_funcs(kprintf_output), list);
	FB::putchar(' ');
	FB::fatal_error();
	FB::write("Press any key to continue...\n");
	FB::flush();

	HostLink::printf(HostLink::Channel::System, "panic");
	debugcon_puts("PANIC\n");

	// Skip System::shutdown, as its cleanup relies on a kernel state that can't be trusted anymore
	Keyboard::poll_key_press();
	System::power_off();
}

[[noreturn]]
__attribute__ ((format (printf, 1, 2))) int irrecoverable_error(const char* format, ...)
{
	va_list list;
	va_start(list, format);
	irrecoverable_error_aux(format, list);
	va_end(list);
}
