#include "InodeCache.h"

#include "../utils/Hash.h"

InodeCache::inode_set_t* InodeCache::inodes = nullptr;

uint32_t InodeCache::inode_hash::operator()(const inode_key& key) const
{
	return fnv_32a_buf(&key.id, sizeof(key.id), fnv_32a_buf(&key.superblock, sizeof(key.superblock), FNV1A_32_INIT));
}

void InodeCache::init()
{
	inodes = new inode_set_t();
}

void InodeCache::shutdown()
{
	delete inodes; // May be nullptr if initialization did not run entirely
	inodes = nullptr;
}

SharedPointer<Inode> InodeCache::find(const Superblock* superblock, ino_t id)
{
	const inode_set_t& set = *inodes;
	if (const auto it = set.find(inode_key{superblock, id}); it != set.end())
		return *it;
	return nullptr;
}

Status InodeCache::add(const SharedPointer<Inode>& inode)
{
	if (inodes->is_full())
		free_unused();

	return inodes->emplace(inode);
}

void InodeCache::free_unused()
{
	for (auto it = inodes->begin(); it != inodes->end();)
	{
		if (it->use_count() == 1)
			it = inodes->erase(it);
		else
			++it;
	}
}
