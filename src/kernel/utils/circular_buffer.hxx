#pragma once

#include "circular_buffer.h"
#include "comparison.h"
#include "kstring.h"

template <typename T>
CircularBuffer<T>::CircularBuffer(size_t capacity, mem_allocator allocator) : capacity(capacity), allocator(allocator ? allocator : (mem_allocator)malloc)
{
    data = (T*)this->allocator(capacity * sizeof(T));
    if (!data)
        irrecoverable_error("%s: allocation failed", __PRETTY_FUNCTION__);
    limit = data + capacity;
    beg = data;
}

template <typename T>
CircularBuffer<T>::~CircularBuffer()
{
    // No need to call elements' destructors since we assert that T is trivially copyable

    // Free data
    free(data);
}

template <typename T>
typename CircularBuffer<T>::section* CircularBuffer<T>::read(size_t n)
{
    auto* res = (section*)malloc(2 * sizeof(section));
    if (!res)
        irrecoverable_error("%s: allocation failed", __PRETTY_FUNCTION__);
    n = min(n, size);
    if (beg + n > limit)
    {
        auto s1_size = (size_t)(limit - beg);
        res[0] = section{beg, s1_size};
        res[1] = section{data, n - s1_size};
    }
    else
    {
        res[0] = section{beg, n};
        res[1] = section{beg + n, 0};
    }

    beg += n;
    if (beg >= limit)
        beg -= capacity;
    size -= n;

    return res;
}

template <typename T>
size_t CircularBuffer<T>::write(T* buf, size_t n)
{
    n = min(n, capacity - size);

    // Stored data may already wrap, so the end can be before beg
    size_t end = (size_t)(beg - data) + size;
    if (end >= capacity)
        end -= capacity;

    size_t s1 = min(n, capacity - end);
    memcpy(data + end, buf, s1 * sizeof(T));
    memcpy(data, buf + s1, (n - s1) * sizeof(T));

    size += n;
    return n;
}

template <typename T>
size_t CircularBuffer<T>::get_free_space() const
{
    return capacity - size;
}

template <typename T>
bool CircularBuffer<T>::empty() const
{
    return !size;
}
