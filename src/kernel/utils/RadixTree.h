#pragma once

#include <stdint.h>
#include <new>
#include <kstddef.h>
#include <limits.h>
#include <bit>
#include <tuple>

#include "../core/memory/SlabAllocator.h"

[[noreturn]]
__attribute__ ((format (printf, 1, 2)))
extern int irrecoverable_error(const char* format, ...);

template <size_t num_bits>
using smallest_type_for_n_bits = std::tuple_element_t<std::bit_width((num_bits + CHAR_BIT - 1) / CHAR_BIT - 1),
    std::tuple<
        uint8_t,
        uint16_t,
        uint32_t,
        uint64_t
>>;

// Non-owning: stores T* that the caller allocates and frees
template <typename T, typename Index = uint32_t, uint Shift = 6, uint Marks = 1>
class RadixTree
{
    static_assert(Shift >= 1 && Shift <= 6, "RadixTree: a node's bitmaps must fit in a uint64_t");

    static constexpr uint SLOTS_PER_NODE = 1 << Shift;
    static constexpr uint MAX_HEIGHT = (sizeof(Index) * 8 + (Shift - 1)) / Shift;

    struct Node;
    union slot
    {
        Node* child;
        T* entry;
    };

    using bitfield_type = smallest_type_for_n_bits<SLOTS_PER_NODE>;
    struct Node
    {
        slot slots[SLOTS_PER_NODE] = {};
        bitfield_type marks[Marks] = {}; // marks[m] bit i: slot i, or something below it, carries mark m
        bitfield_type present_mask = {}; // ith bit indicates whether ith slot is used
    };

    using NodeAllocator = Memory::SlabAllocatorT<Node>;

    Node* root = nullptr;
    uint height = 0; // Root is at level height - 1, leaves at level 0

    static Node* new_node() { return new (NodeAllocator::get_instance()->alloc()) Node(); }
    static void free_node(Node* node)
    {
        node->~Node();
        NodeAllocator::get_instance()->free(node);
    }

    static void free_subtree(Node* node, uint level);

    static uint slot_at(Index index, uint level) { return (index >> (Shift * level)) & (SLOTS_PER_NODE - 1); }

    // Smallest height whose tree covers index. Shift * h < bits of Index as long as h < MAX_HEIGHT
    static uint required_height(Index index)
    {
        uint h = 1;
        while (h < MAX_HEIGHT && (index >> (Shift * h)) != 0)
            h++;
        return h;
    }

    // First set bit of mask at or after slot from, or SLOTS_PER_NODE if none
    static uint first_set_from(bitfield_type mask, uint from)
    {
        if (from >= SLOTS_PER_NODE)
            return SLOTS_PER_NODE;
        const bitfield_type m = bitfield_type(mask >> from);
        return m ? from + std::countr_zero(m) : SLOTS_PER_NODE;
    }

    // First entry whose index is >= index, following the bitmap mask_of(node) returns
    template <typename MaskOf>
    T* find_next(Index index, Index& next_index, MaskOf mask_of) const;

public:
    RadixTree() = default;
    ~RadixTree();
    RadixTree(const RadixTree&) = delete;
    RadixTree& operator=(const RadixTree&) = delete;

    // Returns the entry previously at index, or nullptr
    T* set(Index index, T* t);
    // Returns the removed entry, or nullptr
    T* remove(Index index);
    // Get entry at specified index, or nullptr if node doesn't exist
    T* get(Index index) const;
    // Sets a mark at specified index
    void set_mark(Index index, uint mark);
    // Returns the next present entry whose index is >= index, or nullptr if none exist
    T* get_next_present(Index index, Index& next_index) const;
    // Clears a mark at a specified index. No-op if no element is present at that index
    void clear_mark(Index index, uint mark);
    // Checks whether element at specified index has a certain mark. Returns false if element is not present
    bool is_marked(Index index, uint mark) const;
    // Returns the next entry carrying mark whose index is >= index, or nullptr if none exist
    T* get_next_marked(Index index, uint mark, Index& next_index) const;
};

