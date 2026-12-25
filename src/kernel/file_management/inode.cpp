#include "inode.h"

#include <kstring.h>

#include "FS.h"
#include "../core/fb.h"
#include "../core/memory/memory.h"
#include "../processes/process.h"
#include "../utils/comparison.h"

static mode_t type_mode(Inode::Type type)
{
    switch (type)
    {
        case Inode::File:
            return S_IFREG | 0777;
        case Inode::Dir:
            return S_IFDIR | 0777;
        case Inode::BlockDev:
            return S_IFBLK | 0660;
    }
    return irrecoverable_error("Inode unsupported file type: %d", type);
}

Inode::Inode(FS* fs, uint64_t size, Type type, ino_t id, nlink_t nlink, uid_t uid,
             gid_t gid, dev_t rdev, blkcnt_t blocks, time_t atime, time_t mtime, time_t ctime) : fs(fs),
                                                                                                 size(size), type(type), id(id), mode(type_mode(type)), nlink(nlink), uid(uid),
                                                                                                 gid(gid), rdev(rdev), blocks(blocks), atime(atime), mtime(mtime), ctime(ctime)
{
}

Status Inode::add_cached_pages(uint first_file_page, uint n_pages, bool load)
{
    if (!n_pages || n_pages > MAX_PAGES_PER_CACHE_BATCH || (load && PAGE_ADDR((uint64_t)first_file_page) >= size)) [[unlikely]]
        irrecoverable_error("%s: invalid request of %u pages from page %u (size %llu, load %d)", __func__, n_pages,
                            first_file_page, size, load);

    Process* kernel_process = Memory::kernel_process;
    const uint first_pte = Memory::get_contiguous_pages(n_pages, {KERNEL_VIRTUAL_BASE, false}, kernel_process->page_tables,
                                                        kernel_process->lowest_free_pe);
    if (first_pte == -1U)
        return MAKE_ERR("no kernel virtual memory left to cache %u pages", n_pages);

    // Let update_pte allocate the frames: the kernel mappings hold the cache references on them
    for (uint i = 0; i < n_pages; i++)
        kernel_process->update_pte(first_pte + i, PAGE_PRESENT | PAGE_WRITE, true);
    while (PTE_USED(kernel_process->page_tables, kernel_process->lowest_free_pe))
        kernel_process->lowest_free_pe++;

    void* mem = reinterpret_cast<void*>(PAGE_ADDR(first_pte));
    uint loaded_bytes = 0;
    if (load)
    {
        const uint64_t file_offset = PAGE_ADDR((uint64_t)first_file_page);
        const uint length = (uint)min((uint64_t)PAGE_ADDR(n_pages), size - file_offset);
        const Status status = fs->load_file_to_buf(mem, this, file_offset, length, loaded_bytes);
        if (!status.is_ok() || loaded_bytes != length)
        {
            for (uint i = 0; i < n_pages; i++)
                kernel_process->update_pte(first_pte + i, 0, true);
            kernel_process->lowest_free_pe = min(kernel_process->lowest_free_pe, first_pte);
            if (!status.is_ok())
                return status;
            return MAKE_ERR("could only load %u bytes out of %u", loaded_bytes, length);
        }
    }
    // Zero what was not loaded
    memset((char*)mem + loaded_bytes, 0, PAGE_ADDR(n_pages) - loaded_bytes);

    for (uint i = 0; i < n_pages; i++)
    {
        const uint frame = PTE_FRAME(PTE(kernel_process->page_tables, first_pte + i));
        Memory::cached_page* cached_page = (Memory::cached_page*)Memory::CachedPageAllocator::get_instance()->alloc();
        new (cached_page) Memory::cached_page(first_file_page + i, first_pte + i, frame, 0, {});
        if (cached_pages.set(first_file_page + i, cached_page)) [[unlikely]]
            irrecoverable_error("%s: page %u of inode %llu was already cached", __func__, first_file_page + i, id);
        Memory::frame_cache_page[frame] = cached_page;
        Memory::num_cached_pages++;
    }

    return Status::success();
}

Result<Memory::cached_page*> Inode::get_cached_page(uint file_page_id, bool load)
{
    if (Memory::cached_page* page = cached_pages.get(file_page_id))
        return make_ok(page);

    TRY(add_cached_pages(file_page_id, 1, load));
    return make_ok(cached_pages.get(file_page_id));
}

