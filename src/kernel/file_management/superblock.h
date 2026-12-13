#ifndef BREBOS_SUPERBLOCK_H
#define BREBOS_SUPERBLOCK_H

#include <kstddef.h>
#include "FS.h"
#include <sys/stat.h>

// One per FS, created and destroyed by it
class Superblock
{
	friend FS;

	explicit Superblock(FS* fs);

	FS* fs;
public:
	[[nodiscard]] FS* get_fs() const;
};


#endif //BREBOS_SUPERBLOCK_H
