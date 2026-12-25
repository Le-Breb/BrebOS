#pragma once

#define PAGE_SIZE		4096
#define PAGE_PRESENT	0x1
#define PAGE_WRITE		0x2
#define PAGE_USER		0x4
#define PAGE_PWD		0X08
#define PAGE_PCD		0x10
#define PAGE_ACCESSED	0x20
#define PAGE_DIRTY		0x40
#define PAGE_PAT		0x80
#define PAGE_LAZY_ZERO	0x200 // Page is lazily zeroed, meaning it will be allocated and zeroed on first access
#define PAGE_COW		0x800 // Page is Copy On Write, meaning it is shared between processes and will be copied on first write
// Only meaningful on a non-present PTE: the page belongs to a file mapping but has not been mapped to a page cache frame
// yet. It reserves the page so that it is not handed out to another allocation
#define PAGE_FILE_BACKED	0x400
#define PAGE_BREBOS_MANAGED_FLAGS (PAGE_PRESENT | PAGE_WRITE | PAGE_USER | PAGE_LAZY_ZERO | PAGE_COW | PAGE_FILE_BACKED)

#define PDT_ENTRIES 1024
#define PT_ENTRIES 1024

/* Minimum memory block size to allocate to reduce calls to sbrk */
#define N_ALLOC 1024
#define FREE_THRESHOLD (10 * PAGE_SIZE) // Maximum bytes freed before attempting to free pages

#define STACK_SIZE 4096
#define KERNEL_VIRTUAL_BASE 0xC0000000

#define ADDR_PDE(addr) ((addr) >> 22)
#define ADDR_PTE(addr) (((addr) >> 12) & 0x3FF)
#define ADDR_PAGE(addr) ((addr) >> 12)
#define INVALIDATE_PAGE(pde, pte) __asm__ volatile("invlpg (%0)" : : "r" (VIRT_ADDR(pde, pte, 0)));
#define FRAME_ID_ADDR(i) ((i) << 12)
#define VIRT_ADDR(pde, pte, offset) ((pde) << 22 | (pte) << 12 | (offset))
#define PTE_PHYS_ADDR(i) (FRAME_ID_ADDR((PDT_ENTRIES + (i))))
#define PTE_USED(page_tables, i) (PTE(page_tables, i) & (PAGE_PRESENT | PAGE_LAZY_ZERO | PAGE_FILE_BACKED))
#define PTE(page_tables, i) (page_tables[(i) >> 10].entries[(i) & 0x3FF])
#define PTE_FLAGS_MASK 0xFFF
#define PTE_FLAGS(pte) ((pte) & PTE_FLAGS_MASK)
#define PTE_FRAME(pte) ((pte) >> 12)
#define FRAME_USED(i) (Memory::frame_rc[i])
#define FRAME_FREE(i) !(FRAME_USED(i))
#define MARK_FRAME_USED(frame_id) {\
	if (Memory::frame_rc[(frame_id)]) { irrecoverable_error("%s: %d Trying to allocate frame which is already allocated", __FILE__, __LINE__); } \
	Memory::frame_rc[(frame_id)]++; \
	Memory::count_frame((frame_id), 1);}
#define MARK_FRAME_FREE(i) {if (Memory::frame_rc[(i)] > 1){irrecoverable_error \
	("Kernel is trying to free a frame which is referenced by a process");} \
else \
{\
Memory::frame_rc[(i)] = 0; \
Memory::count_frame((i), -1);}\
Memory::lowest_free_frame = min(Memory::lowest_free_frame, (i)); \
}
#define CORRECT_PT_FOR_HIGHER_HALF(page_table, virt_addr) (((virt_addr) >= KERNEL_VIRTUAL_BASE) ? Memory::page_tables : page_table)
#define __PHYS_ADDR(page_tables, virt_addr) ((page_tables[(virt_addr) >> 22].entries[((virt_addr) >> 12) & 0x3FF] & ~0xFFF) | ((virt_addr) & 0xFFF))
#define PHYS_ADDR(page_tables, virt_addr) __PHYS_ADDR(CORRECT_PT_FOR_HIGHER_HALF(page_tables, virt_addr), virt_addr)
#define PAGE_ADDR(page_id) ((page_id) << 12)
#define ADDR_PAGE_OFF(addr) ((addr) & (PAGE_SIZE - 1))
#define IS_PAGE_ALIGNED(addr) (ADDR_PAGE_OFF(addr) == 0)
#define IS_PAGE_SIZE_MUL(size) (ADDR_PAGE_OFF(size) == 0)
#define PAGE_ALIGN(addr) ((addr) & ~(PAGE_SIZE - 1))

#define DEFAULT_K_PROT (PROT_READ | PROT_WRITE)
#define DEFAULT_K_FLAGS (MAP_ANONYMOUS | MAP_PRIVATE)
#define DEFAULT_K_POLICY (PAGE_WRITE | PAGE_PRESENT)
#define DEFAULT_U_PROT (PROT_READ | PROT_WRITE)
#define DEFAULT_U_FLAGS (MAP_ANONYMOUS | MAP_PRIVATE)
#define DEFAULT_U_POLICY (PAGE_WRITE | PAGE_PRESENT | PAGE_USER)

typedef unsigned int uint;

namespace Memory
{

}
