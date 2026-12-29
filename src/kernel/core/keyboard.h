#ifndef INCLUDE_KEYBOARD_H
#define INCLUDE_KEYBOARD_H

#define KBD_DATA_PORT   0x60
#define KBD_STATUS_PORT 0x64

#define KBD_STATUS_OUTPUT_FULL  (1 << 0)
#define KBD_STATUS_MOUSE_DATA   (1 << 5)

class Keyboard
{
	static char kbd_US[128];

	static void handle_char(unsigned char c);
public:
	static void init();

	static void interrupt_handler();

	/**
	 *  Reads a scan code from the keyboard
	 *
	 *  @return The scan code (NOT an ASCII character!)
	 */
	static unsigned char read_scan_code();

	/**
	 * Waits for a key to be pressed without relying on interrupts nor on the scheduler, for fatal errors
	 */
	static void poll_key_press();
};

#endif //INCLUDE_KEYBOARD_H
