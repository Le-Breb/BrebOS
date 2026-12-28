#include "WaitQueue.h"

#include "scheduler.h"
#include "../core/PIT.h"
#include <errno.h>

void WaitQueue::prepare(Entry& entry)
{
    Process* current_process = Scheduler::get_running_process();
    if (!current_process)
        irrecoverable_error("%s: no running process to put asleep", __PRETTY_FUNCTION__);

    const InterruptsDisabled no_irq;

    current_process->asleep = true; // Every time, as waking up cleared it

    if (entry.process)
        return; // Already registered

    entry.process = current_process;
    entry.prev = nullptr;
    entry.next = first;
    if (first)
        first->prev = &entry;
    first = &entry;
}

void WaitQueue::finish(Entry& entry)
{
    const InterruptsDisabled no_irq;

    entry.process->asleep = false;

    if (entry.next)
        entry.next->prev = entry.prev;
    if (&entry == first)
        first = entry.next;
    else
        entry.prev->next = entry.next;
}

void WaitQueue::sleep(uint deadline, bool io)
{
    Process* current_process = Scheduler::get_running_process();
    if (!current_process)
        irrecoverable_error("%s: no running process", __PRETTY_FUNCTION__);

    // The timer must not fire before we give the CPU away ourselves
    const InterruptsDisabled no_irq;

    current_process->wake_up_tick = deadline;
    if (io)
        Scheduler::io_sleeper = current_process; // Still owns the kernel section, although preemption gets unlocked

    // Switch to another process, and unlock preemption at the same time
    Scheduler::critical_section_preempt_exit = true;
    TRIGGER_TIMER_INTERRUPT

    // Someone woke us up, and the scheduler picked us
    current_process->wake_up_tick = NO_DEADLINE;
    if (!io) // Otherwise get_next_process locked preemption again before resuming us
        Scheduler::enter_kernel_section();
}

void WaitQueue::wake_all() const
{
    const InterruptsDisabled no_irq;

    // Entries stay registered: each sleeper checks its condition, then either sleeps again or calls finish
    for (const Entry* entry = first; entry; entry = entry->next)
        Scheduler::wake_up(entry->process);
}

int WaitQueue::get_interruption(uint deadline, bool io)
{
    Process* current_process = Scheduler::get_running_process();
    if (!current_process)
        irrecoverable_error("%s: no running process", __PRETTY_FUNCTION__);

    if (!io && current_process->has_deliverable_signal())
        return -EINTR;
    if (PIT::get_tick() >= deadline)
        return -ETIMEDOUT;

    return 0;
}

uint WaitQueue::get_deadline(uint timeout_ms)
{
    // Round up, plus one as the current tick has already started
    return PIT::get_tick() + (timeout_ms + CLOCK_TICK_MS - 1) / CLOCK_TICK_MS + 1;
}
