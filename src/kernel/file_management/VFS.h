#ifndef BREBOS_VFS_H
#define BREBOS_VFS_H

#include "dentry.h"
#include "../utils/shared_pointer.h"

#define MAX_FS 10
#define MAX_OPEN_FILES 100
#define MAX_DENTRIES 256
#define MAX_FD 100
#define MAX_FD_PER_PROCESS 20

#include "FileInterface.h"
#include "FS.h"
#include "../utils/UnorderedSet.h"
#include "../utils/Path.h"

/**
 * Virtual File System. \n
 * This is an abstraction layer of physical file systems. All kernel file operations
 * are performed through this unified interface. That way, hardware specific implementation details
 * are hidden. Those details are implemented by device drivers. They have to inherit from the abstract FS
 * class, which unifies file systems representation and is at the core of the VFS routines.
 */
class VFS
{
public:
	static SharedPointer<FileInterface> file_descriptors[MAX_FD];
private:
	struct dentry_cache_key
	{
		const PathView::Component name; // Not null terminated
		Dentry* parent;

		dentry_cache_key(const PathView::Component& name, Dentry* parent) : name(name), parent(parent) {}
		dentry_cache_key(const char* name, Dentry* parent) : name{name, strlen(name)}, parent(parent) {}
	};
	struct cached_dentry_equality
	{
		using is_transparent = void;

		// Names are compared as the parent's FS does
		bool operator()(const dentry_cache_key& a, const dentry_cache_key& b) const;
		bool operator()(const SharedPointer<Dentry>& a, const SharedPointer<Dentry>& b) const {return (*this)(dentry_cache_key(a->name, a->parent.get()), dentry_cache_key(b->name, b->parent.get()));}
		bool operator()(const dentry_cache_key& a, const SharedPointer<Dentry>& b)  const {return (*this)(a, dentry_cache_key(b->name, b->parent.get()));}
		bool operator()(const SharedPointer<Dentry>& a, const dentry_cache_key& b)  const {return (*this)(b, a);}
	};
	struct dentry_hash
	{
		using is_transparent = void;

		uint32_t operator()(const dentry_cache_key& key) const noexcept
		{
			// Always ignores case, so that names equal for a case insensitive FS have the same hash
			Fnv32_t hash = FNV1A_32_INIT;
			for (size_t i = 0; i < key.name.len; i++)
				hash = (hash ^ (uint8_t)ascii_to_lower(key.name.ptr[i])) * FNV_32_PRIME;
			return fnv_32a_buf(&key.parent, sizeof(key.parent), hash);
		}
		uint32_t operator()(const SharedPointer<Dentry>& val) const noexcept
		{
			return (*this)(dentry_cache_key(val->name, val->parent.get()));
		}
	};

	using dentry_cache_t = UnorderedSet<SharedPointer<Dentry>, MAX_DENTRIES, dentry_hash, cached_dentry_equality>;

	static dentry_cache_t* dentries;
	static dentry_cache_t* mount_points; // Mount point dentries, maintaining ref cout >=1 preventing cache evicition
	static int lowest_free_fd;

	/**
	 * Searches a dentry into cached ones
	 * @param parent parent of the looked after dentry
	 * @param name name of looked after dentry
	 * @return matching cached dentry, or nullptr if not found
	 */
	static SharedPointer<Dentry> get_cached_dentry(const SharedPointer<Dentry>& parent, const PathView::Component& name);

	static bool add_to_path(const char* path);

	static Result<SharedPointer<Dentry>> browse_to(const PathView& path, const SharedPointer<Dentry>& starting_point);

	static Result<SharedPointer<Dentry>> browse_to(const char* pathname, const SharedPointer<Dentry>& starting_point);

	static bool cache_dentry(const SharedPointer<Dentry>& dentry);

	static void free_unused_dentry_cache_entries();

	static Result<SharedPointer<Dentry>> get_file_dentry(const char* pathname, const char* work_dir);

	static void ls_printer(const Dentry& dentry);

	[[nodiscard]]
	static int get_free_fd();

	[[nodiscard]]
	static SharedPointer<Dentry> get_root_dentry();

	static void display_ready_usb_devices();

	/**
	 * @param err set to -errno on error, left untouched otherwise
	 * @return the new directory, nullptr on error
	 */
	static SharedPointer<Dentry> create_dir(const PathView& path, int& err);

	// Returns the directory at path, created if needed. nullptr on error, or if path is not a directory
	static SharedPointer<Dentry> get_or_create_dir(const PathView& path);
public:
	static void init();

	static void shutdown();

