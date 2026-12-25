#ifndef INCLUDE_SYSTEM_H
#define INCLUDE_SYSTEM_H
#include <stdint.h>

class System
{
public:
	[[noreturn]]
	static int shutdown();

	/**
	 * Powers the machine off right away, without any cleanup
	 */
	[[noreturn]]
	static void power_off();

	[[nodiscard]]
	static uint64_t rdtsc();
};

#endif //INCLUDE_SYSTEM_H
