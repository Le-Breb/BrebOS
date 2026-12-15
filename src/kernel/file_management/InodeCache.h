#ifndef BREBOS_INODECACHE_H
#define BREBOS_INODECACHE_H

#include "inode.h"
#include "../utils/Status.h"
#include "../utils/UnorderedSet.h"
#include "../utils/shared_pointer.h"

#define MAX_INODES 512

/**
 * Known inodes of all file systems, identified by superblock and id. \n
 * A file must never have two inodes (each has its own page cache): file systems must look here before creating one.
 */
class InodeCache
{
	struct inode_key
	{
		const Superblock* superblock;
		ino_t id;
	};
	struct inode_equality
	{
		bool operator()(const SharedPointer<Inode>& a, const SharedPointer<Inode>& b) const {return a->superblock == b->superblock && a->id == b->id;}
		bool operator()(const SharedPointer<Inode>& a, const inode_key& b) const {return a->superblock == b.superblock && a->id == b.id;}
	};
	struct inode_hash
	{
		uint32_t operator()(const inode_key& key) const;
		uint32_t operator()(const SharedPointer<Inode>& val) const {return (*this)(inode_key{val->superblock, val->id});}
	};

	using inode_set_t = UnorderedSet<SharedPointer<Inode>, MAX_INODES, inode_hash, inode_equality>;

	static inode_set_t* inodes;

public:
	static void init();

	static void shutdown();

	// Returns the inode with this id, or nullptr if it is not cached
	static SharedPointer<Inode> find(const Superblock* superblock, ino_t id);

	// Adds an inode, which must not be cached already. Fails if the cache is full of inodes in use
	static Status add(const SharedPointer<Inode>& inode);

	// Frees inodes that are only referenced by the cache
	static void free_unused();
};


#endif //BREBOS_INODECACHE_H
