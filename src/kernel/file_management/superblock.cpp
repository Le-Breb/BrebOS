#include "superblock.h"

Superblock::Superblock(FS* fs) : fs(fs)
{
}

FS* Superblock::get_fs() const
{
	return fs;
}
