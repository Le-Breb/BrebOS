#ifndef INCLUDE_KEYBOARD_H
#define INCLUDE_KEYBOARD_H

#include "../processes/WaitQueue.h"
#include "../utils/circular_buffer.h"

#define KBD_DATA_PORT   0x60
#define KBD_STATUS_PORT 0x64

#define KBD_STATUS_OUTPUT_FULL  (1 << 0)
#define KBD_STATUS_MOUSE_DATA   (1 << 5)

class Keyboard
{
	static char kbd_US[128];

	// Keys pressed but not read yet. Also accessed by the interrupt handler
	static CircularBuffer<char> keys;
	static WaitQueue wait_queue; // Processes waiting for a key

	static void handle_char(unsigned char c);
public:
	static void init();

	static void interrupt_handler();

	/**
	 * Takes the oldest key that has not been read yet, sleeping until there is one. Must be called in the kernel section
	 * @return the key, -EINTR if interrupted by a signal
	 */
	static int get_key();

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
