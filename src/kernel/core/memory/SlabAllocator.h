#pragma once

#include <stddef.h>
#include <stdint.h>
#include <type_traits>

#include "MemoryDefines.h"

extern "C" void* memcpy(void* dest, const void* src, unsigned long num);

[[noreturn]]
extern int irrecoverable_error(const char* format, ...);

namespace Memory
{
    // Panics if a section is entered again before being left, e.g. by an interrupt allocating in the middle of an
    // allocation
    class ReentrancyGuard
    {
        bool& busy;

    public:
        ReentrancyGuard(bool& busy, const char* func) : busy(busy)
        {
            if (busy) [[unlikely]]
                irrecoverable_error("%s: reentrancy detected", func);
            busy = true;
        }

        ~ReentrancyGuard() { busy = false; }

        ReentrancyGuard(const ReentrancyGuard&) = delete;
        ReentrancyGuard& operator=(const ReentrancyGuard&) = delete;
    };

    // Usage of an allocator, no matter its type. Allocators are linked together once instantiated
    struct slab_usage
    {
        size_t object_size;
        uint num_objects = 0;
        uint capacity = 0; // Number of objects that fit in the current pages
        uint num_pages = 0;
        slab_usage* next = nullptr;
    };

    inline slab_usage* slab_usages = nullptr;

    // Info about the page, no matter the actual allocator. First member of every page header
    struct slab_page_info
    {
        size_t object_size;
    };

    // Gets the info of the slab page containing p
    inline const slab_page_info* get_slab_page_info(const void* p)
    {
        return reinterpret_cast<const slab_page_info*>(PAGE_ALIGN(reinterpret_cast<uintptr_t>(p)));
    }

    template<typename Derived>
    struct SlabAllocatorSizeChecker
    {
        /* Memory layout is
         * ================
         * SlabAllocator
         * global_header
         * =================
         * We then must ensure that the allocator and its global header fit in a single page
         */
        static_assert(sizeof(Derived) + sizeof(typename Derived::global_header) <= PAGE_SIZE);
        /* Memory layout is
         * ================
         * page_header
         * value_type_0
         * value_type_1
         * ...
         * value_type_n
         * We then must ensure that at least one value_type fits in a page after the page_header
        */
        static_assert(Derived::first_slot_offset + sizeof(typename Derived::slot) <= PAGE_SIZE);
    };

    template<size_t Size, size_t Align = alignof(max_align_t)>
    class SlabAllocator
    {
        static_assert(Align && !(Align & (Align - 1)), "SlabAllocator: Align must be a power of 2");
        friend class SlabAllocatorSizeChecker<SlabAllocator<Size, Align>>;
        union slot
        {
            alignas(Align) char data[Size];
            slot* next;
        };
        static constexpr size_t round_up_to_align(size_t value)
            {return (value + alignof(slot) - 1) & ~(alignof(slot) - 1);}
        struct page_header
        {
            slab_page_info info; // Must stay first, see get_slab_page_info
            page_header* prev = nullptr;
            page_header* next = nullptr;
            slot* freep = nullptr;
            uint num_free_allocs;
        };
        // Makes page_header pointer-interconvertible with its first member, so get_slab_page_info is well defined
        static_assert(std::is_standard_layout_v<page_header>);
        struct global_header
        {
            page_header* empty_pages = nullptr;
            page_header* partial_pages = nullptr;
            page_header* full_pages = nullptr;
            uint num_empty_pages = 0;
        };
        static constexpr size_t first_slot_offset = round_up_to_align(sizeof(page_header));
        static constexpr uint max_allocs_per_page = (PAGE_SIZE - first_slot_offset) / sizeof(slot);
        static constexpr uint N_FREE_PAGE_THRESHOLD = 2;
        global_header* ghdr = nullptr;
        bool busy = false; // See ReentrancyGuard
        slab_usage usage{Size};
        page_header* get_new_page();
        SlabAllocator();
        ~SlabAllocator();
        static void push(page_header*& head, page_header* p);
        static void unlink(page_header*& head, page_header* p);
    public:
        static SlabAllocator* get_instance();
        void* alloc();
        void free(void* t);
    };

    template <typename T>
    using SlabAllocatorT = SlabAllocator<sizeof(T), alignof(T)>;

    // Wrapper to make SlabAllocator STL compatible. Currently unusable as allocate param 'n' is not accounted for.
    // If 'n' never changes, then writing an optimized fixed-size array allocator seems a great idea, otherwise I
    // I don't see any utility to using custom allocators with STL containers for now
    // template <typename T>
    // class SlabAllocatorSTL
    // {
    // public:
    //     using value_type = T;
    //
    //     SlabAllocatorSTL() noexcept = default;
    //
    //     template <typename U>
    //     constexpr SlabAllocatorSTL(const SlabAllocatorSTL<U>&) noexcept
    //     {
    //     }
    //
    //     T* allocate(std::size_t n)
    //     {
    //         if (n > std::numeric_limits<std::size_t>::max() / sizeof(T))
    //             std::__throw_bad_alloc();
    //
    //         return SlabAllocator<T>::get_instance()->alloc();
    //     }
    //
    //     void deallocate(T* ptr, std::size_t /*n*/) noexcept
    //     {
    //         SlabAllocator<T>::get_instance()->free(ptr);
    //     }
    // };
}



#include "SlabAllocator.hxx"
