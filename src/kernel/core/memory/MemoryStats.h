#pragma once

#include <kstddef.h>

namespace Memory
{
    // Sends the memory usage to the host. Must be called from the kernel section
    void send_stats(uint snapshot);
}
