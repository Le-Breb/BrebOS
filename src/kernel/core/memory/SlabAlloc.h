#pragma once

#include "stdint.h"
#include "SlabAllocator.h"

namespace Memory
{
    // Use of dedicated namespace to prevent flooding namespace Memory
    namespace SlabAllocation
    {
        // Pow2<N> == 2^N
        template <uint32_t N>
        struct Pow2
        {
            static constexpr uint32_t value = Pow2<N - 1>::value * 2;
        };

        template <>
        struct Pow2<1>
        {
            static constexpr uint32_t value = 2;
        };

        // Allocates a slab of size S
        template <uint32_t S>
        void* alloc_slab()
        {
            return SlabAllocator<S>::get_instance()->alloc();
        }

        // Frees a slab of size S
        template <uint32_t S>
        void free_slab(void* data)
        {
            SlabAllocator<S>::get_instance()->free(data);
        }

        // Sequence of numbers
        template <uint32_t... Is>
        struct IndexSequence
        {
        };

        // Generator of sequence [0,N]
        template <uint32_t N, uint32_t... Is>
        struct MakeIndexSequence
            : MakeIndexSequence<N - 1, N, Is...>
        {
        };

        template <uint32_t... Is>
        struct MakeIndexSequence<0, Is...>
        {
            using type = IndexSequence<Is...>;
        };

        template <typename Seq>
        struct AllocationTable;

        template <uint32_t... Is>
        struct AllocationTable<IndexSequence<Is...>>
        {
            using alloc_fn = void* (*)();

            // Array of slab allocators for each pow(Is)
            static constexpr alloc_fn value[] = {
                &alloc_slab<Pow2<Is>::value>...
            };

            static constexpr uint32_t count = sizeof...(Is);
        };

        template <typename Seq>
        struct DeallocationTable;

        template <uint32_t... Is>
        struct DeallocationTable<IndexSequence<Is...>>
        {
            using free_fn = void (*)(void*);

            // Array of slab deallocators for each pow(Is)
            static constexpr free_fn value[] = {
                &free_slab<Pow2<Is>::value>...
            };

            static constexpr uint32_t count = sizeof...(Is);
        };

        // Index of the smallest bucket holding size bytes, bucket i holding 2^(i+1) bytes
        __attribute__ ((const))
        inline uint32_t bucket_index(uint32_t size)
        {
            return size <= 2 ? 0 : 31 - __builtin_clz(size - 1);
        }

        // We'll use buckets for allocations of size [2^1, 2^11], otherwise fallback to malloca
        using BucketSizes = MakeIndexSequence<11>::type;
        using AllocatorsTable = AllocationTable<BucketSizes>;
        using DeallocatorsTable = DeallocationTable<BucketSizes>;
    }

    // Use extern to prevent including "memory.h"
    extern "C" void* malloc(uint n);
    extern "C" void free(void* ptr);

    inline char* slab_allocate(uint size)
    {
        const uint idx = SlabAllocation::bucket_index(size);
        if (idx >= SlabAllocation::AllocatorsTable::count)
            return static_cast<char*>(malloca(size)); // Aligned malloc fallback for big allocations
        return static_cast<char*>(SlabAllocation::AllocatorsTable::value[idx]());
    }

    inline void slab_deallocate(void* ptr)
    {
        // Ensure data is not null. This can happen for example in the destructor of a TmpString that has been moved
        if (ptr == nullptr)
            return;

        const uintptr_t uptr = reinterpret_cast<uintptr_t>(ptr);
        if (IS_PAGE_ALIGNED(uptr))
            freea(ptr);
        else
        {
            const size_t size = get_slab_page_info(ptr)->object_size;
            const uint idx = SlabAllocation::bucket_index(size);
            if (idx >= SlabAllocation::AllocatorsTable::count)
                irrecoverable_error("%s: ptr (%p) is not page aligned, so it's considered to be a slab alloc,"
                                    "though the indicated slab size (%zu) does not correspond to a known slab"
                                    "allocator", __func__, ptr, size);
            SlabAllocation::DeallocatorsTable::value[idx](ptr);
        }
    }
}
