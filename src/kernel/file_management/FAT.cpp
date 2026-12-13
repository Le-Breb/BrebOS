 #include "FAT.h"
#include <kstddef.h>
#include "ATA.h"
#include <kstring.h>
#include "superblock.h"
#include "dentry.h"
#include "../core/fb.h"
#include "../core/memory/memory.h"
#include "../utils/comparison.h"
#include "../utils/string.h"
#include <dirent.h>

#include "BlockDevice.h"
#include "Disk.h"
#include "USB/xHCI.h"

#define ALIGN_UP(x, align) (((x) + (align) - 1) & ~((align) - 1))

// Every inode a FAT instance handles has been created by it, so downcasting is safe
static FAT_Inode* finode(Inode* inode)
{
    return static_cast<FAT_Inode*>(inode);
}

list<FAT*>* FAT::drives = nullptr;

#define ERR_RET_FALSE(err_msg) \
    {                          \
        printf_error("%s: %s", __func__, err_msg); \
        return false;          \
    }

#define ERR_RET_NULL(err_msg) \
    {                          \
        printf_error("%s: %s", __func__, err_msg); \
        return nullptr;        \
    }

 FAT_Inode::FAT_Inode(const Superblock* superblock, uint size, Type type, ino_t id, nlink_t nlink, uid_t uid,
     gid_t gid, dev_t rdev, blkcnt_t blocks, time_t atime, time_t mtime, time_t ctime, uint first_cluster,
     uint dir_entry_cluster, uint dir_entry_index) : Inode(superblock, size, type, id, nlink, uid, gid, rdev,
         blocks, atime, mtime, ctime), first_cluster(first_cluster), dir_entry_cluster(dir_entry_cluster), dir_entry_index(dir_entry_index)
 {
 }

string LongDirEntry::utf16_to_utf8_cautionless_cast(const char* str, const uint length)
{
    const uint half_length = length / 2;

    uint n = 0;
    while (n < half_length && !(str[n * 2] == '\0' && str[n * 2 + 1] == '\0'))
        ++n;

    string casted_str(n, '\0');
    char* p = casted_str.data();
    for (uint i = 0; i < n; ++i)
        p[i] = str[i * 2];

    return casted_str;
}

string LongDirEntry::get_uglily_converted_utf8_name() const
{
    const auto n1 = utf16_to_utf8_cautionless_cast(name1, 10);

    string n2, n3;
    bool has_n2 = false, has_n3 = false;

    if (n1.size() >= 5)
    {
        n2 = utf16_to_utf8_cautionless_cast(name2, 12);
        has_n2 = true;

        if (n2.size() >= 6)
        {
            n3 = utf16_to_utf8_cautionless_cast(name3, 4);
            has_n3 = true;
        }
    }

    const size_t total = n1.size() + (has_n2 ? n2.size() : 0) + (has_n3 ? n3.size() : 0);
    string full_name(total, '\0');
    char* p = full_name.data();

    memcpy(p, n1.c_str(), n1.size());
    p += n1.size();
    if (has_n2)
    {
        memcpy(p, n2.c_str(), n2.size());
        p += n2.size();
        if (has_n3)
            memcpy(p, n3.c_str(), n3.size());
    }

    return full_name;
}

bool LongDirEntry::is_EOF() const
{
    return order & LAST_LONG_ENTRY;
}

 uint8_t LongDirEntry::get_order() const
 {
    return order & ~LAST_LONG_ENTRY;
 }

 static bool is_power_of_two(unsigned int x)
{
    return x != 0 && (x & (x - 1)) == 0;
}

bool FAT::is_FAT(const fat_BS_t* fat_boot)
{
    // 1. Jump instruction: EB xx 90 (short jump) or E9 xx xx (near jump)
    const unsigned char* jmp = fat_boot->bootjmp;
    if (const bool jmp_ok = (jmp[0] == 0xEB && jmp[2] == 0x90) || (jmp[0] == 0xE9); !jmp_ok)
        return false;

    // 2. bytes_per_sector must be one of the valid sizes
    switch (fat_boot->bytes_per_sector)
    {
        case 512: case 1024: case 2048: case 4096:
            break;
        default:
            return false;
    }

    // 3. sectors_per_cluster must be a nonzero power of two, and the resulting
    //    cluster size shouldn't be absurd (spec caps at 32K bytes/cluster)
    if (!is_power_of_two(fat_boot->sectors_per_cluster))
        return false;
    if ((unsigned)fat_boot->bytes_per_sector * fat_boot->sectors_per_cluster > 32 * 1024)
        return false;

    // 4. reserved_sector_count must be nonzero (FAT12/16 usually 1, FAT32 usually 32)
    if (fat_boot->reserved_sector_count == 0)
        return false;

    // 5. table_count: virtually always 1 or 2
    if (fat_boot->table_count != 1 && fat_boot->table_count != 2)
        return false;

    // 6. media_type must be a recognized value (0xF0 or 0xF8-0xFF)
    if (const unsigned char media = fat_boot->media_type; media != 0xF0 && media < 0xF8)
        return false;

    // 7. exactly one of total_sectors_16 / total_sectors_32 should be set
    const bool has16 = fat_boot->total_sectors_16 != 0;
    const bool has32 = fat_boot->total_sectors_32 != 0;
    if (has16 == has32) // both zero, or both nonzero -> invalid
        return false;

    // 8. table_size: 16-bit field, or fall through to extBS_32 if zero
    //    (table_size_16 == 0 is spec-guaranteed only on FAT32; if it's zero
    //    here we require a nonzero 32-bit table size to accept it)
    uint32_t fat_size;
    if (fat_boot->table_size_16 != 0)
        fat_size = fat_boot->table_size_16;
    else
    {
        const fat_extBS_32* extBS_32 =
            reinterpret_cast<const fat_extBS_32*>(fat_boot->extended_section);
        if (extBS_32->table_size_32 == 0)
            return false;
        fat_size = extBS_32->table_size_32;
    }
    if (fat_size == 0)
        return false;

    // 9. root_entry_count: must be 0 for FAT32, nonzero for FAT12/16, and if
    //    nonzero must pack evenly into sectors
    if (fat_boot->table_size_16 == 0) // FAT32 case
    {
        if (fat_boot->root_entry_count != 0)
            return false;
    }
    else if (fat_boot->root_entry_count == 0)
        return false;

    // 10. boot sector signature 0x55AA at bytes 510-511 of the sector.
    //     fat_boot must point at a buffer at least 512 bytes long.
    const unsigned char* raw = reinterpret_cast<const unsigned char*>(fat_boot);
    if (raw[510] != 0x55 || raw[511] != 0xAA)
        return false;

    return true;
}

