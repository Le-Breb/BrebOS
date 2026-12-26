#include "ELF.h"
#include <kstring.h>

#include "scheduler.h"
#include "../core/fb.h"
#include "../file_management/VFS.h"
#include "abi-bits/fcntl.h"
#include "abi-bits/vm-flags.h"

#define is_valid_exit_err {delete elf; return nullptr;}

ELF* ELF::is_valid(SharedPointer<Dentry> dentry, ELF_type expected_type)
{
    ELF* elf = new_ELF(dentry);
    if (!elf)
        return nullptr;

    // Ensure this is an ELF
    if (elf->global_hdr.e_ident[0] != 0x7F || elf->global_hdr.e_ident[1] != 'E' || elf->global_hdr.e_ident[2] != 'L' ||
        elf->global_hdr.e_ident[3] != 'F')
    {
        printf_error("Not an ELF");
        is_valid_exit_err
    }

    // Ensure program is 32 bits
    if (elf->global_hdr.e_ident[4] != 1)
    {
        printf_error("Not a 32 bit program");
        is_valid_exit_err
    }

    switch (expected_type)
    {
    case Executable:
        if (elf->global_hdr.e_type != ET_EXEC)
        {
            printf_error("Not an executable ELF");
            is_valid_exit_err
        }
        break;
    case SharedObject:
        if (elf->global_hdr.e_type != ET_DYN)
        {
            printf_error("Not an executable ELF");
            is_valid_exit_err
        }
        break;
    case Relocatable:
        if (elf->global_hdr.e_type != ET_REL)
        {
            printf_error("Not an executable ELF");
            is_valid_exit_err
        }
        break;
    }
    //printf("Endianness: %s\n", elf32Ehdr->e_ident[5] == 1 ? "Little" : "Big");

    // ELF imposes that first section header is null
    if (elf->section_hdrs[0].sh_type != SHT_NULL)
    {
        printf_error("Not a valid ELF file");
        is_valid_exit_err
    }

    // Ensure program is supported
    for (int k = 0; k < elf->global_hdr.e_shnum; ++k)
    {
        Elf32_Shdr* h = &elf->section_hdrs[k];
        switch (h->sh_type)
        {
        case SHT_NULL:
        case SHT_PROGBITS:
        case SHT_NOBITS:
        case SHT_SYMTAB:
        case SHT_STRTAB:
        case SHT_DYNSYM:
        case SHT_HASH:
        case SHT_GNU_HASH:
        case SHT_REL:
        case SHT_DYNAMIC:
        case SHT_INIT_ARRAY:
        case SHT_FINI_ARRAY:
        case SHT_GNU_versym:
        case SHT_GNU_verneed:
        case SHT_GNU_verdef:
            break;
        default:
            printf_error("Section type not supported: %i. Aborting", h->sh_type);
            is_valid_exit_err
        }
    }

    if (elf->global_hdr.e_phnum == 0)
    {
        printf_error("No program header");
        is_valid_exit_err
    }

    // Check that program headers types are supported
    constexpr Elf32_Word supported_phdr_types[] = {PT_LOAD, PT_INTERP, PT_TLS, PT_GNU_EH_FRAME, PT_GNU_STACK, PT_DYNAMIC, PT_PHDR};
    bool has_phdr = false;
    for (int k = 0; k < elf->global_hdr.e_phnum; ++k)
    {
        Elf32_Phdr* h = &elf->prog_hdrs[k];
        has_phdr |= h->p_type == PT_PHDR;

        bool supported = false;
        for (const auto supported_type : supported_phdr_types)
            if (supported_type == h->p_type)
                {supported = true; break;}
        if (!supported)
            is_valid_exit_err

        // Segment must be in user space, and its data within the file
        if (h->p_type == PT_LOAD &&
            (h->p_vaddr >= KERNEL_VIRTUAL_BASE || h->p_memsz > KERNEL_VIRTUAL_BASE - h->p_vaddr ||
             h->p_filesz > h->p_memsz || h->p_offset > elf->file_size || h->p_filesz > elf->file_size - h->p_offset))
        {
            printf_error("Invalid segment");
            is_valid_exit_err
        }
    }

    // Check that no read-only page overlaps with a write-allowed page
    uint elf_num_pages = elf->num_pages();
    bool* ro_pages = (bool*)calloc(elf_num_pages, sizeof(bool));
    for (int k = 0; k < elf->global_hdr.e_phnum; ++k)
    {
        Elf32_Phdr* h = &elf->prog_hdrs[k];
        if (h->p_type != PT_LOAD)
            continue;

        bool segment_write = h->p_flags & PF_W;

        uint n_pages = (h->p_memsz + PAGE_SIZE - 1) >> 12;
        for (size_t j = 0; j < n_pages; ++j)
        {
            uint page_id = (h->p_vaddr >> 12) + j;
            if (segment_write)
            {
                if (ro_pages[page_id])
                {
                    free(ro_pages);
                    is_valid_exit_err
                }
            }
            else
                ro_pages[page_id] = true;
        }
    }
    free(ro_pages);

    size_t base_addr = elf->base_address();
    /*if (base_addr < PAGE_SIZE)
    {
        printf_error("Base address (%zu) < PAGE_SIZE (%u). Aborting", base_addr, PAGE_SIZE);
        is_valid_exit_err
    }*/
    if (base_addr == (size_t)-1)
    {
        printf_error("Cannot compute base address. Aborting");
        is_valid_exit_err
    }

    if (!elf->interpreter_name)
        return elf;

    if (expected_type == SharedObject)
    {
        printf_error("An interpreter can't have an interpreter");
        is_valid_exit_err
    }

    if (!has_phdr)
    {
        printf_error("No PHDR segment");
        is_valid_exit_err
    }

    if (elf->dyn_table == nullptr)
    {
        printf_error("No dynamic symbol table");
        is_valid_exit_err
    }

    if (!VFS::browse_to(elf->interpreter_name).is_ok())
    {
        printf_error("Missing interpreter: %s", elf->interpreter_name);
        is_valid_exit_err
    }

    if (elf->runtime_got_addr == ELF32_ADDR_ERR)
    {
        printf_error("No GOT");
        is_valid_exit_err
    }

    return elf;
}

