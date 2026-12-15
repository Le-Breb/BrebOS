#pragma once

#include <stdint.h>
#include "SlabAllocator.h"
#include "../../utils/RedBlackTree.h"
#include "../../utils/optional.h"

typedef unsigned int uint;

class Process;

namespace Memory
{
    class MemTree : protected RBTree<allocation>
    {
        using NodeAllocator = SlabAllocatorT<Node>;
        // Manual lock, present to prevent undesired reentrancy. Should only be temporary before a better sync
        // mechanism is implemented
        int busy = false;
    protected:
        /**
         * Compares two allocations a and b by their .data.start
         * @param a alloc a
         * @param b alloc b
         * @return -1 if lower, 0 if equal, 1 if greater
         */
        static int compare_func(const allocation& a, const allocation& b);

        /**
         * Shrinks a node size by shrink bytes
         * @param node node to shrink
         * @param size how much to shrink
         */
        static void shrink_block(Node* node, uint size);
        // Gets the size of a node allocation
        static uintptr_t node_size(const Node* node);
        static void ensure_validity_aux(Node* node, Node* tree_root);
        static void ensure_validity_aux_aux(Node* node, const Node* root);
        // Get the allocation with the lowest start address
        Node* get_lowest_alloc() const;
        static uint get_total_size_aux(const Node* node);
        /**
         * Duplicates a node (recursively doing the same for its children)
         * @param node node to be duplicate
         * @param parent COPY of the parent of the node to duplicate
         * @return copy of the node
         */
        Node* duplicate_node(const Node* node, Node* parent);
        // Displays every allocation in postorder
        static void print_out(const Node* node);
        // Returns the node whose allocation contains addr, or nullptr
        Node* get_addr_node(uintptr_t addr) const;
        // Returns the node with the lowest start address strictly greater than addr, or nullptr
        Node* get_next_node(uintptr_t addr) const;
        /**
         * Splits a node in two at address at. The node keeps [start, at), a new node is created for [at, end). If the
         * node is file-backed, the new node's file offset is adjusted accordingly
         * @param node node to split
         * @param at split address, must be page aligned and strictly inside the node
         */
        void split_node(Node* node, uintptr_t at);
        /**
         * Clears the PTEs of the pages of a node, then deletes it
         * @param node node to remove
         * @param process process the node belongs to
         */
        void unmap_node(Node* node, const Process* process);
        /**
         * Checks that a range only covers allocations that user code is allowed to access
         * @param start range start
         * @param end range end
         * @return false if an allocation within the range is not user accessible (e.g. syscall stack), else true
         */
        bool is_range_user_accessible(uintptr_t start, uintptr_t end) const;
    public:
        enum class FreeState
        {
            OK,
            NOT_FOUND
        };

        MemTree();
        MemTree(const MemTree& other);
        MemTree& operator=(const MemTree& other);

        /**
         * Allocates an anonymous mapping of num_pages fresh pages. The memory is not zeroed by this function
         * @param num_pages number of pages, must not be 0
         * @param page_info page info of the mapping
         * @param process process where the allocation takes place
         * @param hint_info hint to be respected
         * @return mapping start address, or nullptr if no virtual or physical memory is available
         */
        void* map_anonymous(uint num_pages, const page_info& page_info, Process* process, const hint_info& hint_info = DEFAULT_HINT_INFO);

        /**
         * Frees the mapping starting at address: clears the PTEs of its pages and removes it. If the mapping was split
         * (partial munmap or mprotect), only the part starting at address is freed
         * @param address mapping start address
         * @param process process the mapping belongs to
         */
        [[nodiscard]] FreeState free_mapping(uintptr_t address, const Process* process);
        void ensure_validity() const;
        void free_all(const Process* process); // Frees all allocations registered in the tree
        void register_external_allocation(const allocation& allocation); // Registered externally allocated memory
        [[nodiscard]] uint get_total_size() const;
        [[nodiscard]] Optional<allocation> get_addr_alloc(uintptr_t addr) const;
        /**
         * Checks that write permission can be granted to a range: shared file mappings need a fd open for writing
         * @param start range start
         * @param end range end
         * @return false if the range covers a shared mapping of a file that is not open for writing, else true
         */
        [[nodiscard]] bool can_grant_write(uintptr_t start, uintptr_t end) const;
        /**
         * Sets or removes write permission in the policy of allocations within [start, end), splitting allocations
         * that cross range bounds. File mappings rely on it to check permission upon page faults, and policies are
         * reused when growing or reusing allocations, so they must match the actual permission of their pages
         * @param start range start, page aligned
         * @param end range end, page aligned
         * @param write whether write permission should be granted
         */
        void set_write_permission(uintptr_t start, uintptr_t end, bool write);
        /**
         * Removes every allocation within [start, end) and clears the PTEs of their pages, splitting allocations that
         * cross range bounds. Nothing is modified and false is returned if the range covers memory that is not user
         * accessible
         * @param start range start, page aligned
         * @param end range end, page aligned
         * @param process process the allocations belong to
         * @return false if the range was refused, else true. Range may cover no allocation at all
         */
        [[nodiscard]] bool unmap(uintptr_t start, uintptr_t end, const Process* process);
    };
}
