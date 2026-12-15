#include "Memtree.h"
#include "kstring.h"
#include <fcntl.h>
#include <sys/mman.h>
#include "../../utils/comparison.h"
#include "../../processes/process.h"
#include "SlabAllocator.h"
#include "RawMemory.h"
#include "../../processes/scheduler.h"

#define ENSURE_VALIDITY 0

namespace Memory
{
    int MemTree::compare_func(const allocation& a, const allocation& b)
    {
        return a.start == b.start
                   ? 0
                   : a.start > b.start ? 1 : -1;
    }

    void MemTree::shrink_block(Node* node, uint size)
    {
        node->data.end -= size;
    }

    uintptr_t MemTree::node_size(const Node* node)
    {
        return node->data.end - node->data.start;
    }

    void MemTree::ensure_validity_aux(Node* node, Node* tree_root)
    {
        if (!node)
            return;
        ensure_validity_aux_aux(node, tree_root);
        if (node->left)
        {
            if (compare_func(node->data, node->left->data) < 0)
                irrecoverable_error("MemTree: order is wrong");
            ensure_validity_aux(node->left, tree_root);
        }
        if (node->right)
        {
            if (compare_func(node->data, node->right->data) > 0)
                irrecoverable_error("MemTree: order is wrong");
            ensure_validity_aux(node->right, tree_root);
        }
    }

    bool do_overlap(const allocation& alloc1, const allocation& alloc2)
    {
        return alloc1.start < alloc2.end && alloc2.start < alloc1.end;
    }

    void MemTree::ensure_validity_aux_aux(Node* node, const Node* root)
    {
        if (node != root && do_overlap(node->data, root->data))
            irrecoverable_error("memtree overlap detected");
        if (root->left)
            ensure_validity_aux_aux(node, root->left);
        if (root->right)
            ensure_validity_aux_aux(node, root->right);
    }

    MemTree::Node* MemTree::get_lowest_alloc() const
    {
        if (!root)
            return nullptr;

        Node* node = root;
        while (node->left)
            node = node->left;
        return node;
    }

    uint MemTree::get_total_size_aux(const Node* node)
    {
        if (!node)
            return 0;
        return node_size(node) + get_total_size_aux(node->left) + get_total_size_aux(node->right);
    }

    MemTree::Node* MemTree::duplicate_node(const Node* node, Node* parent)
    {
        if (!node)
            return nullptr;
        Node* dup = new (allocator()) Node(node->data);
        dup->parent = parent; // Do NOT set to node->parent as our parent should be the COPY of node->parent
        dup->color = node->color;
        dup->left = duplicate_node(node->left, dup);
        dup->right = duplicate_node(node->right, dup);

        return dup;
    }

    void MemTree::print_out(const Node* node)
    {
        if (!node)
            return;

        print_out(node->left);
        printf("[0x%08x, 0x%08x]\n", node->data.start, node->data.end);
        print_out(node->right);
    }

    MemTree::MemTree() : RBTree(compare_func,
                                []() {return static_cast<Node*>(NodeAllocator::get_instance()->alloc());},
                                [](Node* node) {NodeAllocator::get_instance()->free(node);})
    {
    }

    MemTree::MemTree(const MemTree& other) : RBTree(compare_func, other.allocator, other.deallocator)
    {
        root = duplicate_node(other.root, nullptr);
    }

    MemTree& MemTree::operator=(const MemTree& other)
    {
        if (this == &other)
            return *this;

        allocator = other.allocator;
        deallocator = other.deallocator;

        if (root)
            irrecoverable_error("Overwriting a non-empty Memtree with another one. What to do with the original one is unknown for now");
        root = duplicate_node(other.root, nullptr);

        return *this;
    }