Status Inode::read_cached(void* buf, uint64_t offset, uint length)
{
    if (offset > size || length > size - offset)
        return MAKE_ERR("reading %u bytes at offset %llu exceeds file size %llu", length, offset, size);

    const uint last_page = (offset + length - 1) / PAGE_SIZE;
    uint processed_bytes = 0;
    while (processed_bytes < length)
    {
        const uint64_t pos = offset + processed_bytes;
        const uint file_page = pos / PAGE_SIZE;
        const uint offset_in_page = ADDR_PAGE_OFF(pos);
        const uint n = min(PAGE_SIZE - offset_in_page, length - processed_bytes); // Rest of the page, within the range

        Memory::cached_page* page = cached_pages.get(file_page);
        if (!page)
        {
            // Load the following uncached pages of the range along with this one, with a single disk read
            uint next_present_page = 0;
            uint n_pages = 1;
            if (cached_pages.get_next_present(file_page, next_present_page))
                n_pages = min(MAX_PAGES_PER_CACHE_BATCH, min(last_page + 1, next_present_page) - file_page);
            else
                n_pages = min(MAX_PAGES_PER_CACHE_BATCH, last_page + 1 - file_page);

            TRY(add_cached_pages(file_page, n_pages, true));
            page = cached_pages.get(file_page);
        }

        memcpy((char*)buf + processed_bytes, (char*)PAGE_ADDR(page->kernel_pte) + offset_in_page, n);
        processed_bytes += n;
    }

    return Status::success();
}

void Inode::truncate_cached_pages(uint64_t new_size)
{
    // Page containing the new end of file: zero past it. It stays within the file, so its dirty state is kept. The
    // zeroed blocks join the dirty mask, so that they reach the disk with the page if the file grows back
    if (const uint offset_in_page = ADDR_PAGE_OFF(new_size))
    {
        if (Memory::cached_page* page = cached_pages.get(new_size / PAGE_SIZE))
        {
            memset((char*)PAGE_ADDR(page->kernel_pte) + offset_in_page, 0, PAGE_SIZE - offset_in_page);
            page->dirty_blocks |= Memory::blocks_mask(offset_in_page, PAGE_SIZE - offset_in_page,
                                                      fs->get_block_size());
        }
    }

    // Pages entirely past the new end of file are freed
    const uint first_page_past_eof = (new_size + PAGE_SIZE - 1) / PAGE_SIZE;
    uint current_page_id = first_page_past_eof;
    while (Memory::cached_page* cached_page = cached_pages.get_next_present(current_page_id, current_page_id))
    {
        // Unmap it from processes still mapping it: their PTEs go back to the not yet loaded file page marker, so
        // that the next access faults, and raises SIGBUS as it is past the end of file (POSIX behaviour). update_page
        // removes each PTE from the rmap, which is why the first entry is taken until there is none left
        while (cached_page->rmap.size() > 0)
        {
            const auto [pdt, pt, page_id] = *cached_page->rmap.get(0);
            Memory::update_page(page_id, pdt, pt, PAGE_FILE_BACKED, true);
        }

        // Unregister the frame, then drop the cache reference on it. Dirty data past the end of file is discarded
        cached_pages.remove(current_page_id);
        Memory::frame_cache_page[cached_page->frame_id] = nullptr;
        Memory::num_cached_pages--;
        Memory::kernel_process->update_pte(cached_page->kernel_pte, 0, true);
        cached_page->~cached_page();
        Memory::CachedPageAllocator::get_instance()->free(cached_page);
    }
}

Inode::~Inode()
{
    uint cur_page_id = 0;
    while (Memory::cached_page* cached_page = cached_pages.get_next_present(cur_page_id, cur_page_id))
    {
        // No process PTE should still map a cached page by the time this destructor is called: inodes are kept alive
        // by the mappings that reference them
        if (cached_page->rmap.size() > 0) [[unlikely]]
            irrecoverable_error("%s: inode %llu is being destroyed with cached page %u still mapped by %d PTEs",
                                __func__, id, cached_page->file_page_id, cached_page->rmap.size());

        // Dirty inodes are kept alive by the sync list until written back, and they cannot be written from here
        if (cached_pages.is_marked(cur_page_id, DIRTY)) [[unlikely]]
            irrecoverable_error("%s: inode %llu is being destroyed with dirty cached page %u", __func__, id, cur_page_id);

        // Unregister the frame, then drop the cache reference on it
        cached_pages.remove(cur_page_id);
        Memory::frame_cache_page[cached_page->frame_id] = nullptr;
        Memory::num_cached_pages--;
        Memory::kernel_process->update_pte(cached_page->kernel_pte, 0, true);
        cached_page->~cached_page();
        Memory::CachedPageAllocator::get_instance()->free(cached_page);
    }
}
