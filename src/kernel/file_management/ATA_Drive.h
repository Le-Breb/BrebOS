#pragma once
#include "BlockDevice.h"

class ATA_Drive : public BlockDevice
{
    static constexpr unsigned short ES = 0x10;
    // ATA::read_sectors/write_sectors take an 8-bit sector count
    static constexpr uint32_t MAX_SECTORS_PER_TRANSFER = 255;
    const unsigned char id;

protected:
    Status do_read_blocks(uint32_t block, uint32_t num_blocks, void* buffer) override;
    Status do_write_blocks(uint32_t block, uint32_t num_blocks, const void* buffer) override;

public:
    ATA_Drive(uint32_t block_size, dev_t dev, uint64_t total_size, unsigned char id)
        : BlockDevice(block_size, dev, total_size, MAX_SECTORS_PER_TRANSFER), id(id)
    {
    }
};
