#ifndef BREBOS_FAT_H
#define BREBOS_FAT_H

#include <kstddef.h>
#include <stdint.h>

#include "BlockDevice.h"
#include "FS.h"
#include "dentry.h"
#include "../utils/string.h"
#include "../utils/Result.h"
#include "../utils/Path.h"

// https://download.microsoft.com/download/1/6/1/161ba512-40e2-4cc9-843a-923143f3456c/fatgen103.doc
// https://wiki.osdev.org/FAT

#define FIRST_SECTOR_OF_CLUSTER(cluster, sectors_per_cluster, first_data_sector) (((cluster - 2) * sectors_per_cluster) + first_data_sector)

#define READONLY  1
#define HIDDEN    (1 << 1)
#define SYSTEM    (1 << 2)
#define VolumeID  (1 << 3)
#define DIRECTORY (1 << 4)
#define ARCHIVE   (1 << 5)
#define LFN (READONLY | HIDDEN | SYSTEM | VolumeID)
#define ATTRS_MASK 0x3F // The 2 high bits of attributes are reserved

#define CLUSTER_EOC 0x0FFFFFFF
#define CLUSTER_MIN_EOC 0x0FFFFFF8
#define BAD_SECTOR 0x0FFFFFF7
#define FAT32_ENTRY_MASK 0x0FFFFFFF // The 4 high bits of a FAT32 entry are reserved
#define LAST_LONG_ENTRY 0x40

#define NAME_PADDING_BYTE 0x20
#define DIR_ENTRY_NAME_LEN 11
#define SHORT_NAME_MAX_LEN 12 // 8.3 name with its dot: 8 base chars + '.' + 3 extension chars

#define ENTRY_NOT_FOUND ((uint)-1)

#define FAT_SECTOR_SIZE 512

#define LFN_MAX_TOTAL_LEN 255
#define LFN_MAX_LEN 13

class FAT_Inode : public Inode
{
public:
	FAT_Inode(FS* fs, uint64_t size, Type type, ino_t id, nlink_t nlink, uid_t uid, gid_t gid,
		  dev_t rdev, blkcnt_t blocks, time_t atime, time_t mtime, time_t ctime, uint first_cluster, uint dir_entry_first_cluster, uint dir_entry_index);

	uint first_cluster; // 0 if file is empty
	// Location of the file's directory entry: cluster of the parent directory holding it, and index of the entry in it.
	// dir_entry_cluster == 0 means the file has no on-disk entry (root directory)
	uint dir_entry_cluster, dir_entry_index;
};

enum FAT_type
{
	ExFAT,
	FAT12,
	FAT16,
	FAT32
};

// Bios Parameter BLOCK (aka BPB)
typedef struct fat_BS
{
	unsigned char bootjmp[3]; // Jump instruction to boot code
	unsigned char oem_name[8];
	unsigned short bytes_per_sector;
	unsigned char sectors_per_cluster;
	unsigned short reserved_sector_count;
	unsigned char table_count;
	unsigned short root_entry_count;
	unsigned short total_sectors_16; // Is 0 in FAT32
	unsigned char media_type;
	unsigned short table_size_16;
	unsigned short sectors_per_track;
	unsigned short head_side_count;
	uint hidden_sector_count; // Num sectors before the partition containing the FAT volume
	uint total_sectors_32;

	// this will be cast to it's specific type once the driver actually knows what type of FAT this is.
	unsigned char extended_section[54];
}__attribute__((packed)) fat_BS_t;

typedef struct fat_extBS_32
{
	uint table_size_32;
	unsigned short extended_flags;
	unsigned short fat_version;
	uint root_cluster;
	unsigned short fat_info;
	unsigned short backup_BS_sector; // Optional sector index in reserved area of a copy of BPB
	unsigned char reserved_0[12];
	unsigned char drive_number;
	unsigned char reserved_1;
	unsigned char boot_signature;
	uint volume_id;
	unsigned char volume_label[11];
	unsigned char fat_type_label[8];
}__attribute__((packed)) fat_extBS_32_t;

#define FSINFO_LEAD_SIG   0x41615252
#define FSINFO_STRUCT_SIG 0x61417272
#define FSINFO_TRAIL_SIG  0xAA550000
#define FSINFO_UNKNOWN    0xFFFFFFFF // Value of free_count or next_free when unknown

// FAT32 FSInfo sector. free_count and next_free are hints, which other systems may leave stale
typedef struct fat_fsinfo
{
	uint32_t lead_sig;
	uint8_t reserved_0[480];
	uint32_t struct_sig;
	uint32_t free_count; // Number of free clusters
	uint32_t next_free; // Cluster from which free clusters are looked for
	uint8_t reserved_1[12];
	uint32_t trail_sig;
}__attribute__((packed)) fat_fsinfo_t;
static_assert(sizeof(fat_fsinfo_t) == FAT_SECTOR_SIZE);

class __attribute__((packed)) LongDirEntry
{
	static string utf16_to_utf8_cautionless_cast(const char* str, const uint length);

public:
	uint8_t order; // Order of this entry in LFN chain | 0x40 if last entry
	char name1[10]; // Chars[1-5] of name in UTF16
	uint8_t attr; // == LFN
	uint8_t type;
	uint8_t checksum;
	char name2[12];
	uint16_t first_cluster_low;
	char name3[4];