FAT_type FAT::get_FAT_type(const fat_BS_t* fat_boot)
{
    auto* extBS_32 = (fat_extBS_32*)&fat_boot->extended_section;
    uint total_sectors = (fat_boot->total_sectors_16 == 0) ? fat_boot->total_sectors_32 : fat_boot->total_sectors_16;
    uint root_dir_sectors =
        ((fat_boot->root_entry_count * 32) + (fat_boot->bytes_per_sector - 1)) / fat_boot->bytes_per_sector;
    uint fat_size = (fat_boot->table_size_16 == 0) ? extBS_32->table_size_32 : fat_boot->table_size_16;
    uint data_sectors =
        total_sectors - (fat_boot->reserved_sector_count + (fat_boot->table_count * fat_size) + root_dir_sectors);
    uint total_clusters = data_sectors / fat_boot->sectors_per_cluster;

    if (fat_boot->bytes_per_sector == 0)
        return ExFAT;
    if (total_clusters < 4085)
        return FAT12;
    if (total_clusters < 65525)
        return FAT16;
    return FAT32;
}

const char** FAT::split_at_slashes(const char* str, uint* num_tokens)
{
    uint num_slashes = 0;
    uint l = strlen(str);
    for (uint i = 0; i < l; ++i)
        if (str[i] == '/')
            num_slashes++;

    if (!num_slashes)
        return nullptr;

    char** res = new char*[num_slashes + 1];

    // Get tokens
    uint tok_id = 0; // Current token ID
    uint beg = 0, end; // Current token start and end index
    for (uint i = 0; i < l; ++i)
    {
        if (str[i] == '/')
        {
            end = i;
            char* token = new char[end - beg + 1];
            token[end - beg] = '\0';
            memcpy(token, str + beg, sizeof(char) * (end - beg));
            beg = i + 1;
            res[tok_id++] = token;
        }
        else
            end++;
    }
    // Handle last token (the one after the last slash)
    res[tok_id] = new char[l - beg + 1];
    memcpy(res[tok_id], str + beg, sizeof(char) * (l - beg));
    res[tok_id][l - beg] = '\0';

    *num_tokens = num_slashes + 1;
    return (const char**)res;
}

Result<uint*> FAT::get_free_clusters(size_t n) const
{
    if (n == 0)
        return make_ok((uint*)calloc(1, sizeof(uint)));

    auto free_cluster_list = new uint[n];
    size_t free_clusters_found = 0;

    // Clusters 0 and 1 are reserved. FAT entries past the last cluster only pad the FAT's last sector.
    // The search starts after the FSInfo hint and wraps around
    fat_fsinfo_t* fsinfo = fsinfo_valid ? (fat_fsinfo_t*)TRY(get_dev_bytes(fsinfo_offset)) : nullptr;
    uint start = 2;
    if (fsinfo && fsinfo->next_free >= 2 && fsinfo->next_free <= total_clusters + 1)
        start = fsinfo->next_free + 1;

    for (uint i = 0; i < total_clusters; i++)
    {
        const uint cluster = 2 + (start - 2 + i) % total_clusters;
        if (TRY(read_FAT_entry(cluster)))
            continue;

        free_cluster_list[free_clusters_found++] = cluster;
        if (free_clusters_found == n)
        {
            if (fsinfo)
            {
                fsinfo->next_free = cluster;
                mark_dev_dirty(fsinfo_offset);
            }
            return make_ok(free_cluster_list);
        }
    }

    delete[] free_cluster_list;
    return MAKE_ERR("Not enough free clusters found, requested %zu, found %zu", n, free_clusters_found);
}

FAT::FAT(BlockDevice* dev, fat_BS_t* bs) : FS(FAT_SECTOR_SIZE, dev),
                                                       bs(*bs),
                                                       extBS_32(*(fat_extBS_32*)this->bs.extended_section),
                                                       total_sectors((bs->total_sectors_16 == 0)
                                                                         ? bs->total_sectors_32
                                                                         : bs->total_sectors_16),
                                                       fat_size((bs->table_size_16 == 0)
                                                                    ? extBS_32.table_size_32
                                                                    : bs->table_size_16),
                                                       root_dir_sectors(((bs->root_entry_count * 32) +
                                                               (bs->bytes_per_sector - 1)) /
                                                           bs->bytes_per_sector),
                                                       first_data_sector(
                                                           bs->hidden_sector_count +
                                                           bs->reserved_sector_count +
                                                           (bs->table_count * fat_size) +
                                                           root_dir_sectors),
                                                       first_fat_sector(bs->hidden_sector_count +
                                                           bs->reserved_sector_count),
                                                       data_sectors(
                                                           total_sectors -
                                                           (bs->reserved_sector_count +
                                                               (bs->table_count * fat_size) +
                                                               root_dir_sectors)),
                                                       total_clusters(data_sectors / bs->sectors_per_cluster),
                                                       buf(new char[FAT_SECTOR_SIZE]),
                                                       entries((DirEntry*)buf),
                                                       dev_inode(dev->get_inode()),
                                                       fsinfo_offset((bs->hidden_sector_count + extBS_32.fat_info) * FAT_SECTOR_SIZE)
{
    if (bs->sectors_per_cluster != 1)
        irrecoverable_error("FAT driver only supports 1 sector per cluster, current value: %d.\n"
                     ". Drive accesses could misbehave.", bs->sectors_per_cluster);

    if (bs->bytes_per_sector != FAT_SECTOR_SIZE)
        irrecoverable_error("FAT driver only supports %d bytes per sector, current value: %d.\n"
                     ". Drive accesses could misbehave.", FAT_SECTOR_SIZE, bs->bytes_per_sector);
}

FAT::~FAT()
{
    delete[] buf;

    fs_list->remove(this);
}

