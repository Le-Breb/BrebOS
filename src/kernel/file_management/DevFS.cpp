#include "DevFS.h"

#include "superblock.h"

Status DevFS::load_file_to_buf(void* buf, Inode* inode, uint offset, uint length, uint& loaded_bytes)
{
    return dev->get_inode()->superblock->get_fs()->load_file_to_buf(buf, inode, offset, length, loaded_bytes);
}

Status DevFS::write_buf_to_file(Inode* inode, const void* buf, uint length, uint offset)
{
    return dev->get_inode()->superblock->get_fs()->write_buf_to_file(inode, buf, length, offset);
}

SharedPointer<Inode> DevFS::get_root_node()
{
    return dev->get_inode()->superblock->get_fs()->get_root_node();
}