	[[nodiscard]] string get_uglily_converted_utf8_name() const;

	[[nodiscard]] bool is_EOF() const;

	[[nodiscard]] uint8_t get_order() const;

	/**
	 * Copies the part of the long name held by this entry to its location in the full name, and null terminates the
	 * latter if this is the last part
	 * @param lfn full name
	 * @return false if the entry is corrupted, i.e. its part does not fit in a long name. Nothing is copied then
	 */
	[[nodiscard]] bool copy_name_part(char (&lfn)[LFN_MAX_TOTAL_LEN + 1]) const;
};

class __attribute__((packed)) DirEntry
{
public:
	char name[DIR_ENTRY_NAME_LEN]{};
	uint8_t attrs;
	uint8_t NTRes = 0;
	uint8_t creation_time_tenth;
	int16_t creation_time;
	int16_t creation_date;
	int16_t last_access_date;
	uint16_t first_cluster_high;
	uint16_t write_time;
	uint16_t write_date;
	uint16_t first_cluster_low;
	uint32_t file_size;

	// name must be a valid 8.3 name (see check_short_name): base <= 8 chars, extension <= 3 chars
	DirEntry(const PathView::Component& name, uint8_t attrs, uint32_t first_cluster_addr, uint32_t fileSize,
	         uint8_t creationTimeTenth = -1,
	         int16_t creationTime = -1, int16_t creationDate = -1, int16_t lastAccessDate = -1,
	         uint16_t writeTime = -1, uint16_t writeDate = -1);

	// Null terminated name, delegates to the Component constructor. nullptr gives an all-padding name
	DirEntry(const char* name, uint8_t attrs, uint32_t first_cluster_addr, uint32_t fileSize,
	         uint8_t creationTimeTenth = -1,
	         int16_t creationTime = -1, int16_t creationDate = -1, int16_t lastAccessDate = -1,
	         uint16_t writeTime = -1, uint16_t writeDate = -1);

	[[nodiscard]] inline bool is_directory() const;

	[[nodiscard]] inline bool is_LFN() const;

	[[nodiscard]] inline bool is_volume_label() const;

	[[nodiscard]] inline bool is_free() const;

	[[nodiscard]] inline bool is_unused() const;

	[[nodiscard]] string get_name() const;

	[[nodiscard]] inline uint32_t first_cluster_addr() const;

	[[nodiscard]] char* get_extension() const;
};

struct directory
{
	uint32_t cluster;
	DirEntry* entries;
	uint32_t num_entries;
};

class CachedData
{
	const SharedPointer<Inode> dev_inode;
public:
	explicit CachedData(const SharedPointer<Inode>& dev_inode) : dev_inode(dev_inode) {}

	// Bytes at a given offset of the device, in the cached page holding them. The caller marks the page dirty after
	// modifying them
	Result<void*> get_dev_bytes(uint64_t offset) const
	{
		const Memory::cached_page* cached_page = TRY(dev_inode->get_cached_page(ADDR_PAGE(offset), true));
		return make_ok((void*)(PAGE_ADDR(cached_page->kernel_pte) + (uint)ADDR_PAGE_OFF(offset)));
	}

	// Marks the cached page holding a byte of the device dirty, so that sync writes it back
	void mark_dev_dirty(uint64_t offset, uint length) const;
};

class DirEntries
{

};

class FAT_Table : public CachedData
{
	const uint first_fat_sector;
	const uint fat_size;
	const uint table_count;
	const uint64_t fsinfo_offset;
	bool free_count_known;

public:
	FAT_Table(const SharedPointer<Inode>& dev_inode, uint first_fat_sector, uint fat_size, uint table_count,
		uint64_t fsinfo_offset, bool free_count_known)
		: CachedData(dev_inode),
		  first_fat_sector(first_fat_sector),
		  fat_size(fat_size),
		  table_count(table_count),
		  fsinfo_offset(fsinfo_offset),
		  free_count_known(free_count_known)
	{
	}

private:
	// Byte offset on the device of a cluster's entry in the given copy of the FAT
	[[nodiscard]] uint64_t FAT_entry_offset(uint cluster_id, uint table) const;

public:
	Status update_fat_entry(uint cluster_id, uint32_t entry_new_value) const;

	// Cluster's entry in the given copy of the FAT, in the cached page holding it
	// Whenever the data is modified, the associated cached page shall be marked dirty by the caller
	Result<uint32_t*> get_FAT_entry(uint cluster_id, uint table) const;

	Result<uint32_t> read_FAT_entry(uint cluster_id) const;

	Result<uint> next_cluster_in_chain(uint cluster_id, uint table = 0) const;

	void set_free_count_known(bool new_value);
};

class RawIO
{
	BlockDevice* dev;
	const FAT_Table& fat_table;

	const uint sectors_per_cluster;
	const uint first_data_sector;

