#pragma once

#include "SlabAllocator.h"
#include "RawMemory.h"
#include <new>

namespace Memory
{
    template <size_t Size, size_t Align>
    SlabAllocator<Size, Align>::page_header* SlabAllocator<Size, Align>::get_new_page()
    {
        const uint pe = get_free_pe();
        const uintptr_t addr = PAGE_ADDR(pe);
        allocate_page(pe, DEFAULT_K_POLICY);

        page_header* page_header = new (reinterpret_cast<void*>(addr)) struct page_header();
        page_header->info = {Size};
        // Do not call constructor to allow usage of data types without default constructors
        slot* slots = reinterpret_cast<slot*>(addr + first_slot_offset);

        for (uint i = 0; i < max_allocs_per_page - 1; i++)
            slots[i].next = &slots[i + 1];
        slots[max_allocs_per_page - 1].next = nullptr;
        page_header->freep = slots;
        page_header->num_free_allocs = max_allocs_per_page;

        push(ghdr->empty_pages, page_header);
        ++ghdr->num_empty_pages;
        usage.capacity += max_allocs_per_page;
        ++usage.num_pages;

        return page_header;
    }

    template <size_t Size, size_t Align>
    SlabAllocator<Size, Align>::SlabAllocator()
    {
        SlabAllocatorSizeChecker<SlabAllocator>{};

        ghdr = new (reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(this) + sizeof(*this))) global_header();
        usage.next = slab_usages;
        slab_usages = &usage;
    }

    template <size_t Size, size_t Align>
    SlabAllocator<Size, Align>::~SlabAllocator()
    {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(this);
        update_page(ADDR_PAGE(addr), pdt, page_tables, 0, false);
    }

    template <size_t Size, size_t Align>
    void SlabAllocator<Size, Align>::push(page_header*& head, page_header* p)
    {
        p->prev = nullptr;
        p->next = head;
        if (head)
            head->prev = p;
        head = p;
    }

    template <size_t Size, size_t Align>
    void SlabAllocator<Size, Align>::unlink(page_header*& head, page_header* p)
    {
        if (p->prev)
            p->prev->next = p->next;
        else
            head = p->next;
        if (p->next)
            p->next->prev = p->prev;
    }

    template <size_t Size, size_t Align>
    SlabAllocator<Size, Align>* SlabAllocator<Size, Align>::get_instance()
    {
        static SlabAllocator* allocator = nullptr;

        if (allocator)
            return allocator;

        const uint pe = get_free_pe();
        allocate_page(pe, DEFAULT_K_POLICY);
        allocator = reinterpret_cast<SlabAllocator*>(PAGE_ADDR(pe));
        allocator = new(allocator) SlabAllocator();
        return allocator;
    }

    template <size_t Size, size_t Align>
    void* SlabAllocator<Size, Align>::alloc()
    {
        ReentrancyGuard guard(busy, __PRETTY_FUNCTION__);
        page_header* page_header = ghdr->partial_pages ? ghdr->partial_pages :
            ghdr->empty_pages ? ghdr->empty_pages : get_new_page();
        if (page_header == ghdr->empty_pages)
        {
            unlink(ghdr->empty_pages, page_header);
            --ghdr->num_empty_pages;

            push(ghdr->partial_pages, page_header);
        }

        void* data = &page_header->freep->data;
        page_header->freep = page_header->freep->next;
        --page_header->num_free_allocs;
        ++usage.num_objects;
        if (!page_header->num_free_allocs)
        {
            unlink(ghdr->partial_pages, page_header);
            push(ghdr->full_pages, page_header);
        }

        return data;
    }

    template <size_t Size, size_t Align>
    void SlabAllocator<Size, Align>::free(void* t)
    {
        ReentrancyGuard guard(busy, __PRETTY_FUNCTION__);
        uintptr_t page_base_addr = PAGE_ALIGN(reinterpret_cast<uintptr_t>(t));
        page_header* page_header = reinterpret_cast<struct page_header*>(page_base_addr);

        slot* freed = static_cast<slot*>(t);
        freed->next = page_header->freep;

        page_header->freep = freed;
        ++page_header->num_free_allocs;
        --usage.num_objects;

        // Checked first: with one slot per page, a page goes straight from full to empty
        if (page_header->num_free_allocs == max_allocs_per_page)
        {
            unlink(max_allocs_per_page == 1 ? ghdr->full_pages : ghdr->partial_pages, page_header);
            push(ghdr->empty_pages, page_header);
            ++ghdr->num_empty_pages;

            if (ghdr->num_empty_pages > N_FREE_PAGE_THRESHOLD)
            {
                struct page_header* to_be_freed = ghdr->empty_pages;
                unlink(ghdr->empty_pages, page_header);
                --ghdr->num_empty_pages;
                usage.capacity -= max_allocs_per_page;
                --usage.num_pages;
                update_page(ADDR_PAGE(reinterpret_cast<uintptr_t>(to_be_freed)), pdt, page_tables, 0, false);
            }
        }
        else if (page_header->num_free_allocs == 1)
        {
            unlink(ghdr->full_pages, page_header);
            push(ghdr->partial_pages, page_header);
        }
    }
}