template <typename T, typename Index, uint Shift, uint Marks>
void RadixTree<T, Index, Shift, Marks>::free_subtree(Node* node, uint level)
{
    if (level > 0)
        for (const slot& s : node->slots)
            if (s.child)
                free_subtree(s.child, level - 1);
    free_node(node);
}

template <typename T, typename Index, uint Shift, uint Marks>
RadixTree<T, Index, Shift, Marks>::~RadixTree()
{
    if (root)
        free_subtree(root, height - 1);
}

template <typename T, typename Index, uint Shift, uint Marks>
T* RadixTree<T, Index, Shift, Marks>::set(Index index, T* t)
{
    const uint needed_height = required_height(index);
    if (!root)
    {
        // Empty tree: start at the needed height directly, so that no empty node is created along slot 0
        root = new_node();
        height = needed_height;
    }
    while (height < needed_height)
    {
        Node* new_root = new_node();
        new_root->slots[0].child = root;
        new_root->present_mask |= 1;
        for (uint m = 0; m < Marks; m++)
            if (root->marks[m])
                new_root->marks[m] = 1;
        root = new_root;
        height++;
    }

    Node* cur = root;
    for (uint level = height - 1; level > 0; --level)
    {
        const uint s = slot_at(index, level);
        if (cur->slots[s].child == nullptr)
        {
            cur->slots[s].child = new_node();
            cur->present_mask |= bitfield_type(1) << s;
        }
        cur = cur->slots[s].child;
    }

    // Marks of an overwritten entry are kept
    const uint last_slot = slot_at(index, 0);
    T*& entry = cur->slots[last_slot].entry;
    T* previous = entry;
    entry = t;
    cur->present_mask |= bitfield_type(1) << last_slot;
    return previous;
}

template <typename T, typename Index, uint Shift, uint Marks>
T* RadixTree<T, Index, Shift, Marks>::remove(Index index)
{
    if (required_height(index) > height)
        return nullptr;

    Node* path[MAX_HEIGHT] = {};

    Node* cur = root;
    for (uint level = height - 1; level > 0; --level)
    {
        path[level] = cur;
        cur = cur->slots[slot_at(index, level)].child;
        if (cur == nullptr)
            return nullptr;
    }
    path[0] = cur;
    const uint s = slot_at(index, 0);
    T* previous = cur->slots[s].entry;
    cur->slots[s].entry = nullptr;

    if (previous)
    {
        const bitfield_type bit = bitfield_type(1) << s;
        for (uint m = 0; m < Marks; m++)
        {
            if (!(path[0]->marks[m] & bit))
                continue;

            uint level = 0;
            path[0]->marks[m] &= ~bit;
            while (path[level]->marks[m] == 0 && level + 1 < height)
            {
                level++;
                path[level]->marks[m] &= ~(bitfield_type(1) << slot_at(index, level));
            }
        }
        
        for (uint level = 0; level < height; ++level)
        {
            Node* node = path[level];
            node->present_mask &= ~(bitfield_type(1) << slot_at(index, level));
            if (node->present_mask)
                break;

            free_node(node);
            if (level + 1 < height)
                path[level + 1]->slots[slot_at(index, level + 1)].child = nullptr;
            else
            {
                root = nullptr;
                height = 0;
            }
        }
    }

    return previous;
}

template <typename T, typename Index, uint Shift, uint Marks>
T* RadixTree<T, Index, Shift, Marks>::get(Index index) const
{
    if (required_height(index) > height)
        return nullptr;

    Node* cur = root;
    for (uint level = height - 1; level > 0; --level)
    {
        cur = cur->slots[slot_at(index, level)].child;
        if (cur == nullptr)
            return nullptr;
    }

    return cur->slots[slot_at(index, 0)].entry;
}

template <typename T, typename Index, uint Shift, uint Marks>
void RadixTree<T, Index, Shift, Marks>::set_mark(Index index, uint mark)
{
    if (mark >= Marks)
        irrecoverable_error("%s: mark (%u) >= Marks (%u)", __PRETTY_FUNCTION__, mark, Marks);

    if (required_height(index) > height)
        return;

    Node* path[MAX_HEIGHT] = {};
    Node* cur = root;
    for (uint level = height - 1; level > 0; --level)
    {
        path[level] = cur;
        cur = cur->slots[slot_at(index, level)].child;
        if (cur == nullptr)
            return;
    }
    path[0] = cur;
    if (cur->present_mask & (bitfield_type(1) << slot_at(index, 0)))
    {
        // Now that we are certain the node exists, we can start applying the mark
        for (uint level = height - 1; level < height; --level)
            path[level]->marks[mark] |= bitfield_type(1) << slot_at(index, level);
    }
}