    void* MemTree::map_anonymous(uint num_pages, const page_info& page_info, Process* process, const hint_info& hint_info)
    {
        if (busy) [[unlikely]]
            irrecoverable_error("reentrency detected");
        busy = 5;

        const int policy = page_info.policy;
        if ((policy & PAGE_PRESENT && policy & PAGE_LAZY_ZERO) || !(policy & (PAGE_PRESENT | PAGE_LAZY_ZERO))) [[unlikely]]
            irrecoverable_error("%s: invalid policy", __PRETTY_FUNCTION__);
        if (!num_pages) [[unlikely]]
            irrecoverable_error("%s: empty mapping requested", __PRETTY_FUNCTION__);

        void* mem = sbrk(num_pages, page_info, hint_info, process);
        if (mem)
        {
            const uintptr_t start = reinterpret_cast<uintptr_t>(mem);
            insert({start, start + PAGE_ADDR(num_pages), page_info, nullopt});
        }

#if ENSURE_VALIDITY
        ensure_validity();
#endif

        busy = false;
        return mem;
    }

    MemTree::FreeState MemTree::free_mapping(uintptr_t address, const Process* process)
    {
        if (busy) [[unlikely]]
            irrecoverable_error("reentrency detected");
        busy = 6;

        if (!address) [[unlikely]]
            { busy = false; return FreeState::OK; }

        Node* node = search({address, address, DEFAULT_K_PAGE_INFO, nullopt});
        if (!node) [[unlikely]]
            { busy = false; return FreeState::NOT_FOUND; }

        unmap_node(node, process);

#if ENSURE_VALIDITY
        ensure_validity();
#endif

        busy = false;
        return FreeState::OK;
    }

    void MemTree::ensure_validity() const
    {
        check_invariants();
        if (!root)
            return;

        if (root->parent) [[unlikely]]
            irrecoverable_error("root parent != nullptr");

        if (root->color != BLACK) [[unlikely]]
            irrecoverable_error("root is red");
#if ENSURE_VALIDITY > 1
        ensure_validity_aux(root, root);
#endif
    }

    void MemTree::free_all(const Process* process)
    {
        if (busy) [[unlikely]]
            irrecoverable_error("reentrency detected");
        busy = 2;
        while (Node* node = get_lowest_alloc())
        {
            for (uint page = ADDR_PAGE(node->data.start); page < ADDR_PAGE(node->data.end); page++)
                process->update_pte(page, 0, false);

            // Must come after clearing PTEs: deleting a node may release the last reference to a file, destroying its
            // inode, which requires that no PTE maps its cached pages anymore
            deleteNode(node);
        }
        busy = false;
    }

    void MemTree::register_external_allocation(const allocation& allocation)
    {
        if (busy) [[unlikely]]
            irrecoverable_error("reentrency detected");
        busy = 1;
#if not ENSURE_VALIDITY
        Node node = Node(allocation);
        if (root)
            ensure_validity_aux_aux(&node, root);
#endif
        insert(allocation);
#if ENSURE_VALIDITY
        ensure_validity();
#endif
        busy = false;
    }

    uint MemTree::get_total_size() const
    {
        return get_total_size_aux(root);
    }

    MemTree::Node* MemTree::get_addr_node(uintptr_t addr) const
    {
        Node* curr = root;

        while (curr)
        {
            if (curr->data.start <= addr && curr->data.end > addr)
                return curr;
            if (curr->data.end <= addr)
                curr = curr->right;
            else
                curr = curr->left;
        }

        return nullptr;
    }

    Optional<allocation> MemTree::get_addr_alloc(uintptr_t addr) const
    {
        if (const Node* node = get_addr_node(addr))
            return {node->data};
        return nullopt;
    }

    MemTree::Node* MemTree::get_next_node(uintptr_t addr) const
    {
        Node* curr = root;
        Node* next = nullptr;

        while (curr)
        {
            if (curr->data.start > addr)
            {
                next = curr;
                curr = curr->left;
            }
            else
                curr = curr->right;
        }

        return next;
    }

    void MemTree::split_node(Node* node, uintptr_t at)
    {
        if (!IS_PAGE_ALIGNED(at) || at <= node->data.start || at >= node->data.end) [[unlikely]]
            irrecoverable_error("%s: invalid split of [0x%x, 0x%x) at 0x%x", __func__, node->data.start, node->data.end, at);

        allocation right = node->data;
        right.start = at;
        if (right.underlying_file)
            right.underlying_file->offset_in_pages += ADDR_PAGE(at - node->data.start);
        shrink_block(node, node->data.end - at);
        insert(right);
    }

