#ifndef BREBOS_WAIT_QUEUE_H
#define BREBOS_WAIT_QUEUE_H

#include <kstddef.h>

// Do not include process.h here: Process contains a WaitQueue
class Process;

/**
 * Processes sleeping until an event occurs. Owned by the object being waited for (pipe, keyboard, process...), which
 * must outlive its sleepers.
 */
class WaitQueue
{
	// Registration of a sleeping process. Must be in the kernel heap: syscall stacks are only mapped in the address space
	// of their own process, whereas anyone can walk the queue
	struct Entry
	{
		Process* process = nullptr; // nullptr if not registered
		Entry* prev = nullptr;
		Entry* next = nullptr;
	};

	Entry* first = nullptr;

	/** Marks the running process as sleeping, and registers it if it isn't yet. It keeps running until sleep() */
	void prepare(Entry& entry);

	/** Marks the running process as ready, and unregisters it */
	void finish(Entry& entry);

	/**
	 * Gives the CPU away until the running process is not asleep anymore, which may already be the case.
	 * Leaves the kernel section meanwhile, and enters it again before returning.
	 * @param deadline tick at which to wake up anyway, NO_DEADLINE if none
	 * @param io keep the kernel section, see wait_io
	 */
	static void sleep(uint deadline, bool io);

	/**
	 * @param io ignore signals, see wait_io
	 * @return -EINTR if the running process has a signal to handle, -ETIMEDOUT if deadline has passed, 0 otherwise
	 */
	[[nodiscard]]
	static int get_interruption(uint deadline, bool io);

	/** @return tick at which a wait starting now times out */
	[[nodiscard]]
	static uint get_deadline(uint timeout_ms);

	template <typename Condition>
	int wait(Condition condition, uint timeout_ms, bool io)
	{
		const uint deadline = timeout_ms == NO_TIMEOUT ? NO_DEADLINE : get_deadline(timeout_ms);
		Entry* entry = new Entry{};
		int err = 0;

		while (true)
		{
			// Must come before the check: a wake up occurring in between then cancels the sleep, instead of being lost
			prepare(*entry);
			if (condition())
				break;
			if ((err = get_interruption(deadline, io)))
				break;
			sleep(deadline, io);
		}

		finish(*entry);
		delete entry;
		return err;
	}

public:
	static constexpr uint NO_DEADLINE = -1U;
	static constexpr uint NO_TIMEOUT = -1U;

	WaitQueue() = default;

	// Sleepers point to the queue
	WaitQueue(const WaitQueue&) = delete;
	WaitQueue& operator=(const WaitQueue&) = delete;

	/**
	 * Makes the running process sleep until a condition is met. Must be called in the kernel section, which is left while
	 * sleeping: anything it protects may have changed upon return.
	 * @param condition checked first, then after each wake up. Must not sleep, nor access user memory
	 * @param timeout_ms maximum sleep duration
	 * @return 0 if the condition is met, -EINTR if interrupted by a signal, -ETIMEDOUT upon timeout
	 */
	template <typename Condition>
	[[nodiscard]]
	int wait(Condition condition, uint timeout_ms = NO_TIMEOUT) { return wait(condition, timeout_ms, false); }

	/**
	 * Same as wait, for I/O started by the kernel: signals do not interrupt it, and the kernel section is kept while
	 * sleeping. As syscalls are not concurrency-proof, other processes only run until they need to enter it.
	 * Scheduler::can_io_sleep tells whether it can be called.
	 * @return 0 if the condition is met, -ETIMEDOUT upon timeout
	 */
	template <typename Condition>
	[[nodiscard]]
	int wait_io(Condition condition, uint timeout_ms) { return wait(condition, timeout_ms, true); }

	/** Makes all sleepers check their condition again. Can be called from an interrupt handler */
	void wake_all() const;
};

#endif //BREBOS_WAIT_QUEUE_H
