#include "BlockDevice.h"
#include <utility>
#include "../utils/comparison.h"
#include "BdevFS.h"

BlockDevice::BlockDevice(uint32_t block_size, dev_t dev, uint64_t total_size, uint32_t max_blocks_per_transfer) :
    block_size(block_size), dev(dev), total_size(total_size), max_blocks_per_transfer(max_blocks_per_transfer),
    bdev_fs(new BdevFS(block_size, this))
{
}

BlockDevice::~BlockDevice()
{
    delete bdev_fs;
    FS::block_devices->remove(this);
}

SharedPointer<Inode> BlockDevice::get_inode() const
{
    return bdev_fs->get_root_node();
}

Status BlockDevice::read_blocks(uint32_t block, uint32_t num_blocks, void* buffer)
{
    while (num_blocks)
    {
        const uint32_t n = min(num_blocks, max_blocks_per_transfer);
        TRY(do_read_blocks(block, n, buffer));
        block += n;
        num_blocks -= n;
        buffer = static_cast<char*>(buffer) + n * block_size;
    }

    return Status::success();
}

Status BlockDevice::write_blocks(uint32_t block, uint32_t num_blocks, const void* buffer)
{
    while (num_blocks)
    {
        const uint32_t n = min(num_blocks, max_blocks_per_transfer);
        TRY(do_write_blocks(block, n, buffer));
        block += n;
        num_blocks -= n;
        buffer = static_cast<const char*>(buffer) + n * block_size;
    }

    return Status::success();
}