    void MemTree::unmap_node(Node* node, const Process* process)
    {
        for (uint page = ADDR_PAGE(node->data.start); page < ADDR_PAGE(node->data.end); page++)
            process->update_pte(page, 0, true);

        // Must come after clearing PTEs: deleting the node may release the last reference to a file, destroying its
        // inode, which requires that no PTE maps its cached pages anymore
        deleteNode(node);
    }

    bool MemTree::is_range_user_accessible(uintptr_t start, uintptr_t end) const
    {
        uintptr_t addr = start;
        while (addr < end)
        {
            const Node* node = get_addr_node(addr);
            if (!node)
                node = get_next_node(addr);
            if (!node || node->data.start >= end)
                return true;
            if (!(node->data.page_info.policy & PAGE_USER))
                return false;
            addr = node->data.end;
        }

        return true;
    }

    bool MemTree::can_grant_write(uintptr_t start, uintptr_t end) const
    {
        uintptr_t addr = start;
        while (addr < end)
        {
            const Node* node = get_addr_node(addr);
            if (!node)
                node = get_next_node(addr);
            if (!node || node->data.start >= end)
                return true;
            const allocation& alloc = node->data;
            if (alloc.page_info.flags & MAP_SHARED && alloc.underlying_file &&
                (alloc.underlying_file->file->flags & (O_RDONLY | O_WRONLY | O_RDWR)) != O_RDWR)
                return false;
            addr = alloc.end;
        }

        return true;
    }

    void MemTree::set_write_permission(uintptr_t start, uintptr_t end, bool write)
    {
        if (busy) [[unlikely]]
            irrecoverable_error("reentrency detected");
        busy = 1;

        uintptr_t addr = start;
        while (addr < end)
        {
            Node* node = get_addr_node(addr);
            if (!node) // No allocation there, move on to next allocation
            {
                const Node* next = get_next_node(addr);
                if (!next)
                    break;
                addr = next->data.start;
                continue;
            }
            if ((bool)(node->data.page_info.policy & PAGE_WRITE) == write)
            {
                addr = node->data.end;
                continue;
            }

            // Isolate the part of the allocation within the range. Node pointers are looked up again after each
            // split, as insertion may restructure the tree
            if (node->data.start < addr)
            {
                split_node(node, addr);
                continue;
            }
            if (node->data.end > end)
            {
                split_node(node, end);
                node = get_addr_node(addr);
            }

            if (write)
                node->data.page_info.policy |= PAGE_WRITE;
            else
                node->data.page_info.policy &= ~PAGE_WRITE;
            addr = node->data.end;
        }

#if ENSURE_VALIDITY
        ensure_validity();
#endif
        busy = false;
    }

    bool MemTree::unmap(uintptr_t start, uintptr_t end, const Process* process)
    {
        if (busy) [[unlikely]]
            irrecoverable_error("reentrency detected");

        // Check before modifying anything, so that a refusal leaves the tree untouched
        if (!is_range_user_accessible(start, end))
            return false;

        busy = 1;

        uintptr_t addr = start;
        while (addr < end)
        {
            Node* node = get_addr_node(addr);
            if (!node) // No allocation there, move on to next allocation
            {
                const Node* next = get_next_node(addr);
                if (!next)
                    break;
                addr = next->data.start;
                continue;
            }

            // Isolate the part of the allocation within the range. Node pointers are looked up again after each
            // split, as insertion may restructure the tree
            if (node->data.start < addr)
            {
                split_node(node, addr);
                continue;
            }
            if (node->data.end > end)
            {
                split_node(node, end);
                node = get_addr_node(addr);
            }

            const uintptr_t node_end = node->data.end;
            unmap_node(node, process);
            addr = node_end;
        }

#if ENSURE_VALIDITY
        ensure_validity();
#endif
        busy = false;
        return true;
    }
}
