#include "Stats.h"

#include "../core/PIT.h"
#include "../processes/scheduler.h"

#define STATS_PERIOD_MS 500

void Stats::run()
{
    for (uint snapshot = 0; ; snapshot++)
    {
        {
            const SyscallLikeSection section; // Processes must not change in the meantime
            Scheduler::send_stats(snapshot);
        }
        PIT::sleep(STATS_PERIOD_MS);
    }
}
