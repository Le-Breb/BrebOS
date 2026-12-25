#include "PageCache.h"

#include "../fb.h"
#include "../PIT.h"
#include "../../processes/scheduler.h"
#include "../../file_management/FS.h"

namespace Memory
{
    list<SharedPointer<Inode>> dirty_inodes;
    uint num_cached_pages = 0;
    cached_page** frame_cache_page;

    void rmap_add(cached_page* page, pdt_t* pdt, page_table_t* pt, uint page_id)
    {
        page->rmap.add(rmap_entry{pdt, pt, page_id});
    }

    void rmap_remove(cached_page* page, page_table_t* pt, uint page_id)
    {
        if (!page->rmap.remove(rmap_entry{nullptr, pt, page_id})) [[unlikely]] // pdt is not compared
            irrecoverable_error("%s: page %u maps frame %u but is not referenced in its rmap", __func__, page_id,
                                page->frame_id);
    }

    void sync()
    {
        while (true)
        {
            PIT::sleep(1000);
            Scheduler::enter_kernel_section();

            for (auto& inode : dirty_inodes)
            {
                uint cur_page_id = 0;
                cached_page* cached_page;
                while ((cached_page = inode->cached_pages.get_next_marked(cur_page_id, Inode::CacheMark::DIRTY, cur_page_id)))
                {
                    // Write-protect first, so that any further write faults and marks the page dirty again.
                    // No TLB invalidation needed as we run in the kernel address space
                    for (const auto& [_, pt, page_id] : cached_page->rmap)
                        PTE(pt, page_id) &= ~PAGE_WRITE;

                    const uint64_t file_offset = PAGE_ADDR((uint64_t)cached_page->file_page_id);
                    if (file_offset < inode->size) // Otherwise page is entirely past EOF (file shrank): nothing to write
                    {
                        const uint block_size = inode->fs->get_block_size();
                        const uint page_end = (uint)min((uint64_t)PAGE_SIZE, inode->size - file_offset); // Bytes of the page within the file
                        uint block = 0;
                        // Send contiguous ranges of dirty blocks to disk
                        while (block * block_size < page_end)
                        {
                            if (!(cached_page->dirty_blocks & (1u << block)))
                            {
                                block++;
                                continue;
                            }

                            // Run of contiguous dirty blocks within the file: [block, end)
                            uint end = block + 1;
                            while (end * block_size < page_end && cached_page->dirty_blocks & (1u << end))
                                end++;

                            const uint run_start = block * block_size;
                            const uint length = min(end * block_size, page_end) - run_start;
                            const void* data = (void*)(PAGE_ADDR(cached_page->kernel_pte) + run_start);
                            inode->fs->write_buf_to_file(
                                inode.get(), data, length, file_offset + run_start).expect();
                            block = end + 1; // end is clean or past EOF
                        }
                    }
                    cached_page->dirty_blocks = 0; // Clear dirty blocks mask
                    inode->cached_pages.clear_mark(cur_page_id, Inode::CacheMark::DIRTY);
                }
            }
            dirty_inodes.clear();

            Scheduler::preemption_lock = false;
        }
    }
}