#include "FS.h"

#include "ATA_Drive.h"
#include "Disk.h"
#include "FAT.h"
#include "USB_Drive.h"
#include "../../../bootloader/ATA.h"
#include "USB/SCSI.h"
#include "USB/USB.h"

FS::FS(blksize_t block_size, BlockDevice* dev) : dev(dev), block_size(block_size)
{
}

bool FS::enumerate_block_device(BlockDevice* block_device)
{
	bool device_used = false;

	auto partitionning_info_res = Disk::get_partitioning_info(block_device);
	if (!partitionning_info_res.is_ok())
	{
		printf_warn("Failed to get disk info for USB device %u:%u. Excluding it of FS enumeration. Reason: %s",
				   block_device->get_major(), block_device->get_minor(), partitionning_info_res.err_msg());
		return false;
	}

	const auto [partition_scheme, partitions] = std::move(partitionning_info_res).expect();
	for (const auto partition : partitions)
	{
		if (auto FAT = FAT::from_block_device(block_device, partition.lba_first); FAT.is_ok())
		{
			// No error occurred, but we still need to check whether something was returned: maybe this is not a FAT FS
			if (const auto fs = std::move(FAT).expect())
			{
				fs_list->add(fs);
				device_used = true;
			}
		}
		else // Error occurred while parsing FAT FS
			printf_warn("Failed to parse FAT file system on device %u:%u partition starting at LBA %u. Excluding it of FS enumeration. Reason: %s",
						block_device->get_major(), block_device->get_minor(), partition.lba_first, FAT.err_msg());
	}

	block_devices->add(block_device);

	return device_used;
}

FS::~FS()
{
}

SharedPointer<Dentry> FS::get_child_dentry(SharedPointer<Dentry>&, const PathView::Component&)
{
	return nullptr; // Not found
}

Result<SharedPointer<Dentry>> FS::touch(SharedPointer<Dentry>&, const PathView::Component&)
{
	return MAKE_ERR("file creation not supported by this file system");
}

Result<SharedPointer<Dentry>> FS::mkdir(SharedPointer<Dentry>&, const PathView::Component&)
{
	return MAKE_ERR("directory creation not supported by this file system");
}

Status FS::getdents(Inode*, void*, size_t, size_t*, uint64_t&)
{
	return MAKE_ERR("directory listing not supported by this file system");
}

Status FS::resize(Inode*, uint64_t)
{
	return MAKE_ERR("resize not supported by this file system");
}

list<FS*>* FS::fs_list = nullptr;
list<BlockDevice*>* FS::block_devices = nullptr;

void FS::init()
{
	fs_list = new list<FS*>();
	block_devices = new list<BlockDevice*>();

	uint num_usb_drives = 0;
	for (auto& usb_device : USB::get_mass_storage_devices())
	{
		auto read_cap_res = SCSI::send_read_capacity_10(&usb_device);
		if (!read_cap_res.is_ok())
		{
			printf_warn("Failed to get capacity for USB device %u:%u. Excluding it of FS enumeration. Reason: %s",
						usb_device.device->get_slot(), usb_device.interface_number, read_cap_res.err_msg());
			continue;
		}
		const auto [last_lba, block_length] = std::move(read_cap_res).expect();
		if (block_length != FAT_SECTOR_SIZE)
		{
			printf_warn("USB device %u:%u has unsupported %u-byte blocks. Excluding it of FS enumeration",
						usb_device.device->get_slot(), usb_device.interface_number, block_length);
			continue;
		}
		const uint64_t total_size = (static_cast<uint64_t>(last_lba) + 1) * block_length;
		const auto usb_dev = new USB_Drive(
									FAT_SECTOR_SIZE,
										MKDEV(DEV_USB_MASS_STORAGE_MAJOR, num_usb_drives++),
										    total_size,
										    &usb_device);
		if (!enumerate_block_device(usb_dev))
			delete usb_dev;
	}

	for (uint i = 0; i < 4; ++i)
	{
		const auto total_size = ATA::get_drive_size(i);
		if (total_size == 0)
			continue; // Drive not found, skip
		const auto ata_dev = new ATA_Drive(FAT_SECTOR_SIZE, MKDEV(DEV_ATA_PRIMARY_MASTER_MAJOR, i), total_size, i);
		if (!enumerate_block_device(ata_dev))
			delete ata_dev;
	}
}

blksize_t FS::get_block_size() const
{
	return block_size;
}

BlockDevice* FS::get_device() const
{
	return dev;
}
