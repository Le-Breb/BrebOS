#include "FAT.h"
#include <kstddef.h>
#include "ATA.h"
#include <kstring.h>
#include "dentry.h"
#include "InodeCache.h"
#include "../core/fb.h"
#include "../core/memory/memory.h"
#include "../utils/comparison.h"
#include "../utils/string.h"
#include <dirent.h>

#include "BlockDevice.h"
#include "Disk.h"
#include "USB/xHCI.h"

#define ALIGN_UP(x, align) (((x) + (align) - 1) & ~((align) - 1))

#define upper_pathview_component(pathview_component)                                   \
    string pathview_component##_string_upper(entry_name.len, '\0');               \
    for (size_t i = 0; i < entry_name.len; ++i)                                        \
    {                                                                                  \
        const char c = entry_name.ptr[i];                                              \
        pathview_component##_string_upper[i] = (c >= 'a' && c <= 'z') ? c - 'a' + 'A' : c; \
    }                                                                                  \
    const PathView::Component pathview_component##_upper(                              \
        pathview_component##_string_upper.c_str(), entry_name.len)

// Every inode a FAT instance handles has been created by it, so downcasting is safe
static FAT_Inode* finode(Inode* inode)
{
    return static_cast<FAT_Inode*>(inode);
}

Result<uint> RawIO::get_table_value() const
{
   return fat_table.next_cluster_in_chain(active_cluster);
}

Status RawIO::load_sector_at_active_cluster(void* buffer) const
{
    // Read data from drive
    TRY(dev->read_blocks(active_sector, 1, buffer));
    return Status::success();
}

Status RawIO::read_from_active_sector(uint offset, uint length, void* buffer) const
{
    if (offset + length > ATA_SECTOR_SIZE)
        return Status::failure("cannot read %u bytes from active sector at offset %u as sector size is %u", length, offset, ATA_SECTOR_SIZE);

    if (length == ATA_SECTOR_SIZE)
        return load_sector_at_active_cluster(buffer);

    char buf[ATA_SECTOR_SIZE];
    TRY(load_sector_at_active_cluster(buf));
    memcpy(buffer, buf + offset, length);

    return Status::success();
}

Status RawIO::update_active_sector(uint offset, uint length, const void* buffer) const
{
    if (offset + length > ATA_SECTOR_SIZE)
        return Status::failure("cannot update sector with %u bytes at offset %u, as sector size is %u", length, offset, ATA_SECTOR_SIZE);

    if (length == ATA_SECTOR_SIZE)
        return write_data_sectors(1, buffer);

    char buf[ATA_SECTOR_SIZE];
    TRY(load_sector_at_active_cluster(buf));
    memcpy(buf + offset, buffer, length);

    return write_data_sectors(1, buf);
}

Status RawIO::write_data_sectors(uint num_sectors, const void* buffer) const
{
    return dev->write_blocks(active_sector, num_sectors, buffer);
}

void RawIO::change_active_cluster(uint new_active_cluster)
{
    active_cluster = new_active_cluster;
    active_sector = FIRST_SECTOR_OF_CLUSTER(active_cluster, sectors_per_cluster, first_data_sector);
}

Status RawIO::advance_in_cluster_chain(uint num_clusters)
{
    for (uint i = 0; i < num_clusters; i++)
    {
        const uint table_value = TRY(get_table_value());
        if (table_value >= CLUSTER_MIN_EOC)
            return Status::failure("cannot advance in cluster chain, EOC reached");
        if (table_value < 2)
            return Status::failure("cannot advance in cluster chain, invalid cluster %u", table_value);
        change_active_cluster(table_value);
    }
    return Status::success();
}