Status FAT::change_active_cluster(uint new_active_cluster, ctx& ctx, void* buffer) const
{
    if (!buffer)
    {
        ctx.buffer_updated = ctx.active_cluster != new_active_cluster;
        ctx.active_cluster = new_active_cluster;
    }
    // If active cluster changed or was updated on disk, read new cluster data
    else if (ctx.active_cluster != new_active_cluster || ctx.buffer_updated)
    {
        ctx.active_cluster = new_active_cluster;
        ctx.active_sector = FIRST_SECTOR_OF_CLUSTER(ctx.active_cluster, bs.sectors_per_cluster, first_data_sector);

        // Read data from drive
        TRY(dev->read_blocks(ctx.active_sector, 1, buffer));

        ctx.buffer_updated = false;
    }

    ctx.table_value = TRY(read_FAT_entry(ctx.active_cluster));
    ctx.dir_entry_id = 0;

    return Status::success();
}

static const char* FAT_type_str(FAT_type type)
{
    switch (type)
    {
        case ExFAT:
            return "ExFAT";
        case FAT12:
            return "FAT12";
        case FAT16:
            return "FAT16";
        case FAT32:
            return "FAT32";
        default:
            return "Unknown";
    }
}

Result<FAT*> FAT::from_block_device(BlockDevice* dev, uint start_lba)
{
    unsigned char buf[FAT_SECTOR_SIZE];

    const auto block_size = dev->get_block_size();
    if (block_size < sizeof(fat_BS_t))
        return make_ok((FAT*)nullptr);

    TRY(dev->read_blocks(start_lba, 1, buf));
    const auto fat_boot = (fat_BS_t*)buf;
    if (!is_FAT(fat_boot))
        return make_ok((FAT*)nullptr);

    if (const auto type = get_FAT_type(fat_boot); type != FAT32)
        return MAKE_ERR("FAT driver only supports FAT32 for now, got %s", FAT_type_str(type));

    if (block_size != FAT_SECTOR_SIZE)
        return MAKE_ERR("FAT driver only supports device with a block size of %u bytes for now, got %u", FAT_SECTOR_SIZE, block_size);

    // Every FAT copy must be reachable through the device inode
    const auto ext_boot = (const fat_extBS_32_t*)fat_boot->extended_section;
    const uint fat_size = fat_boot->table_size_16 == 0 ? ext_boot->table_size_32 : fat_boot->table_size_16;
    const uint64_t fats_end = ((uint64_t)fat_boot->hidden_sector_count + fat_boot->reserved_sector_count +
                               (uint64_t)fat_boot->table_count * fat_size) * FAT_SECTOR_SIZE;
    if (const uint reachable = dev->get_inode()->size; fats_end > reachable)
        return MAKE_ERR("FAT ends at byte %llu of the device, past the %u bytes reachable through its inode", fats_end,
                        reachable);

    // Copy header in owned memory instead of relying on the current content of buf, which will be modified during
    // driver execution
    const auto owned_fat_boot = new fat_BS_t;
    memcpy(owned_fat_boot, fat_boot, sizeof(fat_BS_t));

    const auto fat = new FAT(dev, owned_fat_boot);
    if (const Status status = fat->load_fsinfo(); !status.is_ok())
    {
        delete fat;
        return status;
    }
    return make_ok(fat);
}

void FAT::shutdown()
{
    if (drives) // May be nullptr if initialization did not complete
    {
        for (const auto drive : *drives)
            delete drive;
    }
    delete drives;
}

Status FAT::load_file_to_buf(void* buf, Inode* inode, uint offset, uint length, uint& loaded_bytes)
{

    const FAT_Inode* fat_inode = finode(inode);

    ctx ctx{};
    loaded_bytes = 0;
    if (offset + length > fat_inode->size)
        return Status::failure("Offset + length exceeds file size");

    // Set cursor in file
    TRY(change_active_cluster(fat_inode->first_cluster, ctx, nullptr));

    // Skip clusters until we reach the offset
    const uint N_OFFSET_CLUSTERS = offset / FAT_SECTOR_SIZE;
    TRY(advance_in_cluster_chain(N_OFFSET_CLUSTERS, ctx, nullptr));

    const uint CLUSTER_OFFSET = offset - N_OFFSET_CLUSTERS * FAT_SECTOR_SIZE;
    if (CLUSTER_OFFSET != 0 || length < FAT_SECTOR_SIZE)
    {
        // Offset isn't sector-aligned (or we need less than a full sector): load the sector and
        // copy only the meaningful data to buf
        const auto n = min(length, FAT_SECTOR_SIZE - CLUSTER_OFFSET);
        TRY(read_from_active_sector(ctx, buf, CLUSTER_OFFSET, n));
        loaded_bytes = n;

        // If there's still bytes to be read, advance to next sector
        if (loaded_bytes < length)
            TRY(advance_in_cluster_chain(1, ctx, nullptr));
    }

    // Load file. Load by groups of contiguous entire clusters
    while (loaded_bytes + FAT_SECTOR_SIZE <= length)
    {
        const uint start_cluster = ctx.active_cluster;
        uint n_clusters = 1;

        // Walk the chain as long as we need more sectors and as long as they are contiguous
        while (loaded_bytes + (n_clusters + 1) * FAT_SECTOR_SIZE <= length &&
               ctx.table_value == start_cluster + n_clusters)
        {
            TRY(advance_in_cluster_chain(1, ctx, nullptr));
            n_clusters++;
        }

        const uint start_sector = FIRST_SECTOR_OF_CLUSTER(start_cluster, bs.sectors_per_cluster, first_data_sector);
        TRY(dev->read_blocks(start_sector, n_clusters, (char*)buf + loaded_bytes));
        loaded_bytes += n_clusters * FAT_SECTOR_SIZE;

        // Advance the cursor
        if (loaded_bytes < length)
            TRY(advance_in_cluster_chain(1, ctx, nullptr));
    }

    // Handle last bytes
    if (const uint rem = length - loaded_bytes; rem > 0)
    {
        TRY(read_from_active_sector(ctx, (char*)buf + loaded_bytes, 0, rem));
        loaded_bytes += rem;
    }

    return Status::success();
}

