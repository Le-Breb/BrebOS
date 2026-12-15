#ifndef BREBOS_FS_H
#define BREBOS_FS_H

#include "inode.h"
#include "../utils/list.h"
#include "../utils/Result.h"
#include "dentry.h"
#include <sys/stat.h>
#include "../utils/Path.h"

#include "BlockDevice.h"

class Superblock;

#define DEV_ATA_PRIMARY_MASTER_MAJOR 3
#define DEV_USB_MASS_STORAGE_MAJOR   7

class FS
{
protected:
	Superblock* const superblock;

	BlockDevice* dev;
	const blksize_t block_size;

	explicit FS(blksize_t block_size, BlockDevice* dev);

	/**
	 * Enumerates file systems on specified block device and adds them to fs_list.
	 * @param block_device block device to enumerate
	 * @return whether the provided block_device is referenced by a filesystem or is safe to be deleted
	 */
	static bool enumerate_block_device(BlockDevice* block_device);

public:
	virtual ~FS();

	static void init();

	static list<FS*>* fs_list;
	static list<BlockDevice*>* block_devices;

	// Whether names differing only by the case of ASCII letters designate the same file
	[[nodiscard]]
	virtual bool is_case_insensitive() const { return false; }

	// Directory operations and resize are not supported by default

	virtual SharedPointer<Dentry> get_child_dentry(SharedPointer<Dentry>& parent_dentry, const PathView::Component& entry_name);

	virtual Result<SharedPointer<Dentry>> touch(SharedPointer<Dentry>& parent_dentry, const PathView::Component& entry_name);

	virtual Result<SharedPointer<Dentry>> mkdir(SharedPointer<Dentry>& parent_dentry, const PathView::Component& entry_name);

	virtual Status getdents(Inode* inode, void* buffer, size_t max_size, size_t* bytes_read,
	                        uint& fd_off);

	virtual Status load_file_to_buf(void* buf, Inode* inode, uint offset,
	                                uint length, uint& loaded_bytes) = 0;

	virtual Status write_buf_to_file(Inode* inode, const void* buf, uint length, uint offset) = 0;

	virtual Status resize(Inode* inode, uint new_size);

	[[nodiscard]]
	virtual SharedPointer<Inode> get_root_node() = 0;

	[[nodiscard]]
	blksize_t get_block_size() const;

	[[nodiscard]]
	BlockDevice* get_device() const;
};


#endif //BREBOS_FS_H
