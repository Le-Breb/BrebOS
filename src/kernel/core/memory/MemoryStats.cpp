#include "MemoryStats.h"

#include "memory.h"
#include "PageCache.h"
#include "../fb.h"
#include "../../file_management/inode.h"
#include "../../misc/HostLink.h"
#include "../../processes/process.h"

namespace Memory
{
    static constexpr uint PAGE_KB = PAGE_SIZE / 1024;

    static uint count_dirty_pages()
    {
        uint count = 0;
        for (const auto& inode : dirty_inodes)
            for (uint page_id = 0; inode->cached_pages.get_next_marked(page_id, Inode::CacheMark::DIRTY, page_id); page_id++)
                count++;
        return count;
    }

    void send_stats(uint snapshot)
    {
        // Slabs: "<object size>:<objects>/<capacity>"
        static char slabs[1024]; // Static as kernel stacks are small
        static constexpr uint MAX_ENTRY_LENGTH = 33; // Three 32-bit integers and their separators
        uint length = 0;
        uint num_slab_pages = 0;
        for (const slab_usage* slab = slab_usages; slab; slab = slab->next)
        {
            num_slab_pages += slab->num_pages;
            if (length + MAX_ENTRY_LENGTH < sizeof(slabs))
                length += sprintf(slabs + length, " %u:%u/%u", (uint)slab->object_size, slab->num_objects, slab->capacity);
        }
        slabs[length] = '\0'; // Not done by sprintf

        HostLink::printf(HostLink::Channel::Stat,
            "mem snap=%u total_kb=%u used_kb=%u fixed_kb=%u cache_kb=%u dirty_kb=%u slab_kb=%u large_kb=%u", snapshot,
            num_ram_frames == -1U ? 0 : num_ram_frames * PAGE_KB, (num_fixed_frames + num_used_frames) * PAGE_KB,
            num_fixed_frames * PAGE_KB, num_cached_pages * PAGE_KB, count_dirty_pages() * PAGE_KB,
            num_slab_pages * PAGE_KB, kernel_process->memtree.get_total_size() / 1024);
        HostLink::printf(HostLink::Channel::Stat, "slab%s", slabs);
    }
}