Result<uint> FAT::get_child_dir_entry_id(const SharedPointer<Dentry>& parent_dentry, const PathView::Component& name,
                                         ctx& ctx)
{
    // A component never contains '/', only an empty one can't match anything
    if (!name.ptr || name.len == 0)
        return make_ok(ENTRY_NOT_FOUND);

    const FAT_Inode* fat_parent_inode = finode(parent_dentry->inode.get());

    uint parent_cluster = fat_parent_inode->first_cluster;
    uint curr_cluster = parent_cluster;

    char lfn[LFN_MAX_TOTAL_LEN + 1];
    lfn[0] = '\0';
    bool prev_is_lfn = false;

    // Skip used dir entries, aka files/folders inside wd
    do
    {
        // ~= cd wd
        TRY(change_active_cluster(curr_cluster, ctx, this->buf));

        while (ctx.dir_entry_id * sizeof(DirEntry) < FAT_SECTOR_SIZE && !entries[ctx.dir_entry_id].is_free())
        {
            if (entries[ctx.dir_entry_id].is_LFN())
            {
                // Get substring of name
                const auto ldr = (LongDirEntry*)&entries[ctx.dir_entry_id];
                const string ldr_name = ldr->get_uglily_converted_utf8_name();

                // Copy substring of name to its location
                const size_t offset = (ldr->get_order() - 1) * LFN_MAX_LEN;
                memcpy(lfn + offset, ldr_name.c_str(), ldr_name.size());
                if (ldr->is_EOF()) // Add null terminator if needed
                    lfn[offset + ldr_name.size()] = '\0';
                prev_is_lfn = true;
            }
            else
            {
                if ((prev_is_lfn && name == lfn) || name == entries[ctx.dir_entry_id].get_name())
                    return make_ok( ctx.dir_entry_id);
                prev_is_lfn = false;
            }

            ctx.dir_entry_id++;
        }
        curr_cluster = ctx.table_value;
    } while (curr_cluster < CLUSTER_MIN_EOC);

    return make_ok(ENTRY_NOT_FOUND);
}

SharedPointer<Dentry> FAT::get_child_dentry(SharedPointer<Dentry>& parent_dentry, const PathView::Component& name)
{
    ctx ctx{};
    const uint entry_id = get_child_dir_entry_id(parent_dentry, name, ctx).expect();
    if (entry_id == ENTRY_NOT_FOUND)
        return nullptr;
    // get_child_dir_entry_id returns with the cluster holding the entry still active
    return dir_entry_to_dentry(entries[entry_id], parent_dentry, name, ctx.active_cluster, entry_id).expect();
}

Result<SharedPointer<Dentry>> FAT::dir_entry_to_dentry(const DirEntry& dir_entry,
                                                       const SharedPointer<Dentry>& parent_dentry,
                                                       const PathView::Component& name, uint dir_entry_cluster,
                                                       uint dir_entry_index)
{
    Inode::Type inode_type = dir_entry.attrs & DIRECTORY ? Inode::Dir : Inode::File;

    // Count blocks
    blkcnt_t blocks;
    if (inode_type == Inode::File)
        blocks = (blkcnt_t)(dir_entry.file_size + 512 - 1) / 512; // 512 is the man page value, not ATA_SECTOR_SIZE
    else
    {
        blocks = 0;
        uint curr_cluster = dir_entry.first_cluster_addr();
        ctx ctx{};

        // Count blocks until we reach the end of the cluster chain
        do
        {
            TRY(change_active_cluster(curr_cluster, ctx, nullptr));
            curr_cluster = ctx.table_value;
            blocks++;
        } while (curr_cluster < CLUSTER_MIN_EOC);
    }
    auto inode = new FAT_Inode(superblock, dir_entry.file_size, inode_type, dir_entry.first_cluster_addr(), 1, 0, 0, 0,
                               blocks, 0, 0, 0, dir_entry.first_cluster_addr(), dir_entry_cluster, dir_entry_index);

    return make_ok<SharedPointer<Dentry>>(new Dentry(SharedPointer<Inode>(inode), parent_dentry, name));
}

uint FAT::FAT_entry_offset(uint cluster_id, uint table) const
{
    return (first_fat_sector + table * fat_size) * FAT_SECTOR_SIZE + cluster_id * sizeof(uint32_t);
}

Result<void*> FAT::get_dev_bytes(uint offset) const
{
    const Memory::cached_page* cached_page = TRY(dev_inode->get_cached_page(ADDR_PAGE(offset), true));
    return make_ok((void*)(PAGE_ADDR(cached_page->kernel_pte) + ADDR_PAGE_OFF(offset)));
}

void FAT::mark_dev_dirty(uint offset) const
{
    dev_inode->cached_pages.set_mark(ADDR_PAGE(offset), Inode::CacheMark::DIRTY);
    if (!Memory::dirty_inodes.contains(dev_inode))
        Memory::dirty_inodes.add(dev_inode);
}

Result<uint32_t*> FAT::get_FAT_entry(uint cluster_id, uint table) const
{
    return make_ok((uint32_t*)TRY(get_dev_bytes(FAT_entry_offset(cluster_id, table))));
}

Status FAT::load_fsinfo()
{
    // 0 and 0xFFFF mean there is no FSInfo sector. It lies in the reserved area
    if (extBS_32.fat_info == 0 || extBS_32.fat_info >= bs.reserved_sector_count)
        return Status::success();

    const auto fsinfo = (const fat_fsinfo_t*)TRY(get_dev_bytes(fsinfo_offset));
    if (fsinfo->lead_sig != FSINFO_LEAD_SIG || fsinfo->struct_sig != FSINFO_STRUCT_SIG ||
        fsinfo->trail_sig != FSINFO_TRAIL_SIG)
        return Status::success();

    fsinfo_valid = true;
    free_count_known = fsinfo->free_count != FSINFO_UNKNOWN && fsinfo->free_count <= total_clusters;
    return Status::success();
}

Status FAT::update_fat_entry(ctx& ctx, uint cluster_id, uint32_t entry_new_value) const
{
    entry_new_value &= FAT32_ENTRY_MASK;
    const uint32_t old_value = TRY(read_FAT_entry(cluster_id));

    // Every copy of the FAT is updated
    for (uint table = 0; table < bs.table_count; table++)
    {
        uint32_t* entry = TRY(get_FAT_entry(cluster_id, table));
        *entry = (*entry & ~FAT32_ENTRY_MASK) | entry_new_value;
        mark_dev_dirty(FAT_entry_offset(cluster_id, table));
    }

    // Cluster allocated or freed
    if (free_count_known && (old_value == 0) != (entry_new_value == 0))
    {
        auto fsinfo = (fat_fsinfo_t*)TRY(get_dev_bytes(fsinfo_offset));
        fsinfo->free_count += entry_new_value == 0 ? 1 : -1;
        mark_dev_dirty(fsinfo_offset);
    }

    if (ctx.active_cluster == cluster_id)
        ctx.table_value = entry_new_value;
    return Status::success();
}