	uint active_cluster, active_sector;

public:
	RawIO(BlockDevice* dev, const FAT_Table& fat_table, uint sectors_per_cluster,
		uint first_data_sector, uint active_cluster)
		: dev(dev),
		  fat_table(fat_table),
		  sectors_per_cluster(sectors_per_cluster),
		  first_data_sector(first_data_sector),
		  active_cluster(active_cluster),
		  active_sector(FIRST_SECTOR_OF_CLUSTER(active_cluster, sectors_per_cluster, first_data_sector))
	{
	}

private:
	Result<uint> get_table_value() const;
	Status load_sector_at_active_cluster(void* buffer) const;
	Status read_from_active_sector(uint offset, uint length, void* buffer) const;
	Status update_active_sector(uint offset, uint length, const void* buffer) const;
	Status write_data_sectors(uint num_sectors, const void* buffer) const;
public:
	void change_active_cluster(uint new_active_cluster);
	Status advance_in_cluster_chain(uint num_clusters);
	/**
	 * Reads part of the active sector and load it in the provided buffer
	 * @param offset offset from the start of the active cluster to read the data from
	 * @param length number oof bytes to read
	 * @param buffer buffer to load the data to
	 * @param loaded_bytes return value, how many bytes were successfully loaded
	 * @return status of the operation
	 */
	Status read_bytes(uint64_t offset, uint length, void* buffer, uint& loaded_bytes);
	/**
	 * Updates part of the active sector with new data on disk
	 * @param buffer data to be written to the active sector
	 * @param offset offset from the start of the active cluster to write the data to
	 * @param length number of bytes to write
	 * @return status of the operation
	 */
	Status write_bytes(uint64_t offset, uint length, const void* buffer);
};

/* FAT32 driver */
class FAT : public FS
{
	static list<FAT*>* drives;

	const fat_BS_t bs; // BPB
	const fat_extBS_32_t extBS_32; // Extended BPB

	const uint total_sectors;
	const uint fat_size;
	const uint root_dir_sectors;
	const uint first_data_sector;
	const uint first_fat_sector;
	const uint data_sectors;
	const uint total_clusters;

	SharedPointer<Inode> root_node = nullptr;
	// The FAT is only accessed through this, never through dev, so that it is never read stale
	const SharedPointer<Inode> dev_inode;

	const uint64_t fsinfo_offset; // Byte offset of the FSInfo sector on the device
	bool fsinfo_valid = false; // Whether the FSInfo sector is maintained

	FAT_Table fat_table;
	CachedData cached_data;

	// Checks the FSInfo sector and which of its hints can be maintained
	Status load_fsinfo();

	FAT(BlockDevice* dev, const fat_BS_t* bs, uint start_lba);

	/**Splits a string based on '/' separator
	 *
	 * @param str string to split
	 * @param num_tokens returned value indicating number of tokens
	 * @return token list
	 */
	static const char** split_at_slashes(const char* str, uint* num_tokens);

	Result<uint*> get_free_clusters(size_t n) const;

	static bool is_FAT(const fat_BS_t* fat_boot);

	static FAT_type get_FAT_type(const fat_BS_t* fat_boot);

	Result<uint> get_child_dir_entry(const SharedPointer<Dentry>& parent_dentry, const PathView::Component& name, DirEntry& dir_entry, uint& entry_cluster) const;

	SharedPointer<Dentry> get_child_dentry(SharedPointer<Dentry>& parent_dentry, const PathView::Component& name) override;

	Result<SharedPointer<Dentry>> dir_entry_to_dentry(const DirEntry& dir_entry,
	                                                  const SharedPointer<Dentry>& parent_dentry, const PathView::Component& name,
	                                                  uint dir_entry_cluster, uint dir_entry_index);

	// FAT has no inode number: identify a file by the offset of its directory entry on the device.
	ino_t inode_id(uint dir_entry_cluster, uint dir_entry_index) const;

	Result<DirEntry*> get_dir_entries(uint cluster_id) const;

	uint64_t cluster_byte_offset(uint cluster_id) const;

	RawIO new_RawIO(uint active_cluster) const;
public:
	Result<SharedPointer<Dentry>> touch(SharedPointer<Dentry>& parent_dentry, const PathView::Component& entry_name) override;

	Result<SharedPointer<Dentry>> mkdir(SharedPointer<Dentry>& parent_dentry, const PathView::Component& entry_name) override;

	[[nodiscard]] static bool drive_present(uint drive_id);

	static void shutdown();

	Status load_file_to_buf(void* buf, Inode* inode, uint64_t offset,
	                        uint length, uint& loaded_bytes) override;

	~FAT() override;

	[[nodiscard]]
	bool is_case_insensitive() const override { return true; }

	[[nodiscard]]
	SharedPointer<Inode> get_root_node() override;

	Status write_buf_to_file(Inode* inode, const void* buf, uint length, uint64_t offset) override;

	Status resize(Inode* inode, uint64_t new_size) override;

	Status getdents(Inode* inode, void* buffer, size_t max_size, size_t* bytes_read,
	                uint64_t& fd_off) override;

	static Result<FAT*> from_block_device(BlockDevice* dev, uint first_lba);
};


#endif //BREBOS_FAT_H
