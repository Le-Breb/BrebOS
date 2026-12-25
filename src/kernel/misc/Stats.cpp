#include "Stats.h"

#include "../core/PIT.h"
#include "../core/memory/MemoryStats.h"
#include "../processes/scheduler.h"

#define STATS_PERIOD_MS 500

void Stats::run()
{
    for (uint snapshot = 0; ; snapshot++)
    {
        {
            const SyscallLikeSection section; // Nothing must change in the meantime
            Memory::send_stats(snapshot);
            Scheduler::send_stats(snapshot);
        }
        PIT::sleep(STATS_PERIOD_MS);
    }
}
