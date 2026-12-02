#include "USB_Drive.h"

#include "FAT.h"
#include "USB/SCSI.h"
#include "USB/xHCI.h"
#include "../utils/comparison.h"

USB_Drive::USB_Drive(uint32_t block_size, dev_t dev, uint32_t total_size, usb_mass_storage_device* device) :
    BlockDevice(block_size, dev, total_size,
                min(xHCI::MAX_BULK_TRANSFER_LENGTH / block_size, SCSI::MAX_BLOCKS_PER_10_TRANSFER)),
    msd(device)
{
}

Status USB_Drive::do_read_blocks(uint32_t block, uint32_t num_blocks, void* buffer)
{
    TRY(SCSI::send_read_10(msd, block, num_blocks, FAT_SECTOR_SIZE, buffer));
    return Status::success();
}

Status USB_Drive::do_write_blocks(uint32_t block, uint32_t num_blocks, const void* buffer)
{
    TRY(SCSI::send_write_10(msd, block, num_blocks, FAT_SECTOR_SIZE, buffer));
    return Status::success();
}
