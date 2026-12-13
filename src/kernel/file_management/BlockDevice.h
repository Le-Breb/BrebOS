#pragma once

#include <stdint.h>
#include <sys/stat.h>

#include "../utils/shared_pointer.h"
#include "../utils/Status.h"
#include "linux/kdev_t.h"

class BdevFS;
class Inode;


class BlockDevice
{
    uint32_t block_size;
    dev_t dev;
    uint64_t total_size;
    uint32_t max_blocks_per_transfer;
    BdevFS* bdev_fs; // Holds the device inode

protected:
    // Transfer of at most max_blocks_per_transfer blocks
    virtual Status do_read_blocks(uint32_t block, uint32_t num_blocks, void* buffer) = 0;
    virtual Status do_write_blocks(uint32_t block, uint32_t num_blocks, const void* buffer) = 0;

public:
    virtual ~BlockDevice();
    BlockDevice(uint32_t block_size, dev_t dev, uint64_t total_size, uint32_t max_blocks_per_transfer);

    [[nodiscard]] uint64_t get_total_size() const { return total_size; }
    [[nodiscard]] uint32_t get_block_size() const { return block_size; }
    [[nodiscard]] uint32_t get_major() const { return MAJOR(dev); }
    [[nodiscard]] uint32_t get_minor() const { return MINOR(dev); }
    [[nodiscard]] dev_t get_dev() const { return dev; }
    // Inode whose content is the device, accessed through the page cache
    [[nodiscard]] SharedPointer<Inode> get_inode() const;

    // Split into transfers the device can handle
    Status read_blocks(uint32_t block, uint32_t num_blocks, void* buffer);
    Status write_blocks(uint32_t block, uint32_t num_blocks, const void* buffer);
};