Status FAT::write_data_sectors(uint numsects, uint lba, const void* buffer, ctx& ctx) const
{
    TRY(dev->write_blocks(lba, numsects, buffer));

    // If buffer is this->buf, then we already have the new data in memory. Otherwise, on a call to
    // change_active_cluster with new_cluster being equal to ctx.current_cluster, we will read the new data from disk,
    // which we indicate here
    ctx.buffer_updated = buffer != this->buf;

    return Status::success();
}

Status FAT::advance_in_cluster_chain(uint n_clusters, ctx& ctx, void* buffer) const
{
    for (uint i = 0; i < n_clusters; i ++)
    {
        if (ctx.table_value >= CLUSTER_MIN_EOC)
            return Status::failure("cannot advance in cluster chain, EOC reached");
        TRY(change_active_cluster(ctx.table_value, ctx, buffer));
    }

    return Status::success();
}

Status FAT::update_active_sector(ctx& ctx, const void* buffer, uint offset, uint length) const
{

    if (offset + length > ATA_SECTOR_SIZE)
        return Status::failure("cannot update sector with %u bytes at offset %u, as sector size is %u", length, offset, ATA_SECTOR_SIZE);

    TRY(change_active_cluster(ctx.active_cluster, ctx, this->buf)); // Load active sector
    memcpy(this->buf + offset, buffer, length);
    TRY(write_data_sectors(1, ctx.active_sector, this->buf, ctx));

    return Status::success();
}

Status FAT::read_from_active_sector(ctx& ctx, void* buffer, uint offset, uint length) const
{
    if (offset + length > ATA_SECTOR_SIZE)
        return Status::failure("cannot read %u bytes from active sector at offset %u as sector size is %u", length, offset, ATA_SECTOR_SIZE);

    TRY(change_active_cluster(ctx.active_cluster, ctx, this->buf));
    memcpy(buffer, this->buf + offset, length);

    return Status::success();
}

Result<uint32_t> FAT::read_FAT_entry(uint cluster_id) const
{
    return make_ok(*TRY(get_FAT_entry(cluster_id, 0)) & FAT32_ENTRY_MASK);
}

/**
 * Rejects names that cannot be stored as an 8.3 short name (no LFN writing support yet), for files and directories:
 * - a base name longer than 8 chars, or an extension longer than 3 chars (DirEntry::DirEntry panics on those)
 * - more than one dot, a leading dot, or an empty extension (trailing dot)
 * Lowercase names are accepted with a warning: BrebOS reads them back fine, but they violate the FAT spec, so other
 * systems (Linux, Windows, fsck.fat) may show them wrongly or flag them.
 */
static Status check_short_name(const PathView::Component& name)
{
    const size_t len = name.len;
    // Don't print the name: it may be up to NAME_MAX_LEN chars, which would overflow Status message buffer
    if (len == 0 || len > SHORT_NAME_MAX_LEN)
        return Status::failure("names longer than %u chars (8.3) require LFN support, which is not implemented (got %u)",
                               static_cast<unsigned>(SHORT_NAME_MAX_LEN), static_cast<unsigned>(len));

    // Null terminated copy for printing (kernel printf ignores %.*s precision) and strchr
    char cname[SHORT_NAME_MAX_LEN + 1];
    memcpy(cname, name.ptr, len);
    cname[len] = '\0';

    const char* dot = strchr(cname, '.');
    if (!dot)
    {
        if (len > 8)
            return Status::failure("'%s': names without extension longer than 8 chars require LFN support", cname);
    }
    else
    {
        if (dot == cname || strchr(dot + 1, '.'))
            return Status::failure("'%s': names with a leading dot or several dots require LFN support", cname);
        if (dot - cname > 8)
            return Status::failure("'%s': base names longer than 8 chars require LFN support", cname);
        const size_t ext_len = len - (dot + 1 - cname);
        if (ext_len == 0)
            return Status::failure("'%s': names ending with a dot are not supported", cname);
        if (ext_len > 3)
            return Status::failure("'%s': extensions longer than 3 chars require LFN support", cname);
    }

    for (const char* c = cname; *c; c++)
    {
        if (*c >= 'a' && *c <= 'z')
        {
            printf_warn("'%s': lowercase 8.3 names violate the FAT spec (LFN writing not implemented), the entry may "
                        "not be read correctly outside of BrebOS", cname);
            break;
        }
    }

    return Status::success();
}

/**
 * FAT short names are case insensitive
 * @param lowercase_name name as returned by DirEntry::get_name(), which lowercases it
 * @param name name as passed to FAT::get_child_dentry, FAT::touch or FAT::mkdir
 */
static bool same_short_name(const string& lowercase_name, const PathView::Component& name)
{
    if (lowercase_name.size() != name.len)
        return false;

    for (size_t i = 0; i < name.len; i++)
    {
        char c = name.ptr[i];
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        if (c != lowercase_name.data()[i])
            return false;
    }

    return true;
}

Result<SharedPointer<Dentry>> FAT::touch(SharedPointer<Dentry>& parent_dentry, const PathView::Component& entry_name)
{
    TRY(check_short_name(entry_name));

    const FAT_Inode* fat_parent_inode = finode(parent_dentry->inode.get());

    ctx ctx{};

    uint curr_cluster = fat_parent_inode->first_cluster;
    bool found_free = false;
    do
    {
        TRY(change_active_cluster(curr_cluster, ctx, this->buf));

        for (; ctx.dir_entry_id * sizeof(DirEntry) < FAT_SECTOR_SIZE; ctx.dir_entry_id++)
        {
            const DirEntry& entry = entries[ctx.dir_entry_id];
            if (entry.is_free())
            {
                found_free = true;
                break;
            }
            if (entry.is_LFN() || entry.is_unused())
                continue;

            if (same_short_name(entry.get_name(), entry_name))
            {
                // check_short_name ensured entry_name is at most SHORT_NAME_MAX_LEN chars
                char cname[SHORT_NAME_MAX_LEN + 1];
                memcpy(cname, entry_name.ptr, entry_name.len);
                cname[entry_name.len] = '\0';
                return MAKE_ERR("'%s' already exists", cname);
            }
        }

        if (found_free)
            break;
        curr_cluster = ctx.table_value;
    } while (curr_cluster < CLUSTER_MIN_EOC);

    // No free entry in wd clusters
    if (!found_free)
        return MAKE_ERR("Working directory cluster is full, cluster chain extension implementation is needed");

    // Write file entry
    new (&entries[ctx.dir_entry_id]) DirEntry(entry_name, 0, 0, 0);
    TRY(write_data_sectors(1, ctx.active_sector, buf, ctx));

    return dir_entry_to_dentry(entries[ctx.dir_entry_id], parent_dentry, entry_name, ctx.active_cluster, ctx.dir_entry_id);
}