uint ELF::get_highest_runtime_addr() const
{
    uint highest_addr = 0;
    for (int k = 0; k < global_hdr.e_phnum; ++k)
    {
        Elf32_Phdr* h = &prog_hdrs[k];
        if (h->p_type != PT_LOAD)
            continue;

        uint high_addr = h->p_vaddr + h->p_memsz;
        if (high_addr > highest_addr)
            highest_addr = high_addr;
    }

    return highest_addr;
}

Elf32_Sym* ELF::get_symbol(const char* symbol_name) const
{
    uint symtab_num_entries = symtab_hdr->sh_size / symtab_hdr->sh_entsize;
    for (uint i = 1; i < symtab_num_entries; i++)
    {
        if (strcmp(&strtab[symtab[i].st_name], symbol_name) == 0)
            return &symtab[i];
    }

    return nullptr;
}

ELF::ELF(int fd, Elf32_Ehdr* elf32Ehdr, Elf32_Phdr* elf32Phdr, Elf32_Shdr* elf32Shdr,
         uint start_address, size_t file_size) : global_hdr(*elf32Ehdr), file_buf((void*)start_address), file_size(file_size), fd(fd)
{
    prog_hdrs = elf32Phdr;
    section_hdrs = elf32Shdr;

    for (int k = 0; k < this->global_hdr.e_shnum; ++k)
    {
        switch (Elf32_Shdr* h = &section_hdrs[k]; h->sh_type)
        {
            case SHT_DYNAMIC:
                dyn_table = (Elf32_Dyn*)(start_address + h->sh_offset);
                break;
            case SHT_SYMTAB:
            {
                symtab_hdr = h;
                symtab = (Elf32_Sym*)(start_address + symtab_hdr->sh_offset);

                Elf32_Shdr* strtab_hdr = (Elf32_Shdr*)((uint)elf32Shdr + elf32Ehdr->e_shentsize * symtab_hdr->sh_link);
                strtab = (char*)start_address + strtab_hdr->sh_offset;
                break;
            }
            case SHT_DYNSYM:
            {
                dynsym_hdr = h;
                Elf32_Shdr* dyn_strtab_h = &section_hdrs[h->sh_link];
                dynsym_strtab = (char*)start_address + dyn_strtab_h->sh_offset;
                break;
            }
            default:
                break;
        }
    }


    for (int k = 0; k < this->global_hdr.e_phnum; ++k)
    {
        const Elf32_Phdr* h = &prog_hdrs[k];

        if (h->p_type != PT_INTERP)
            continue;

        interpreter_name = (char*)start_address + h->p_offset;
        break;
    }

    Elf32_Shdr* sh_strtab_h = (Elf32_Shdr*)((uint)elf32Shdr +
        elf32Ehdr->e_shentsize * elf32Ehdr->e_shstrndx);
    shstrtab = (char*)start_address + sh_strtab_h->sh_offset;

    dynsym = dynsym_hdr ? (Elf32_Sym*)(start_address + dynsym_hdr->sh_offset) : nullptr;

    // In order to know whether base address should be retrieved from values, refer to Figure 2-10: Dynamic Array Tags
    // in http://www.skyfree.org/linux/references/ELF_Format.pdf
    if (dyn_table)
    {
        for (const Elf32_Dyn* d = dyn_table; d->d_tag != DT_NULL; d++)
        {
            switch (d->d_tag)
            {
                case DT_PLTGOT:
                    runtime_got_addr = d->d_un.d_val;
                    break;
                case DT_HASH:
                {
                    hash_table_runtime_address = d->d_un.d_val;
                    break;
                }
                default:
                    break;
            }
        }
    }
}

