#ifndef BREBOS_CIRCULAR_BUFFER_H
#define BREBOS_CIRCULAR_BUFFER_H

#include <kstddef.h>
#include <type_traits>

[[noreturn]]
extern __attribute__ ((format (printf, 1, 2))) int irrecoverable_error(const char* format, ...);

extern "C" void* malloc(uint);
extern "C" void free(void*);

template <typename T>
class CircularBuffer
{
    // write copies elements with memcpy and the destructor skips element destructors
    static_assert(std::is_trivially_copyable_v<T>, "CircularBuffer does not handle non-trivially copyable types yet");
    size_t capacity = 0;
    T* beg = nullptr;
    size_t size = 0;
    T* limit = nullptr;
public:
    struct section
    {
        T* beg;
        size_t size;
    };

    typedef void* (*mem_allocator)(uint);
    mem_allocator allocator = nullptr;
    T* data = nullptr;

    explicit CircularBuffer(size_t capacity, mem_allocator allocator = nullptr);
    ~CircularBuffer();

    // Owns data
    CircularBuffer(const CircularBuffer&) = delete;
    CircularBuffer& operator=(const CircularBuffer&) = delete;

   section* read(size_t n);

    size_t write(T* buf, size_t n);

    /** @return number of elements that can be written */
    [[nodiscard]]
    size_t get_free_space() const;

    [[nodiscard]]
    bool empty() const;
};

#include "circular_buffer.hxx"
#endif //BREBOS_CIRCULAR_BUFFER_H