Result<SharedPointer<Dentry>> FAT::mkdir(SharedPointer<Dentry>& parent_dentry, const PathView::Component& entry_name)
{
    TRY(check_short_name(entry_name));

    const FAT_Inode* fat_parent_inode = finode(parent_dentry->inode.get());

    const uint parent_cluster = fat_parent_inode->first_cluster;
    ctx ctx{};

    // ~= cd wd
    TRY(change_active_cluster(parent_cluster, ctx, nullptr));

    while (ctx.table_value < CLUSTER_MIN_EOC)
        TRY(advance_in_cluster_chain(1, ctx, nullptr));

    TRY(change_active_cluster(ctx.active_cluster, ctx, this->buf)); // Reach last cluster, load its data

    // Skip used dir entries, aka files/folders inside wd
    while (ctx.dir_entry_id * sizeof(DirEntry) < FAT_SECTOR_SIZE && !entries[ctx.dir_entry_id].is_free())
        ctx.dir_entry_id++;

    // No free entry in wd cluster
    if (ctx.dir_entry_id * sizeof(DirEntry) == bs.bytes_per_sector * bs.sectors_per_cluster)
        return MAKE_ERR("Working directory cluster is full, cluster chain extension implementation is needed");

    auto free_clusters_list = TRY(get_free_clusters(1));
    if (free_clusters_list == nullptr)
        return MAKE_ERR("No free cluster found");
    uint dir_content_cluster = free_clusters_list[0];
    delete[] free_clusters_list;

    // Write new entry
    new (&entries[ctx.dir_entry_id]) DirEntry(entry_name, DIRECTORY, dir_content_cluster, 0);
    DirEntry new_entry = entries[ctx.dir_entry_id];
    TRY(write_data_sectors(1, ctx.active_sector, buf, ctx));

    // Save the new entry's location before ctx moves to the new directory's cluster
    const uint new_entry_cluster = ctx.active_cluster;
    const uint new_entry_index = ctx.dir_entry_id;

    // ~= cd new directory
    TRY(change_active_cluster(dir_content_cluster, ctx, this->buf));

    uint dir_content_sector = ctx.active_sector;

    // Indicate that dir content cluster is the end of the cluster chain it belongs to
    TRY(update_fat_entry(ctx, ctx.active_cluster, CLUSTER_EOC));

    // Clear any leftover data
    memset(entries, 0, ATA_SECTOR_SIZE);

    // Create dot and dot dot entries
    new (&entries[0]) DirEntry(".", DIRECTORY, dir_content_cluster, 0);
    new (&entries[1]) DirEntry ("..", DIRECTORY, parent_cluster == extBS_32.root_cluster ? 0 : parent_cluster, 0);

    // Write them to disk
    TRY(write_data_sectors(1, dir_content_sector, buf, ctx));

    return dir_entry_to_dentry(new_entry, parent_dentry, entry_name, new_entry_cluster, new_entry_index);
}

bool FAT::drive_present(uint drive_id)
{
    return drives->get(drive_id);
}

SharedPointer<Inode> FAT::get_root_node()
{
    if (!root_node)
        // Root directory has no directory entry: dir_entry_cluster = 0
        root_node = SharedPointer<Inode>(new FAT_Inode(superblock, 0, Inode::Dir, 0, 1, 0, 0, 1, 0, 0, 0, 0, extBS_32.root_cluster, 0, 0));
    return root_node;
}

Status FAT::write_buf_to_file(Inode* inode, const void* buf, uint length, uint offset)
{
    const FAT_Inode* fat_inode = finode(inode);
    if (fat_inode->type != Inode::File)
        return Status::failure("Trying to write data on something which is not a file");
    // Resize file if necessary
    const auto min_size = offset + length;
    if (inode->size < min_size)
        TRY(resize(inode, min_size));
    if (length == 0)
        return Status::success();

    ctx ctx{};

    // Set cursor to first cluster of the file. resize() above keeps first_cluster up to date
    TRY(change_active_cluster(fat_inode->first_cluster, ctx, nullptr));
    size_t wrote_bytes = 0;

    // Skip whole clusters in offset
    const uint N_OFFSET_CLUSTERS = offset / FAT_SECTOR_SIZE;
    TRY(advance_in_cluster_chain(N_OFFSET_CLUSTERS, ctx, nullptr));

    const uint cluster_offset = offset - N_OFFSET_CLUSTERS * FAT_SECTOR_SIZE;
    if (cluster_offset || length < FAT_SECTOR_SIZE)
    {
        // Offset isn't sector-aligned (or we need less than a full sector): load the sector and
        // copy only the meaningful data to buf
        const uint n = min(length, FAT_SECTOR_SIZE - cluster_offset);
        TRY(update_active_sector(ctx, buf, cluster_offset, n));
        wrote_bytes += n;

        // If there's still some data to be written, set cursor to next sector
        if (wrote_bytes < length)
            TRY(advance_in_cluster_chain(1, ctx, nullptr));
    }

    // Write by groups of contiguous entire clusters
    while (wrote_bytes + FAT_SECTOR_SIZE <= length)
    {
        const uint start_cluster = ctx.active_cluster;
        uint n_clusters = 1;

        // Walk the chain as long as we need more sectors and as long as they are contiguous
        while (wrote_bytes + (n_clusters + 1) * FAT_SECTOR_SIZE <= length &&
               ctx.table_value == start_cluster + n_clusters)
        {
            TRY(advance_in_cluster_chain(1, ctx, nullptr));
            n_clusters++;
        }

        const uint start_sector = FIRST_SECTOR_OF_CLUSTER(start_cluster, bs.sectors_per_cluster, first_data_sector);
        TRY(write_data_sectors(n_clusters, start_sector, (char*)buf + wrote_bytes, ctx));
        wrote_bytes += n_clusters * FAT_SECTOR_SIZE;

        // Advance the cursor
        if (wrote_bytes < length)
            TRY(advance_in_cluster_chain(1, ctx, nullptr));
    }

    // Handle last bytes
    if (const uint rem = length - wrote_bytes; rem > 0)
    {
        TRY(update_active_sector(ctx, (char*)buf + wrote_bytes, 0, rem));
        wrote_bytes += rem;
    }

    return Status::success();
}