Status RawIO::read_bytes(uint64_t offset, uint length, void* buffer, uint& loaded_bytes)
{
    loaded_bytes = 0;

    // Skip clusters until we reach the offset
    const uint N_OFFSET_CLUSTERS = offset / FAT_SECTOR_SIZE;
    TRY(advance_in_cluster_chain(N_OFFSET_CLUSTERS));

    const uint CLUSTER_OFFSET = offset % FAT_SECTOR_SIZE;
    if (CLUSTER_OFFSET != 0 || length < FAT_SECTOR_SIZE)
    {
        // Offset isn't sector-aligned (or we need less than a full sector): load the sector and
        // copy only the meaningful data to buf
        const auto n = min(length, FAT_SECTOR_SIZE - CLUSTER_OFFSET);
        TRY(read_from_active_sector(CLUSTER_OFFSET, n, buffer));
        loaded_bytes = n;

        // If there's still bytes to be read, advance to next sector
        if (loaded_bytes < length)
            TRY(advance_in_cluster_chain(1));
    }

    // Load file. Load by groups of contiguous entire clusters
    while (loaded_bytes + FAT_SECTOR_SIZE <= length)
    {
        const uint start_cluster = active_cluster;
        uint n_clusters = 1;

        // Walk the chain as long as we need more sectors and as long as they are contiguous
        while (loaded_bytes + (n_clusters + 1) * FAT_SECTOR_SIZE <= length &&
               TRY(get_table_value()) == start_cluster + n_clusters)
        {
            TRY(advance_in_cluster_chain(1));
            n_clusters++;
        }

        const uint start_sector = FIRST_SECTOR_OF_CLUSTER(start_cluster, sectors_per_cluster, first_data_sector);
        TRY(dev->read_blocks(start_sector, n_clusters, (char*)buffer + loaded_bytes));
        loaded_bytes += n_clusters * FAT_SECTOR_SIZE;

        // Advance the cursor
        if (loaded_bytes < length)
            TRY(advance_in_cluster_chain(1));
    }

    // Handle last bytes
    if (const uint rem = length - loaded_bytes; rem > 0)
    {
        TRY(read_from_active_sector(0, rem, (char*)buffer + loaded_bytes));
        loaded_bytes += rem;
    }

    return Status::success();
}

Status RawIO::write_bytes(uint64_t offset, uint length, const void* buffer)
{
    size_t wrote_bytes = 0;

    // Skip whole clusters in offset
    const uint N_OFFSET_CLUSTERS = offset / FAT_SECTOR_SIZE;
    TRY(advance_in_cluster_chain(N_OFFSET_CLUSTERS));

    const uint cluster_offset = offset % FAT_SECTOR_SIZE;
    if (cluster_offset || length < FAT_SECTOR_SIZE)
    {
        // Offset isn't sector-aligned (or we need less than a full sector): load the sector and
        // copy only the meaningful data to buf
        const uint n = min(length, FAT_SECTOR_SIZE - cluster_offset);
        TRY(update_active_sector(cluster_offset, n, buffer));
        wrote_bytes += n;

        // If there's still some data to be written, set cursor to next sector
        if (wrote_bytes < length)
            TRY(advance_in_cluster_chain(1));
    }

    // Write by groups of contiguous entire clusters
    while (wrote_bytes + FAT_SECTOR_SIZE <= length)
    {
        const uint start_cluster = active_cluster;
        uint n_clusters = 1;

        // Walk the chain as long as we need more sectors and as long as they are contiguous
        while (wrote_bytes + (n_clusters + 1) * FAT_SECTOR_SIZE <= length &&
               TRY(get_table_value()) == start_cluster + n_clusters)
        {
            TRY(advance_in_cluster_chain(1));
            n_clusters++;
        }

        const uint last_cluster_of_run = active_cluster;
        change_active_cluster(start_cluster);
        TRY(write_data_sectors(n_clusters, (const char*)buffer + wrote_bytes));
        change_active_cluster(last_cluster_of_run);
        wrote_bytes += n_clusters * FAT_SECTOR_SIZE;

        // Advance the cursor
        if (wrote_bytes < length)
            TRY(advance_in_cluster_chain(1));
    }

    // Handle last bytes
    if (const uint rem = length - wrote_bytes; rem > 0)
    {
        TRY(update_active_sector(0, rem, (const char*)buffer + wrote_bytes));
        wrote_bytes += rem;
    }

    return Status::success();
}

