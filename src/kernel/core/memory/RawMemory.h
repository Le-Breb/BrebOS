#pragma once

#include <cstdint>
#include "kstring.h"
#include "kstddef.h"
#include "MemoryDefines.h"
#include "../../utils/optional.h"
#include "../../utils/shared_pointer.h"

class FileInterface;
namespace Memory
{
    typedef struct
	{
		uint entries[PT_ENTRIES];
	} page_table_t;

	typedef struct
	{
		uint entries[PDT_ENTRIES];
	} pdt_t;

	typedef struct
	{
		uint start_addr, size;
	} GRUB_module;

	struct alloc_params
	{
		int flags;
		void* hint;
		bool mandatory_hint;
	};

	struct cached_page; // Defined in PageCache.h
	extern cached_page** frame_cache_page; // frame id -> page cache page, nullptr if none

	/** References a PTE in the reverse map of a cached page. Defined in PageCache.cpp */
	void rmap_add(cached_page* page, pdt_t* pdt, page_table_t* pt, uint page_id);

	/** Removes a PTE from the reverse map of a cached page, it must be referenced. Defined in PageCache.cpp */
	void rmap_remove(cached_page* page, page_table_t* pt, uint page_id);

	extern "C" void boot_page_directory();

	extern "C" void boot_page_table1();

	/** Reload cr3 which will acknowledge every pte change and invalidate TLB */
	extern "C" void reload_cr3_asm();

	extern pdt_t* pdt;
	extern page_table_t* asm_pt1;
	extern page_table_t* page_tables;
	extern GRUB_module* grub_modules;
	extern uint* frame_to_page; // Maps frame id to page id. Filled only by register_physical_memory
	extern uint* frame_rc;
	extern uint lowest_free_pe_user;
	extern uint lowest_free_frame;
	extern uint num_fixed_frames; // First frames, holding the kernel and its tables. Never allocated
	extern uint num_ram_frames; // -1 if unknown
	extern uint num_used_frames; // Within the RAM, fixed ones excluded

	// Frames which are not RAM (e.g. device memory) are not counted
	inline void count_frame(uint frame_id, int diff)
	{
		if (frame_id >= num_fixed_frames && frame_id < num_ram_frames)
			num_used_frames += diff;
	}
	extern uint* stack_top_ptr;
	extern uint* lowest_free_pe; // Pointer to kernel_process.lowest_free_pe

	struct hint_info
	{
		uintptr_t hint;
		bool is_mandatory;
	};

	struct page_info
	{
		int flags, policy;
		bool operator==(const page_info& other) const {return flags == other.flags && policy == other.policy;}
	};

	struct underlying_file
	{
		SharedPointer<FileInterface> file;
		uint offset_in_pages;

		bool operator==(const underlying_file& other) const { return file == other.file && offset_in_pages == other.offset_in_pages;}
	};

	struct allocation
	{
		uintptr_t start, end;
		struct page_info page_info;
		Optional<struct underlying_file> underlying_file;

		bool operator==(const allocation& other) const {return !memcmp(this, &other, sizeof(*this));}
	};

	extern const page_info DEFAULT_K_PAGE_INFO;
	extern const page_info DEFAULT_U_PAGE_INFO;
	extern const hint_info DEFAULT_HINT_INFO;
	constexpr inline hint_info NULL_HINT{0, false};

	void allocate_page(uint frame_id, uint page_id, int policy);

	void allocate_page(uint page_id, int policy);

	/** Get index of lowest free page id and update lowest_free_page to next free page id */
	uint get_free_frame();

	/** Get index of lowest free page entry id in higher half and update lowest_free_pe to next free page id */
	uint get_free_pe();

	/**
	 * Maps a page to an already referenced frame (sharing), or updates the flags of a mapping without frame (frame_id
	 * must then be 0). The new reference is taken before the page table is accessed.
	 */
	void update_page(uint page_id, pdt_t* pdt, page_table_t* pt, uint frame_id, uint flags, bool update_cache);

	/**
	 * Sets a page's flags. If they describe a present, non lazy page, a free frame is allocated and marked used before
	 * the page table is accessed. Otherwise, the entry is written without frame (unmapping, lazy zero...).
	 */
	void update_page(uint page_id, pdt_t* pdt, page_table_t* pt, uint flags, bool update_cache);

	uint get_contiguous_pages(uint n, const hint_info& hint_info, const page_table_t* pt, uint lowest_free_page_entry);
}