template <typename T, typename Index, uint Shift, uint Marks>
template <typename MaskOf>
T* RadixTree<T, Index, Shift, Marks>::find_next(Index index, Index& next_index, MaskOf mask_of) const
{
    if (required_height(index) > height)
        return nullptr;

    Node* path[MAX_HEIGHT];
    uint taken[MAX_HEIGHT];
    uint level = height - 1;
    path[level] = root;
    uint from = slot_at(index, level);
    bool on_index_path = true; // Still following index's slots: once past them, lower levels start at slot 0
    while (true)
    {
        const uint s = first_set_from(mask_of(path[level]), from);
        if (s == SLOTS_PER_NODE)
        {
            // Nothing left in this node: continue in the parent, after the slot leading here
            if (++level == height)
                return nullptr;
            from = taken[level] + 1;
            on_index_path = false;
            continue;
        }

        taken[level] = s;
        if (level == 0)
            break;
        on_index_path = on_index_path && s == slot_at(index, level);
        path[level - 1] = path[level]->slots[s].child;
        level--;
        from = on_index_path ? slot_at(index, level) : 0;
    }

    next_index = 0;
    for (uint l = 0; l < height; l++)
        next_index |= Index(taken[l]) << (Shift * l);
    return path[0]->slots[taken[0]].entry;
}

template <typename T, typename Index, uint Shift, uint Marks>
T* RadixTree<T, Index, Shift, Marks>::get_next_present(Index index, Index& next_index) const
{
    return find_next(index, next_index, [](const Node* node) { return node->present_mask; });
}

template <typename T, typename Index, uint Shift, uint Marks>
T* RadixTree<T, Index, Shift, Marks>::get_next_marked(Index index, uint mark, Index& next_index) const
{
    if (mark >= Marks)
        irrecoverable_error("%s: mark (%u) >= Marks (%u)", __PRETTY_FUNCTION__, mark, Marks);

    return find_next(index, next_index, [mark](const Node* node) { return node->marks[mark]; });
}

template <typename T, typename Index, uint Shift, uint Marks>
void RadixTree<T, Index, Shift, Marks>::clear_mark(Index index, uint mark)
{
    if (mark >= Marks)
        irrecoverable_error("%s: mark (%u) >= Marks (%u)", __PRETTY_FUNCTION__, mark, Marks);

    if (required_height(index) > height)
        return;

    Node* path[MAX_HEIGHT] = {};

    Node* cur = root;
    for (uint level = height - 1; level > 0; --level)
    {
        path[level] = cur;
        cur = cur->slots[slot_at(index, level)].child;
        if (cur == nullptr)
            return;
    }
    path[0] = cur;
    if (!(cur->marks[mark] & (bitfield_type(1) << slot_at(index, 0))))
        return;

    // Now that we are certain that the element is present, we can (potentially recursively) remove the mark
    for (uint level = 0; level < height; ++level)
    {
        cur = path[level];
        const bitfield_type bit = bitfield_type(1) << slot_at(index, level);
        cur->marks[mark] &= ~bit;

        if (cur->marks[mark])
            break;
    }
}

template <typename T, typename Index, uint Shift, uint Marks>
bool RadixTree<T, Index, Shift, Marks>::is_marked(Index index, uint mark) const
{
    if (mark >= Marks)
        irrecoverable_error("%s: mark (%u) >= Marks (%u)", __PRETTY_FUNCTION__, mark, Marks);

    if (required_height(index) > height)
        return false;

    Node* cur = root;
    for (uint level = height - 1; level > 0; --level)
    {
        cur = cur->slots[slot_at(index, level)].child;
        if (cur == nullptr)
            return false;
    }

    return cur->marks[mark] & (bitfield_type(1) << slot_at(index, 0));
}
