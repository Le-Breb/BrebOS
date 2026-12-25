#pragma once
#include "FS.h"


class DevFS : public FS
{
public:
    DevFS(blksize_t block_size, BlockDevice* dev)
        : FS(block_size, dev)
    {
    }

    Status load_file_to_buf(void* buf, Inode* inode, uint64_t offset, uint length, uint& loaded_bytes) override;
    Status write_buf_to_file(Inode* inode, const void* buf, uint length, uint64_t offset) override;
    [[nodiscard]] SharedPointer<Inode> get_root_node() override;
};
