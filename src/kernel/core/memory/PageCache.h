#pragma once
#include "RawMemory.h"
#include "SlabAllocator.h"
#include "../../utils/list.h"

class Inode;

namespace Memory
{
    struct rmap_entry
    {
        pdt_t* pdt; // Page directory of the address space, needed to update the PTE
        page_table_t* pt;
        uint page_id;
        bool operator==(const rmap_entry& other) const {return pt == other.pt && page_id == other.page_id;};
    };

    struct cached_page
    {
        uint file_page_id;
        uint kernel_pte;
        uint frame_id;
        uint8_t dirty_blocks;

        // Reverse map: tells every (page_table, PTE) that maps that frame
        list<rmap_entry> rmap;
    };

    using CachedPageAllocator = SlabAllocatorT<cached_page>;

    // Mask of the blocks of a page touched by [offset_in_page, offset_in_page + length), which must fit in the page
    inline uint8_t blocks_mask(uint offset_in_page, uint length, uint block_size)
    {
        if (!length)
            return 0;
        const uint first = offset_in_page / block_size;
        const uint last = (offset_in_page + length - 1) / block_size;
        return (uint8_t)(((1u << (last + 1)) - 1) & ~((1u << first) - 1));
    }

    // Inodes with dirty cached pages. Being referenced here keeps them alive until they are written back
    extern list<SharedPointer<Inode>> dirty_inodes;

    extern uint num_cached_pages;

    /**
     * Writes every dirty cached page back to disk. Must be called from the kernel section, either in the kernel address
     * space or before shutting down, as TLB entries of the current address space are not invalidated
     */
    void flush_dirty_inodes();

    /**
     * Syncs dirty memory mapped inodes on disk. Never returns: this is the entry point of a kernel process
     */
    void sync();
}