#ifndef INCLUDE_ELF_H
#define INCLUDE_ELF_H

#include "ELF_defines.h"
#include <kstddef.h>
#include <kstring.h>
#include "../file_management/dentry.h"

enum ELF_type
{
	Executable,
	SharedObject,
	Relocatable
};

class ELF
{
	ELF(int fd, Elf32_Ehdr* elf32Ehdr, Elf32_Phdr* elf32Phdr, Elf32_Shdr* elf32Shdr, uint start_address, size_t file_size);
	ELF(int fd, void* file, size_t file_size);

public:
	Elf32_Ehdr global_hdr;
	Elf32_Phdr* prog_hdrs = nullptr;
	Elf32_Shdr* section_hdrs = nullptr;
	Elf32_Dyn* dyn_table = nullptr;
	Elf32_Sym* dynsym = nullptr;
	Elf32_Shdr* dynsym_hdr = nullptr;
	Elf32_Sym* symtab = nullptr;
	Elf32_Shdr* symtab_hdr = nullptr;
	const char* interpreter_name = nullptr;
	const char* dynsym_strtab = nullptr;
	const char* strtab = nullptr;
	const char* shstrtab = nullptr;
	size_t num_dyn_relocs = 0;
    Elf32_Addr runtime_got_addr = ELF32_ADDR_ERR;
    Elf32_Addr hash_table_runtime_address = ELF32_ADDR_ERR;

	void* file_buf = nullptr;
	size_t file_size;
	int fd;

	static ELF* new_ELF(SharedPointer<Dentry> dentry);

	~ELF();

	/**
	 * Get the highest address in the runtime address space of an ELF file
	 * @return highest runtime address
	 */
	[[nodiscard]] uint get_highest_runtime_addr() const;

	Elf32_Sym* get_symbol(const char* symbol_name) const;

	/**
	 * Checks whether an ELF file is valid and supported
	 * @param dentry dentry of the ELF
	 * @param expected_type expected type of the ELF
	 * @return ELF* if it is valid, nullptr otherwise
	 */
	static ELF* is_valid(SharedPointer<Dentry> dentry, ELF_type expected_type);

	[[nodiscard]] size_t base_address() const;

	[[nodiscard]] size_t num_pages() const;
};

#endif //INCLUDE_ELF_H