	/**
	 * @param work_dir Directory relative pathnames are resolved from. May be nullptr if pathname is absolute
	 */
	static SharedPointer<Dentry> touch(const char* pathname, const char* work_dir);

	/**
	 * Creates a directory
	 * @param pathname absolute path of the directory
	 * @return 0 on success, -errno on error (-EEXIST if anything already exists at that path)
	 */
	static int mkdir(const char* pathname);

	static char* get_absolute_path(const char* path);

	/**
	 * @param file_name Set to the last component of pathname. Points into pathname: valid as long as pathname is
	 * @param work_dir Directory relative pathnames are resolved from. May be nullptr if pathname is absolute
	 */
	static Result<SharedPointer<Dentry>> get_file_parent_dentry(const char* pathname, PathView::Component& file_name,
	                                                            const char* work_dir = nullptr);

	/**
	 * Mounts a file system at /mnt/FS_index
	 * @param mount_path
	 * @param fs File System to mount
	 * @return boolean indicating success state
	 */
	static bool mount(const PathView& mount_path, FS* fs);

	/**
	 * Mounts root file system at /
	 * @param fs Root File System
	 * @return boolean indicating success state
	 */
	static bool mount_rootfs(FS* fs);

	/**
	 * Browses file system to the folder located at path
	 * @param path path to browse to
	 * @return Dentry of folder at path, nullptr if something went wront
	 */
	static Result<SharedPointer<Dentry>> browse_to(const char* path);

	static void* load_file(const char* path, uint offset = 0, uint length = 0);

	static void* load_file(Inode* inode, uint offset = 0, uint length = 0);

	/**
	 * Reads data from a file descriptor
	 * @param fd file descriptor to read from
	 * @param length how many bytes to read
	 * @param buf buffer to read data into
	 * @return number of bytes read on success, -2 if fd not open, -3 if file type error, -4 if IO error
	 */
	static int read(int fd, uint length, void* buf);

	/**
	 *
	 * @param fd file descriptor to write to
	 * @param buf how many bytes to write
	 * @param count buffer to write the data from
	 * @return number of bytes written on success, -2 if fd not open, -3 if file type error, -4 if IO error
	 */
	static int write(int fd, void* buf, uint count);

	/**
	 * Closes a file descriptor
	 * @param fd file descriptor to close
	 * @return 0 on success, -2 if fd not open
	 */
	static int close(int fd);

	/**
	 * Opens a file
	 * @param pathname path of the file to open
	 * @param flags opening parameters
	 * @param mode mode bits used when creating a file
	 * @param err error code to return in case of failure
	 * @param work_dir working directory. Ignored if null
	 * @return the file descriptor on success, nullptr if an error occurred
	 */
	static FileInterface* open_file(const char* pathname, int flags, mode_t mode, int& err, const char* work_dir);

	/**
	 * Opens an existing file
	 * @param dentry dentry of the file to open, must not be null
	 * @param flags opening parameters
	 * @param mode mode bits used when creating a file
	 * @param err error code to return in case of failure
	 * @return the file descriptor on success, nullptr if an error occurred
	 */
	static FileInterface* open_file(const SharedPointer<Dentry>& dentry, int flags, mode_t mode, int& err);

	/**
	 * Opens a TTY
	 * @param target TTY to open
	 * @param err error code to return in case of failure
	 * @return the file descriptor on success, nullptr if an error occurred
	 */
	static FileInterface* open_tty(TTY::Target target, int& err);

	/**
	 * Seeks in a file descriptor
	 * @param fd file descriptor to seek in
	 * @param offset offset to seek to
	 * @param whence how to interpret the offset
	 * @return new offset on success, -2 if fd not open, -3 if whence is invalid or offset is invalid
	 */
	static int lseek(int fd, int offset, int whence);

	static int fstat(int fd, struct stat* statbuf);

	/**
	 * Resizes a file. Every resize of a file must go through this function, which keeps the page cache consistent
	 * when the file shrinks
	 * @param inode inode of the file to resize
	 * @param new_size new size of the file
	 * @return boolean indicating success of the operation
	 */
	static bool resize(Inode* inode, size_t new_size);

	/**
	 * Opens a pipe with the specified flags
	 * @param pipefd Open flags
	 * @return 0 on success, -errno on error
	 */
	static int pipe(int pipefd[2]);

	/**
	 * Checks whether a file descriptor designates a a TTY
	 * @param fd file descriptor to check
	 * @return 0 if fd is a TTY, -errno otherwise
	 */
	static int isatty(int fd);

	static int getdents(int fd, void *buffer, size_t max_size, size_t *bytes_read);
};


#endif //BREBOS_VFS_H
