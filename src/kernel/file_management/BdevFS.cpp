#include "BdevFS.h"

#include "../core/memory/MemoryDefines.h"
#include "../utils/comparison.h"

BdevFS::BdevFS(blksize_t block_size, BlockDevice* dev) : FS(block_size, dev)
{
    // Inode sizes are 32 bits: only the beginning of the device is reachable
    const uint size = (uint)min(dev->get_total_size(), (uint64_t)PAGE_ALIGN(UINT32_MAX));
    inode = SharedPointer<Inode>(new Inode(superblock, size, Inode::BlockDev, 0, 1, 0, 0, dev->get_dev(),
                                           (blkcnt_t)(dev->get_total_size() / 512), 0, 0, 0));
}

Status BdevFS::load_file_to_buf(void* buf, Inode*, uint offset, uint length, uint& loaded_bytes)
{
    TRY(dev->read_blocks(offset / block_size, length / block_size, buf));
    loaded_bytes = length;
    return Status::success();
}

Status BdevFS::write_buf_to_file(Inode*, const void* buf, uint length, uint offset)
{
    TRY(dev->write_blocks(offset / block_size, length / block_size, buf));
    return Status::success();
}

SharedPointer<Inode> BdevFS::get_root_node()
{
    return inode;
}