Status FAT::resize(Inode* inode, uint new_size)
{
    FAT_Inode* fat_inode = finode(inode);

    // Load the cluster holding the file's directory entry
    ctx ctx{};
    TRY(change_active_cluster(fat_inode->dir_entry_cluster, ctx, this->buf));
    const uint entry_id = fat_inode->dir_entry_index;

    uint current_file_size = fat_inode->size;
    uint curr_num_data_sectors = (current_file_size + FAT_SECTOR_SIZE - 1) / FAT_SECTOR_SIZE;
    uint new_num_data_sectors = (new_size + FAT_SECTOR_SIZE - 1) / FAT_SECTOR_SIZE;

    // Update file size on disk
    entries[entry_id].file_size = new_size;

    if (new_num_data_sectors < curr_num_data_sectors)
    {
        uint curr_sector = entries[entry_id].first_cluster_addr();

        // If new size is 0, there's no need for any cluster, so we must unset the beginning of the cluster chain
        if (new_size == 0)
        {
            entries[entry_id].first_cluster_high = 0;
            entries[entry_id].first_cluster_low = 0;
            fat_inode->first_cluster = 0;
        }
        // Persist disk file size metadata modification (and cluster beginning change if one has been made)
        TRY(write_data_sectors(1, ctx.active_sector, this->buf, ctx));

        // Shorten cluster chain
        // 1 - Set EOC
        uint next_cluster = curr_sector;
        if (new_num_data_sectors > 0)
        {
            TRY(change_active_cluster(curr_sector, ctx, this->buf));
            TRY(advance_in_cluster_chain(new_num_data_sectors - 1, ctx, this->buf));
            next_cluster = ctx.table_value;
            TRY(update_fat_entry(ctx, ctx.active_cluster, CLUSTER_EOC));
        }
        // 2 - Clear the rest of the chain
        for (uint i = new_num_data_sectors; i < curr_num_data_sectors; i++)
        {
            TRY(change_active_cluster(next_cluster, ctx, this->buf));
            next_cluster = ctx.table_value;
            TRY(update_fat_entry(ctx, ctx.active_cluster, 0));
        }
    }
    else if (new_num_data_sectors > curr_num_data_sectors)
    {
#define RESIZE_BIGGER_ERR_RET_FALSE(errmsg) {delete free_cluster_list; return Status::failure(errmsg);}

        // multiple sectors per cluster absolutely not accounted for
        // Get free clusters
        const uint num_added_clusters = new_num_data_sectors - curr_num_data_sectors;
        auto free_cluster_list = TRY(get_free_clusters(num_added_clusters));
        if (free_cluster_list == nullptr)
            RESIZE_BIGGER_ERR_RET_FALSE("Not enough free clusters")

        // Index of the first new cluster to be added in the chain. It is most of the time 0, except for when
        // cluster chain's beginning is set, in which case its registration in the chain is taken care of manually,
        // as it is considered to be already part of the chain.
        uint clusters_to_be_registered_start_idx = 0;

        // If file was empty, indicate chain's first sector
        if (curr_num_data_sectors == 0)
        {
            entries[entry_id].first_cluster_high = free_cluster_list[0] >> 16;
            entries[entry_id].first_cluster_low = free_cluster_list[0] & 0xFFFF;
            fat_inode->first_cluster = free_cluster_list[0];
            clusters_to_be_registered_start_idx = 1;
        }
        // Persist disk file size metadata modification (and cluster chain's first sector change if it's the case)
        TRY(write_data_sectors(1, ctx.active_sector, this->buf, ctx));

        // Lengthen cluster chain with free_cluster_list
        // 1 - Skip current cluster chain
        uint curr_sector = entries[entry_id].first_cluster_addr();
        if (curr_num_data_sectors > 0)
        {
            for (uint i = 0; i < curr_num_data_sectors - 1; i++)
            {
                TRY(change_active_cluster(curr_sector, ctx, this->buf));
                curr_sector = ctx.table_value;
            }
        }
        // 2 - Add new chain entries
        for (uint i = clusters_to_be_registered_start_idx; i < num_added_clusters; i++)
        {
            TRY(change_active_cluster(curr_sector, ctx, this->buf));
            TRY(update_fat_entry(ctx, ctx.active_cluster, free_cluster_list[i])); // Write new FAT // Update FAT on disk
            curr_sector = free_cluster_list[i];
        }
        // 3- Indicate EOC
        TRY(change_active_cluster(curr_sector, ctx, this->buf));
        TRY(update_fat_entry(ctx, ctx.active_cluster, CLUSTER_EOC)); // Write new FAT // Update FAT on disk

        delete[] free_cluster_list;
    }
    else
    {
        // Persist disk file size metadata modification
        TRY(write_data_sectors(1, ctx.active_sector, this->buf, ctx));
    }

    inode->size = new_size; // Update inode size
    return Status::success();
}

Status FAT::getdents(Inode* inode, void* buffer, size_t max_size, size_t* bytes_read,
                     uint& fd_off)