void CachedData::mark_dev_dirty(uint64_t offset, uint length) const
{
    if (ADDR_PAGE_OFF(offset) + length > PAGE_SIZE)
        irrecoverable_error("%s: dirtied region spans over multiple pages, this is not supported", __PRETTY_FUNCTION__);

    // Update dirty blocks mask
    const uint block_size = dev_inode->fs->get_block_size();
    // Should be safe to call expect since the cached page should be present if it's dirty
    dev_inode->get_cached_page(ADDR_PAGE(offset), true).expect()->dirty_blocks |=
        Memory::blocks_mask(ADDR_PAGE_OFF(offset), length, block_size);

    // Mark the page dirty
    dev_inode->cached_pages.set_mark(ADDR_PAGE(offset), Inode::CacheMark::DIRTY);
    if (!Memory::dirty_inodes.contains(dev_inode))
        Memory::dirty_inodes.add(dev_inode);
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

 FAT_Inode::FAT_Inode(FS* fs, uint64_t size, Type type, ino_t id, nlink_t nlink, uid_t uid,
     gid_t gid, dev_t rdev, blkcnt_t blocks, time_t atime, time_t mtime, time_t ctime, uint first_cluster,
     uint dir_entry_cluster, uint dir_entry_index) : Inode(fs, size, type, id, nlink, uid, gid, rdev,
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

bool LongDirEntry::copy_name_part(char (&lfn)[LFN_MAX_TOTAL_LEN + 1]) const
{
    const string part = get_uglily_converted_utf8_name();
    const uint8_t part_order = get_order();
    const size_t offset = (part_order - 1) * LFN_MAX_LEN;
    if (part_order == 0 || offset + part.size() > LFN_MAX_TOTAL_LEN)
        return false;

    memcpy(lfn + offset, part.c_str(), part.size());
    if (is_EOF())
        lfn[offset + part.size()] = '\0';
    return true;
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
    uint start = 2;
    if (fsinfo_valid)
    {
        const auto fsinfo = (const fat_fsinfo_t*)TRY(cached_data.get_dev_bytes(fsinfo_offset));
        if (fsinfo->next_free >= 2 && fsinfo->next_free <= total_clusters + 1)
            start = fsinfo->next_free + 1;
    }

    for (uint i = 0; i < total_clusters; i++)
    {
        const uint cluster = 2 + (start - 2 + i) % total_clusters;
        if (TRY(fat_table.read_FAT_entry(cluster)))
            continue;

        free_cluster_list[free_clusters_found++] = cluster;
        if (free_clusters_found == n)
        {
            if (fsinfo_valid)
            {
                const auto fsinfo = (fat_fsinfo_t*)TRY(cached_data.get_dev_bytes(fsinfo_offset));
                fsinfo->next_free = cluster;
                cached_data.mark_dev_dirty(fsinfo_offset + offsetof(fat_fsinfo_t, next_free), sizeof(fat_fsinfo_t::next_free));
            }
            return make_ok(free_cluster_list);
        }
    }

    delete[] free_cluster_list;
    return MAKE_ERR("Not enough free clusters found, requested %zu, found %zu", n, free_clusters_found);
}

FAT::FAT(BlockDevice* dev, const fat_BS_t* bs, uint start_lba) : FS(FAT_SECTOR_SIZE, dev),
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
                                               start_lba +
                                               bs->reserved_sector_count +
                                               (bs->table_count * fat_size) +
                                               root_dir_sectors),
                                           first_fat_sector(start_lba +
                                               bs->reserved_sector_count),
                                           data_sectors(
                                               total_sectors -
                                               (bs->reserved_sector_count +
                                                   (bs->table_count * fat_size) +
                                                   root_dir_sectors)),
                                           total_clusters(data_sectors / bs->sectors_per_cluster),
                                           dev_inode(dev->get_inode()),
                                           fsinfo_offset(
                                               ((uint64_t)start_lba + extBS_32.fat_info) * FAT_SECTOR_SIZE),
                                           fat_table(dev_inode, first_fat_sector, fat_size, bs->table_count, fsinfo_offset, false),
                                           cached_data(dev_inode)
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
    fs_list->remove(this);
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
    const uint64_t fats_end = ((uint64_t)start_lba + fat_boot->reserved_sector_count +
                               (uint64_t)fat_boot->table_count * fat_size) * FAT_SECTOR_SIZE;
    if (const uint64_t reachable = dev->get_inode()->size; fats_end > reachable)
        return MAKE_ERR("FAT ends at byte %llu of the device, past the %llu bytes reachable through its inode", fats_end,
                        reachable);

    const auto fat = new FAT(dev, fat_boot, start_lba); // Copies the boot sector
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

Status FAT::load_file_to_buf(void* buf, Inode* inode, uint64_t offset, uint length, uint& loaded_bytes)
{
    const FAT_Inode* fat_inode = finode(inode);

    RawIO raw_io = new_RawIO(fat_inode->first_cluster);
    if (offset + length > fat_inode->size)
        return Status::failure("Offset + length exceeds file size");

    return raw_io.read_bytes(offset, length, buf, loaded_bytes);
}

Result<uint> FAT::get_child_dir_entry(const SharedPointer<Dentry>& parent_dentry, const PathView::Component& name,
                                      DirEntry& dir_entry, uint& entry_cluster) const
{
    // A component never contains '/', only an empty one can't match anything
    if (!name.ptr || name.len == 0)
        return make_ok(ENTRY_NOT_FOUND);

    const FAT_Inode* fat_parent_inode = finode(parent_dentry->inode.get());

    uint parent_cluster = fat_parent_inode->first_cluster;
    uint curr_cluster = parent_cluster;

    char lfn[LFN_MAX_TOTAL_LEN + 1]{}; // Zeroed, so that it is null terminated even if entries are corrupted
    bool prev_is_lfn = false;

    // Skip used dir entries, aka files/folders inside wd
    do
    {
        // ~= cd wd
        DirEntry* entries = TRY(get_dir_entries(curr_cluster));
        uint entry_id = 0;

        while (entry_id * sizeof(DirEntry) < FAT_SECTOR_SIZE && !entries[entry_id].is_free())
        {
            if (entries[entry_id].is_unused() || entries[entry_id].is_volume_label())
                prev_is_lfn = false;
            else if (entries[entry_id].is_LFN())
            {
                // The last part of the name comes first
                const auto ldr = (LongDirEntry*)&entries[entry_id];
                prev_is_lfn = (prev_is_lfn || ldr->is_EOF()) && ldr->copy_name_part(lfn);
            }
            else
            {
                const string short_name = entries[entry_id].get_name();
                if ((prev_is_lfn && name.equals_ignore_case({lfn, strlen(lfn)})) ||
                    name.equals_ignore_case({short_name.c_str(), short_name.size()}))
                {
                    dir_entry = entries[entry_id];
                    entry_cluster = curr_cluster;
                    return make_ok(entry_id);
                }
                prev_is_lfn = false;
            }

            entry_id++;
        }
        curr_cluster = TRY(fat_table.next_cluster_in_chain(curr_cluster));
    } while (curr_cluster < CLUSTER_MIN_EOC);

    return make_ok(ENTRY_NOT_FOUND);
}

SharedPointer<Dentry> FAT::get_child_dentry(SharedPointer<Dentry>& parent_dentry, const PathView::Component& name)
{
    DirEntry dir_entry(nullptr, 0, 0,0);
    uint entry_cluster;
    const uint entry_id = get_child_dir_entry(parent_dentry, name, dir_entry, entry_cluster).expect();
    if (entry_id == ENTRY_NOT_FOUND)
        return nullptr;

    return dir_entry_to_dentry(dir_entry, parent_dentry, name, entry_cluster, entry_id).expect();
}

Result<SharedPointer<Dentry>> FAT::dir_entry_to_dentry(const DirEntry& dir_entry,
                                                       const SharedPointer<Dentry>& parent_dentry,
                                                       const PathView::Component& name, uint dir_entry_cluster,
                                                       uint dir_entry_index)
{
    const ino_t id = inode_id(dir_entry_cluster, dir_entry_index);
    if (const SharedPointer<Inode> inode = InodeCache::find(this, id))
        return make_ok<SharedPointer<Dentry>>(new Dentry(inode, parent_dentry, name));

    const Inode::Type inode_type = dir_entry.attrs & DIRECTORY ? Inode::Dir : Inode::File;

    // Count blocks
    blkcnt_t blocks;
    if (inode_type == Inode::File)
        blocks = ((blkcnt_t)dir_entry.file_size + 512 - 1) / 512; // 512 is the man page value, not ATA_SECTOR_SIZE
    else
    {
        blocks = 0;
        uint curr_cluster = dir_entry.first_cluster_addr();

        // Count blocks until we reach the end of the cluster chain
        do
        {
            curr_cluster = TRY(fat_table.next_cluster_in_chain(curr_cluster));
            blocks++;
        } while (curr_cluster < CLUSTER_MIN_EOC);
    }
    const SharedPointer<Inode> inode(new FAT_Inode(this, dir_entry.file_size, inode_type, id, 1, 0, 0, 0,
                               blocks, 0, 0, 0, dir_entry.first_cluster_addr(), dir_entry_cluster, dir_entry_index));
    TRY(InodeCache::add(inode));

    return make_ok<SharedPointer<Dentry>>(new Dentry(inode, parent_dentry, name));
}

ino_t FAT::inode_id(uint dir_entry_cluster, uint dir_entry_index) const
{
    return cluster_byte_offset(dir_entry_cluster) + dir_entry_index * sizeof(DirEntry);
}

Status FAT::load_fsinfo()
{
    // 0 and 0xFFFF mean there is no FSInfo sector. It lies in the reserved area
    if (extBS_32.fat_info == 0 || extBS_32.fat_info >= bs.reserved_sector_count)
        return Status::success();

    const auto fsinfo = (const fat_fsinfo_t*)TRY(cached_data.get_dev_bytes(fsinfo_offset));
    if (fsinfo->lead_sig != FSINFO_LEAD_SIG || fsinfo->struct_sig != FSINFO_STRUCT_SIG ||
        fsinfo->trail_sig != FSINFO_TRAIL_SIG)
        return Status::success();

    fsinfo_valid = true;
    fat_table.set_free_count_known(fsinfo->free_count != FSINFO_UNKNOWN && fsinfo->free_count <= total_clusters);
    return Status::success();
}

Result<DirEntry*> FAT::get_dir_entries(uint cluster_id) const
{
     return make_ok((DirEntry*)TRY(cached_data.get_dev_bytes(cluster_byte_offset(cluster_id))));
}

uint64_t FAT::cluster_byte_offset(uint cluster_id) const
{
    return (uint64_t)FIRST_SECTOR_OF_CLUSTER(cluster_id, bs.sectors_per_cluster, first_data_sector) * ATA_SECTOR_SIZE;
}

RawIO FAT::new_RawIO(uint active_cluster) const
{
    return RawIO(dev, fat_table, bs.sectors_per_cluster, first_data_sector, active_cluster);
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

Result<SharedPointer<Dentry>> FAT::touch(SharedPointer<Dentry>& parent_dentry, const PathView::Component& entry_name)
{
    upper_pathview_component(entry_name);
    TRY(check_short_name(entry_name_upper));

    const FAT_Inode* fat_parent_inode = finode(parent_dentry->inode.get());

    uint dir_entry_id;
    uint curr_cluster = fat_parent_inode->first_cluster;
    bool found_free = false;
    do
    {
        const DirEntry* entries = TRY(get_dir_entries(curr_cluster));
        for (dir_entry_id = 0; dir_entry_id * sizeof(DirEntry) < FAT_SECTOR_SIZE; dir_entry_id++)
        {
            const DirEntry& entry = entries[dir_entry_id];
            if (entry.is_free())
            {
                found_free = true;
                break;
            }
            if (entry.is_unused() || entry.is_LFN() || entry.is_volume_label())
                continue;

            const string short_name = entry.get_name();
            if (entry_name.equals_ignore_case({short_name.c_str(), short_name.size()}))
            {
                // check_short_name ensured entry_name is at most SHORT_NAME_MAX_LEN chars
                char cname[SHORT_NAME_MAX_LEN + 1];
                memcpy(cname, entry_name_upper.ptr, entry_name_upper.len);
                cname[entry_name_upper.len] = '\0';
                return MAKE_ERR("'%s' already exists", cname);
            }
        }

        if (found_free)
            break;
        curr_cluster = TRY(fat_table.next_cluster_in_chain(curr_cluster));
    } while (curr_cluster < CLUSTER_MIN_EOC);

    // No free entry in wd clusters
    if (!found_free)
        return MAKE_ERR("Working directory cluster is full, cluster chain extension implementation is needed");

    // Write file entry
    DirEntry* entries = TRY(get_dir_entries(curr_cluster));
    new (&entries[dir_entry_id]) DirEntry(entry_name_upper, 0, 0, 0);
    cached_data.mark_dev_dirty(cluster_byte_offset(curr_cluster) + dir_entry_id * sizeof(DirEntry), sizeof(DirEntry));

    return dir_entry_to_dentry(entries[dir_entry_id], parent_dentry, entry_name, curr_cluster, dir_entry_id);
}

Result<SharedPointer<Dentry>> FAT::mkdir(SharedPointer<Dentry>& parent_dentry, const PathView::Component& entry_name)
{
    upper_pathview_component(entry_name);
    TRY(check_short_name(entry_name_upper));

    const FAT_Inode* fat_parent_inode = finode(parent_dentry->inode.get());

    const uint parent_cluster = fat_parent_inode->first_cluster;

    DirEntry existing(nullptr, 0, 0, 0);
    uint existing_cluster;
    if (TRY(get_child_dir_entry(parent_dentry, entry_name, existing, existing_cluster)) != ENTRY_NOT_FOUND)
        return MAKE_ERR("'%s' already exists", entry_name_upper.ptr);

    // Reach the last cluster of the parent's chain
    uint current_cluster = parent_cluster;
    for (uint next_cluster; (next_cluster = TRY(fat_table.next_cluster_in_chain(current_cluster))) < CLUSTER_MIN_EOC;)
        current_cluster = next_cluster;

    const DirEntry* parent_entries = TRY(get_dir_entries(current_cluster));

    // Skip used dir entries, aka files/folders inside wd
    uint dir_entry_id = 0;
    while (dir_entry_id * sizeof(DirEntry) < FAT_SECTOR_SIZE && !parent_entries[dir_entry_id].is_free())
        dir_entry_id++;

    // No free entry in wd cluster
    if (dir_entry_id * sizeof(DirEntry) == bs.bytes_per_sector * bs.sectors_per_cluster)
        return MAKE_ERR("Working directory cluster is full, cluster chain extension implementation is needed");

    const auto free_clusters_list = TRY(get_free_clusters(1));
    if (free_clusters_list == nullptr)
        return MAKE_ERR("No free cluster found");
    const uint dir_content_cluster = free_clusters_list[0];
    delete[] free_clusters_list;

    // Write new entry
    DirEntry* entries = TRY(get_dir_entries(current_cluster));
    new (&entries[dir_entry_id]) DirEntry(entry_name_upper, DIRECTORY, dir_content_cluster, 0);
    cached_data.mark_dev_dirty(cluster_byte_offset(current_cluster) + dir_entry_id * sizeof(DirEntry), sizeof(DirEntry));
    const DirEntry new_entry = entries[dir_entry_id];

    // Indicate that dir content cluster is the end of the cluster chain it belongs to
    TRY(fat_table.update_fat_entry(dir_content_cluster, CLUSTER_EOC));

    // ~= cd new directory
    entries = TRY(get_dir_entries(dir_content_cluster));

    // Clear any leftover data
    memset((void*)entries, 0, ATA_SECTOR_SIZE);

    // Create dot and dot dot entries
    new (&entries[0]) DirEntry(".", DIRECTORY, dir_content_cluster, 0);
    new (&entries[1]) DirEntry ("..", DIRECTORY, parent_cluster == extBS_32.root_cluster ? 0 : parent_cluster, 0);

    // Write them to disk
    cached_data.mark_dev_dirty(cluster_byte_offset(dir_content_cluster), ATA_SECTOR_SIZE);

    return dir_entry_to_dentry(new_entry, parent_dentry, entry_name, current_cluster, dir_entry_id);
}

bool FAT::drive_present(uint drive_id)
{
    return drives->get(drive_id);
}

SharedPointer<Inode> FAT::get_root_node()
{
    if (!root_node)
        // Root directory has no directory entry: dir_entry_cluster = 0
        root_node = SharedPointer<Inode>(new FAT_Inode(this, 0, Inode::Dir, 0, 1, 0, 0, 1, 0, 0, 0, 0, extBS_32.root_cluster, 0, 0));
    return root_node;
}

Status FAT::write_buf_to_file(Inode* inode, const void* buf, uint length, uint64_t offset)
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

    RawIO raw_io = new_RawIO(fat_inode->first_cluster);
    return raw_io.write_bytes(offset, length, buf);
}

Status FAT::resize(Inode* inode, uint64_t new_size)
{
    if (new_size > UINT32_MAX) // Directory entries hold 32-bit sizes
        return Status::failure("FAT32 files can't exceed 4 GiB - 1 byte (requested %llu bytes)", new_size);

    FAT_Inode* fat_inode = finode(inode);
    const uint entry_id = fat_inode->dir_entry_index;

    DirEntry* entries = TRY(get_dir_entries(fat_inode->dir_entry_cluster));

    const uint64_t current_file_size = fat_inode->size;
    const uint curr_num_data_sectors = (current_file_size + FAT_SECTOR_SIZE - 1) / FAT_SECTOR_SIZE;
    const uint new_num_data_sectors = (new_size + FAT_SECTOR_SIZE - 1) / FAT_SECTOR_SIZE;

    // The entry lives in the device cache: its size is only set once nothing can fail anymore
    if (new_num_data_sectors < curr_num_data_sectors)
    {
        entries[entry_id].file_size = new_size;
        uint curr_sector = entries[entry_id].first_cluster_addr();

        // If new size is 0, there's no need for any cluster, so we must unset the beginning of the cluster chain
        if (new_size == 0)
        {
            entries[entry_id].first_cluster_high = 0;
            entries[entry_id].first_cluster_low = 0;
            fat_inode->first_cluster = 0;
        }
        // Persist disk file size metadata modification (and cluster beginning change if one has been made)
        cached_data.mark_dev_dirty(cluster_byte_offset(fat_inode->dir_entry_cluster) + entry_id * sizeof(DirEntry), sizeof(DirEntry));

        // Shorten cluster chain
        // 1 - Set EOC
        uint next_cluster = curr_sector; // First cluster to free
        if (new_num_data_sectors > 0)
        {
            for (uint i = 0; i < new_num_data_sectors - 1; ++i) // Advance in cluster chain
                curr_sector = TRY(fat_table.next_cluster_in_chain(curr_sector));
            next_cluster = TRY(fat_table.next_cluster_in_chain(curr_sector)); // Read before EOC overwrites it
            TRY(fat_table.update_fat_entry(curr_sector, CLUSTER_EOC));
        }
        // 2 - Clear the rest of the chain
        for (uint i = new_num_data_sectors; i < curr_num_data_sectors; i++)
        {
            const uint freed_cluster = next_cluster;
            next_cluster = TRY(fat_table.next_cluster_in_chain(freed_cluster));
            TRY(fat_table.update_fat_entry(freed_cluster, 0));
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

        entries = TRY(get_dir_entries(fat_inode->dir_entry_cluster));
        entries[entry_id].file_size = new_size;

        // If file was empty, indicate chain's first sector
        if (curr_num_data_sectors == 0)
        {
            entries[entry_id].first_cluster_high = free_cluster_list[0] >> 16;
            entries[entry_id].first_cluster_low = free_cluster_list[0] & 0xFFFF;
            fat_inode->first_cluster = free_cluster_list[0];
            clusters_to_be_registered_start_idx = 1;
        }
        // Persist disk file size metadata modification (and cluster chain's first sector change if it's the case)
        cached_data.mark_dev_dirty(cluster_byte_offset(fat_inode->dir_entry_cluster) + entry_id * sizeof(DirEntry), sizeof(DirEntry));

        // Lengthen cluster chain with free_cluster_list
        // 1 - Skip current cluster chain
        uint curr_sector = entries[entry_id].first_cluster_addr();
        if (curr_num_data_sectors > 0)
        {
            for (uint i = 0; i < curr_num_data_sectors - 1; i++)
                curr_sector = TRY(fat_table.next_cluster_in_chain(curr_sector));
        }
        // 2 - Add new chain entries
        for (uint i = clusters_to_be_registered_start_idx; i < num_added_clusters; i++)
        {
            TRY(fat_table.update_fat_entry(curr_sector, free_cluster_list[i])); // Write new FAT // Update FAT on disk
            curr_sector = free_cluster_list[i];
        }
        // 3- Indicate EOC
        TRY(fat_table.update_fat_entry(curr_sector, CLUSTER_EOC)); // Write new FAT // Update FAT on disk

        delete[] free_cluster_list;
    }
    else
    {
        // Persist disk file size metadata modification
        entries[entry_id].file_size = new_size;
        cached_data.mark_dev_dirty(cluster_byte_offset(fat_inode->dir_entry_cluster) + entry_id * sizeof(DirEntry), sizeof(DirEntry));
    }

    inode->size = new_size; // Update inode size
    inode->blocks = new_num_data_sectors;
    return Status::success();
}

Status FAT::getdents(Inode* inode, void* buffer, size_t max_size, size_t* bytes_read,
                     uint64_t& fd_off)

{
    const FAT_Inode* fat_inode = finode(inode);
    uint parent_cluster = fat_inode->first_cluster;
    *bytes_read = 0;
    auto remaining_bytes = [&]() {return max_size - *bytes_read;};
    char* buf = (char*)buffer;

    char lfn[LFN_MAX_TOTAL_LEN + 1]{}; // Zeroed, so that it is null terminated even if entries are corrupted
    bool prev_is_lfn = false;
    uint64_t lfn_off = 0; // Offset of the first LFN entry of the current file

    uint curr_cluster = parent_cluster;
    uint64_t off = 0;
    do
    {
        // ~= cd wd
        DirEntry* entries = TRY(get_dir_entries(curr_cluster));
        uint dir_entry_id = 0;

        while (dir_entry_id * sizeof(DirEntry) < FAT_SECTOR_SIZE && !entries[dir_entry_id].is_free())
        {
            if (off >= fd_off)
            {
                if (const auto entry = entries + dir_entry_id; entry->is_unused() || entry->is_volume_label())
                    prev_is_lfn = false;
                else if (entry->is_LFN())
                {
                    const auto ldr = (LongDirEntry*)entry;
                    if (ldr->is_EOF())
                        lfn_off = off;
                    prev_is_lfn = (prev_is_lfn || ldr->is_EOF()) && ldr->copy_name_part(lfn);
                }
                else
                {
                    string entry_name = prev_is_lfn ? lfn : entry->get_name();
                    const auto dirent_size = ALIGN_UP(offsetof(struct dirent, d_name) + entry_name.size() + 1, sizeof(struct dirent));
                    if (remaining_bytes() < dirent_size)
                    {
                        // No more room available in buffer, exit. Next call must start from the long name
                        if (prev_is_lfn)
                            fd_off = lfn_off;
                        return Status::success();
                    }
                    if (entry_name.size() > __MLIBC_NAME_MAX)
                        irrecoverable_error("%s: file name '%s' is too long to be supported by mlibc", __PRETTY_FUNCTION__, entry_name.c_str());
                    dirent* dirent = (struct dirent*)buf;
                    dirent->d_ino = entry_name == "." ? inode->id : inode_id(curr_cluster, dir_entry_id);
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
            dir_entry_id++;
        }
        curr_cluster = TRY(fat_table.next_cluster_in_chain(curr_cluster));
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

uint64_t FAT_Table::FAT_entry_offset(uint cluster_id, uint table) const
{
     return ((uint64_t)first_fat_sector + (uint64_t)table * fat_size) * FAT_SECTOR_SIZE + (uint64_t)cluster_id * sizeof(uint32_t);
}

Status FAT_Table::update_fat_entry(uint cluster_id, uint32_t entry_new_value) const
{
     entry_new_value &= FAT32_ENTRY_MASK;
     const uint32_t old_value = TRY(read_FAT_entry(cluster_id));

     // Every copy of the FAT is updated
     for (uint table = 0; table < table_count; table++)
     {
         uint32_t* entry = TRY(get_FAT_entry(cluster_id, table));
         *entry = (*entry & ~FAT32_ENTRY_MASK) | entry_new_value;
         mark_dev_dirty(FAT_entry_offset(cluster_id, table), sizeof(*entry));
     }

     // Cluster allocated or freed
     if (free_count_known && (old_value == 0) != (entry_new_value == 0))
     {
         auto fsinfo = (fat_fsinfo_t*)TRY(get_dev_bytes(fsinfo_offset));
         fsinfo->free_count += entry_new_value == 0 ? 1 : -1;
         mark_dev_dirty(fsinfo_offset + offsetof(fat_fsinfo_t, free_count), sizeof(fat_fsinfo_t::free_count));
     }

     return Status::success();
}

Result<uint32_t*> FAT_Table::get_FAT_entry(uint cluster_id, uint table) const
{
    return make_ok((uint32_t*)TRY(get_dev_bytes(FAT_entry_offset(cluster_id, table))));
}

Result<uint32_t> FAT_Table::read_FAT_entry(uint cluster_id) const
{
     return make_ok(*TRY(get_FAT_entry(cluster_id, 0)) & FAT32_ENTRY_MASK);
}

Result<uint> FAT_Table::next_cluster_in_chain(uint cluster_id, uint table) const
{
    return make_ok(*TRY(get_FAT_entry(cluster_id, table)) & FAT32_ENTRY_MASK);
}

void FAT_Table::set_free_count_known(bool new_value)
{
     free_count_known = new_value;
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
    return (attrs & ATTRS_MASK) == LFN;
}

inline bool DirEntry::is_volume_label() const
{
    return attrs & VolumeID && !is_LFN();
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