ELF::ELF(int fd, void* file, size_t file_size) : ELF(fd, (Elf32_Ehdr*)file,
          (Elf32_Phdr*)((Elf32_Addr)file + ((Elf32_Ehdr*)file)->e_phoff),
          (Elf32_Shdr*)((Elf32_Addr)file + ((Elf32_Ehdr*)file)->e_shoff),
          (Elf32_Addr)file, file_size)
{

}

ELF* ELF::new_ELF(SharedPointer<Dentry> dentry)
{
    Process* current_process = Scheduler::get_running_process();
    int err;
    const uint64_t inode_size = Dentry::follow_mount(dentry)->inode->size;
    if (inode_size > UINT32_MAX)
    {
        printf_warn("%s: file too big to be mapped (%llu bytes)\n", __PRETTY_FUNCTION__, inode_size);
        return nullptr;
    }
    const size_t file_size = (size_t)inode_size;
    if (file_size < sizeof(Elf32_Ehdr))
        return nullptr;
    const int fd = current_process->open(dentry, O_RDONLY, 0777);
    if (fd < 0)
    {
        printf_warn("%s: open failed\n", __PRETTY_FUNCTION__);
        return nullptr;
    };

    void* file_data = Memory::mmap(nullptr, file_size, PROT_READ, MAP_PRIVATE, fd, 0, err, current_process, false, false);
    if (!file_data)
    {
        printf_warn("%s: mmap failed\n", __PRETTY_FUNCTION__);
        current_process->close(fd);
        return nullptr;
    }

    // The constructor follows the headers, so they must be checked first
    const auto* hdr = (const Elf32_Ehdr*)file_data;
    if (memcmp(hdr->e_ident, "\x7F" "ELF", 4) ||
        (uint64_t)hdr->e_phoff + hdr->e_phnum * sizeof(Elf32_Phdr) > file_size ||
        (uint64_t)hdr->e_shoff + hdr->e_shnum * sizeof(Elf32_Shdr) > file_size)
    {
        printf_error("Not an ELF");
        Memory::munmap(file_data, file_size, current_process);
        current_process->close(fd);
        return nullptr;
    }

    return new ELF(fd, file_data, file_size);
}

ELF::~ELF()
{
    if (Memory::munmap(file_buf, file_size, Scheduler::get_running_process()) < 0)
        irrecoverable_error("%s: munmap failed", __PRETTY_FUNCTION__);
    Scheduler::get_running_process()->close(fd);
}

size_t ELF::base_address() const
{
    size_t lowest_address = -1;
    for (int k = 0; k < global_hdr.e_phnum; ++k)
    {
        const Elf32_Phdr* h = &prog_hdrs[k];
        if (h->p_type != PT_LOAD)
            continue;

        if (const uint addr = h->p_vaddr; addr < lowest_address)
            lowest_address = addr;
    }

    return lowest_address & ~(PAGE_SIZE - 1); // Truncate to nearest page size multiple
}

size_t ELF::num_pages() const
{
    return (get_highest_runtime_addr() + PAGE_SIZE - 1) >> 12;
}