{
    const FAT_Inode* fat_inode = finode(inode);
    uint parent_cluster = fat_inode->first_cluster;
    ctx ctx{};
    *bytes_read = 0;
    auto remaining_bytes = [&]() {return max_size - *bytes_read;};
    char* buf = (char*)buffer;

    char lfn[LFN_MAX_TOTAL_LEN + 1];
    lfn[0] = '\0';
    bool prev_is_lfn = false;

    uint curr_cluster = parent_cluster;
    off_t off = 0;
    do
    {
        // ~= cd wd
        TRY(change_active_cluster(curr_cluster, ctx, this->buf));

        while (ctx.dir_entry_id * sizeof(DirEntry) < FAT_SECTOR_SIZE && !entries[ctx.dir_entry_id].is_free())
        {
            if (off >= fd_off)
            {
                if (const auto entry = entries + ctx.dir_entry_id; entry->is_LFN())
                {
                    const auto ldr = (LongDirEntry*)entry;
                    const string ldr_name = ldr->get_uglily_converted_utf8_name();
                    const size_t offset = (ldr->get_order() - 1) * LFN_MAX_LEN;
                    memcpy(lfn + offset, ldr_name.c_str(), ldr_name.size());
                    if (ldr->is_EOF())
                        lfn[offset + ldr_name.size()] = '\0';
                    prev_is_lfn = true;
                }
                else
                {
                    string entry_name = prev_is_lfn ? lfn : entry->get_name();
                    const auto dirent_size = ALIGN_UP(offsetof(struct dirent, d_name) + entry_name.size() + 1, sizeof(struct dirent));
                    if (remaining_bytes() < dirent_size)
                        return Status::success(); // No more room available in buffer, exit
                    if (entry_name.size() > __MLIBC_NAME_MAX)
                        irrecoverable_error("%s: file name '%s' is too long to be supported by mlibc", __PRETTY_FUNCTION__, entry_name.c_str());
                    dirent* dirent = (struct dirent*)buf;
                    dirent->d_ino = entry->get_inode();
                    dirent->d_off = off;
                    dirent->d_reclen = dirent_size;
                    dirent->d_type = entry->is_directory() ? DT_DIR : DT_REG;
                    strcpy(dirent->d_name, entry_name.c_str());
                    *bytes_read += dirent_size;
                    buf += dirent_size;
                    prev_is_lfn = false;
                }
                fd_off++;
            }

            off++;
            ctx.dir_entry_id++;
        }
        curr_cluster = ctx.table_value;
    } while (curr_cluster < CLUSTER_MIN_EOC);

    return Status::success();
}

inline bool DirEntry::is_directory() const
{
    return attrs & DIRECTORY;
}

inline uint32_t DirEntry::first_cluster_addr() const
{
    return first_cluster_high << 16 | first_cluster_low;
}

char* DirEntry::get_extension() const
{
    char* extension = (char*)calloc(4, 1);
    uint dot_pos = 0;
    const string file_name = get_name();
    const auto file_name_len = file_name.size();
    while (dot_pos < file_name_len && file_name[dot_pos] != '.')
        dot_pos++;
    if (file_name_len != dot_pos) // If file has an extension
        memcpy(extension, file_name.c_str() + dot_pos + 1, file_name_len - dot_pos - 1);

    return extension;
}

uint32_t DirEntry::get_inode() const
{
    return first_cluster_addr();
}

inline bool DirEntry::is_free() const
{
    return !name[0];
}

inline bool DirEntry::is_unused() const
{
    return (unsigned char)name[0] == 0xE5;
}

inline bool DirEntry::is_LFN() const
{
    return attrs & LFN;
}

DirEntry::DirEntry(const char* name, uint8_t attrs, uint32_t first_cluster_addr, uint32_t fileSize,
                   uint8_t creationTimeTenth, int16_t creationTime, int16_t creationDate, int16_t lastAccessDate,
                   uint16_t writeTime, uint16_t writeDate) :
    DirEntry(PathView::Component{name, name ? strlen(name) : 0}, attrs, first_cluster_addr, fileSize,
             creationTimeTenth, creationTime, creationDate, lastAccessDate, writeTime, writeDate)
{
}

DirEntry::DirEntry(const PathView::Component& name, uint8_t attrs, uint32_t first_cluster_addr, uint32_t fileSize,
                   uint8_t creationTimeTenth, int16_t creationTime, int16_t creationDate, int16_t lastAccessDate,
                   uint16_t writeTime, uint16_t writeDate) : attrs(attrs),
                                                             creation_time_tenth(creationTimeTenth),
                                                             creation_time(creationTime),
                                                             creation_date(creationDate),
                                                             last_access_date(lastAccessDate),
                                                             first_cluster_high((first_cluster_addr >> 16) & 0xFFFF),
                                                             write_time(writeTime),
                                                             write_date(writeDate),
                                                             first_cluster_low(first_cluster_addr & 0xFFFF),
                                                             file_size(fileSize)
{
    // Whole 8.3 field is space padded, no null terminator anywhere
    memset(this->name, NAME_PADDING_BYTE, DIR_ENTRY_NAME_LEN);
    if (!name.ptr || name.len == 0) // Dummy entry
        return;

    // "." and ".." are stored verbatim (their dots aren't extension separators)
    if (name == "." || name == "..")
    {
        memcpy(this->name, name.ptr, name.len);
        return;
    }

    // Split on the last dot, for files and directories alike: base goes in name[0..8), extension left aligned in
    // name[8..11) (where get_name reads it)
    size_t dot = name.len;
    while (dot > 0 && name.ptr[dot - 1] != '.')
        --dot;

    const size_t base_len = dot == 0 ? name.len : dot - 1;
    const size_t ext_len = dot == 0 ? 0 : name.len - dot;
    if (base_len > 8 || ext_len > 3)
        irrecoverable_error("%s: name of %u chars does not fit 8.3 (base %u, extension %u), requires LFN support",
                            __func__, static_cast<unsigned>(name.len), static_cast<unsigned>(base_len),
                            static_cast<unsigned>(ext_len));

    memcpy(this->name, name.ptr, base_len);
    memcpy(this->name + 8, name.ptr + dot, ext_len);
}

string DirEntry::get_name() const
{
    int base_len = 0;
    while (base_len < 8 && name[base_len] != NAME_PADDING_BYTE)
        ++base_len;

    // If entry has an extension (files and directories alike), add .
    const bool has_dot = name[8] != NAME_PADDING_BYTE;

    int ext_len = 0;
    while (ext_len < 3 && name[8 + ext_len] != NAME_PADDING_BYTE)
        ++ext_len;

    string n(base_len + (has_dot ? 1 : 0) + ext_len, '\0');
    char* p = n.data();
    memcpy(p, name, base_len);
    p += base_len;
    if (has_dot)
        *p++ = '.';
    memcpy(p, name + 8, ext_len);

    // Convert names to lowercase
    for (size_t j = 0; j < n.size(); ++j)
    {
        if (n[j] >= 'A' && n[j] <= 'Z')
            n[j] -= 'A' - 'a';
    }

    return n;
}
