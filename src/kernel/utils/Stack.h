#pragma once

#include <unistd.h>

/**
 * Fixed capacity stack. Elements do not move, so pointers to them stay valid until they are popped
 */
template <typename T>
class Stack
{
    T* data;
    size_t size = 0;
    size_t capacity;

public:

    explicit Stack(size_t capacity);

    ~Stack();

    Stack(const Stack&) = delete;
    Stack& operator=(const Stack&) = delete;

    // Returns false if the stack is full
    bool push(const T& t);

    // Returns nullptr if the stack is empty. The popped element is valid until the next push
    T* pop();
    [[nodiscard]]
    T* peek();

    [[nodiscard]]
    size_t get_size() const;
};

#include "Stack.hxx"
