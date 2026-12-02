#include "BlockDevice.h"
#include <utility>
#include "../utils/comparison.h"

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
