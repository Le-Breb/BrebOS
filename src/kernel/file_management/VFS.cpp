#include "VFS.h"
#include "FAT.h"
#include "InodeCache.h"
#include <kstring.h>

#include "../core/fb.h"
#include "../processes/scheduler.h"
#include "../utils/comparison.h"
#include <errno.h>
#include <fcntl.h>

#include "Disk.h"
#include "USB/SCSI.h"
#include "USB/USB.h"
#include "USB/xHCI.h"
#include "ATA.h"
#include "../utils/Path.h"

VFS::dentry_cache_t* VFS::dentries = nullptr;
VFS::dentry_cache_t* VFS::mount_points = nullptr;
SharedPointer<FileInterface> VFS::file_descriptors[MAX_FD] = {};
int VFS::lowest_free_fd = 0;

bool VFS::cached_dentry_equality::operator()(const dentry_cache_key& a, const dentry_cache_key& b) const
{
	if (a.parent != b.parent || a.name.len != b.name.len)
		return false;

	const FS* fs = a.parent ? a.parent->inode->fs : nullptr; // No parent: root
	return fs && fs->is_case_insensitive() ?
		a.name.equals_ignore_case(b.name) : !memcmp(a.name.ptr, b.name.ptr, a.name.len);
}

void VFS::init()
{
	ATA::init();
	xHCI::get_instance()->start();
	USB::enumerate_devices();
	display_ready_usb_devices();
	FS::init();

	InodeCache::init();
	dentries = new dentry_cache_t();
	mount_points = new dentry_cache_t();
	FS** main_fs = FS::fs_list->get(0);
	if (main_fs == nullptr)
		irrecoverable_error("Couldn't get main file system");
	mount_rootfs(*main_fs);

	// FS limit check
	if (FS::fs_list->size()/* + num_inodes*/ >= MAX_FS)
	{
		printf_error("Too many file systems (wtf that\'s a lot)");
		return;
	}

	// Mount devFSs
	string dev_fs_mount_path = "/dev/sdx";
	for (auto it = FS::block_devices->begin(); it != FS::block_devices->end(); ++it)
	{
		dev_fs_mount_path[7] = 'a' + (it - FS::block_devices->begin());
		mount(PathView::build(dev_fs_mount_path.c_str()).expect(), (*it)->get_inode()->fs);
	}

	// Mount other File Systems
	string fs_mount_path = "/mnt/X";
	if (FS::fs_list->size() > 1)
		for (auto it = ++FS::fs_list->begin(); it != FS::fs_list->end(); ++it)
		{
			fs_mount_path[5] = '0' + (it - FS::fs_list->begin());
			mount(PathView::build(fs_mount_path.c_str()).expect(), *it);
		}

	if (!add_to_path("/bin"))
		printf_error("Failed to add /bin to path");
}

void VFS::shutdown()
{
	delete mount_points;
	if (dentries) // May be nullptr if initialization did not run entirely
	{
		printf_info("Shutting down VFS, %u dentries still cached", dentries->size());
		for (uint i = 0; i < 10 && dentries->size(); i++)
			free_unused_dentry_cache_entries();
		printf_info("%u dentries still cached after cleanup", dentries->size());
	}
	delete dentries;
	InodeCache::shutdown();
}

SharedPointer<Dentry> VFS::touch(const char* pathname, const char* work_dir)
{
	PathView::Component file_name{};
	SharedPointer<Dentry> parent_dentry = WARN_TRY_OR(get_file_parent_dentry(pathname, file_name, work_dir), nullptr);
	if (!parent_dentry)
		return nullptr;

	// Trailing slash ("file/"): the target must be a directory, so it can't be created as a regular file.
	// file_name is the last component, so only trailing slashes can follow it
	if (file_name.ptr[file_name.len] == '/')
	{
		printf_error("%s: cannot create a regular file with a trailing slash", pathname);
		return nullptr;
	}

	if (Result<SharedPointer<Dentry>> existing_entry_res = browse_to(PathView(file_name.ptr, file_name.len), parent_dentry);
		existing_entry_res.is_ok())
		return std::move(existing_entry_res).expect();

	auto dentry_res = parent_dentry->inode->fs->touch(parent_dentry, file_name);
	auto dentry = WARN_TRY_OR_RETURN(dentry_res, nullptr);
	if (dentry)
		cache_dentry(dentry);
	return dentry;
}

int VFS::mkdir(const char* pathname)
{
	const PathView path(TRY_OR_RETURN(PathView::build(pathname), -EINVAL));
	int err = 0;
	create_dir(path, err);
	return err;
}

SharedPointer<Dentry> VFS::create_dir(const PathView& path, int& err)
{
#define create_dir_leave_with_error(e) {err = e; return nullptr;}
	if (!path.is_absolute())
		create_dir_leave_with_error(-EINVAL)

	// No parent for paths without components, i.e. "/"
	const std::optional<PathView> parent = path.parent();
	if (!parent)
		create_dir_leave_with_error(-EEXIST)

	// ~cd parent
	SharedPointer<Dentry> dentry = TRY_OR(browse_to(*parent, get_root_dentry()), nullptr);
	if (!dentry)
		create_dir_leave_with_error(-ENOENT)
	if (dentry->inode->type != Inode::Dir)
		create_dir_leave_with_error(-ENOTDIR)

	// Looked up without its trailing slashes, so that "file/" is found too
	const PathView::Component name = path.last();
	if (browse_to(PathView(name.ptr, name.len), dentry).is_ok())
		create_dir_leave_with_error(-EEXIST)

	auto dentry_res = dentry->inode->fs->mkdir(dentry, name);
	if (!dentry_res.warn_is_ok())
		create_dir_leave_with_error(-EIO)

	const SharedPointer<Dentry> new_dentry = std::move(dentry_res).expect();
	cache_dentry(new_dentry);
	return new_dentry;
}

SharedPointer<Dentry> VFS::get_or_create_dir(const PathView& path)
{
	if (const SharedPointer<Dentry> dentry = TRY_OR(browse_to(path, get_root_dentry()), nullptr))
		return dentry->inode->type == Inode::Dir ? dentry : nullptr;

	int err;
	return create_dir(path, err);
}

char* VFS::get_absolute_path(const char* path)
{
	if (!path)
		return nullptr;
	if (const auto dentry = WARN_TRY_OR_RETURN(browse_to(path), nullptr); dentry->inode->type != Inode::File)
	{
		printf_error("%s: not a file", path);
		return nullptr;
	}
	else
		return dentry->get_absolute_path();
}

void VFS::ls_printer(const Dentry& dentry)
{
	bool is_dir = dentry.inode->type == Inode::Dir;
	if (is_dir)
		FB::set_fg(FB_BROWN);
	else
		FB::set_fg(FB_MAGENTA);
	FB::write(dentry.name);
	if (is_dir)
		FB::putchar('/');
	FB::putchar('\n');
	FB::set_fg(FB_WHITE);
}

SharedPointer<Dentry> VFS::get_cached_dentry(const SharedPointer<Dentry>& parent, const PathView::Component& name)
{
	if (const auto it = dentries->find(dentry_cache_key{name, parent.get()}); it != dentries->end())
		return *it;
	return nullptr;
}

bool VFS::add_to_path(const char* path)
{
	if (TRY_OR_RETURN(browse_to(path), false)->inode->type != Inode::Dir)
		return false;

	return true;
}

Result<SharedPointer<Dentry>> VFS::browse_to(const PathView& path, const SharedPointer<Dentry>& starting_point)
{
	// Note: error messages print path.data(), the whole underlying string, as path may not be null terminated
	SharedPointer<Dentry> dentry = Dentry::follow_mount(starting_point);
	auto token = path.begin();
	const auto parent_of = [](const SharedPointer<Dentry>& d) { return d->parent ? d->parent : d; }; // /.. is / itself

	// Browse cached dentries as much as possible
	while (token != path.end())
	{
		const PathView::Component& name = *token;
		SharedPointer<Dentry> next_entry = name == "." ? dentry : name == ".." ? parent_of(dentry) : get_cached_dentry(dentry, name);
		if (!next_entry) //  Nothing found in cache
			break;

		if (next_entry->is_negative()) // We already know this path does not exist, exit
			return MAKE_ERR("%s: no such directory", path.data());


		dentry = Dentry::follow_mount(next_entry);
		++token;
		if (next_entry->inode->type != Inode::Dir) // Stop browsing if we hit a file's cached dentry
			break;
	}

	// Pure virtual node, cannot do anything there
	if (!dentry->inode->fs)
		return MAKE_ERR("%s targets full virtual Inode", path.data());

	// We browsed up to a file's cached dentry, but we haven't finished browsing (i.e., part of the path targets a file)
	if (token != path.end() && dentry->inode->type != Inode::Dir)
		return MAKE_ERR("%s: no such directory", path.data());

	// Full path cannot be fully browsed only using cached entries, now manually browse
	while (token != path.end())
	{
		if (dentry->inode->type != Inode::Dir)
			return MAKE_ERR("%s not a directory", path.data());

		const PathView::Component name = *token;
		SharedPointer<Dentry> next_entry = nullptr;
		if (name == ".")
			next_entry = dentry;
		else if (name == "..")
			next_entry = parent_of(dentry);
		else
		{
			// Ask the FS dentry belongs to, which changes when crossing a mount point
			next_entry = dentry->inode->fs->get_child_dentry(dentry, name);

			// Name does not exist: cache a negative dentry so that next lookups don't have to ask the FS again.
			// Note: get_child_dentry returning nullptr must only mean "not found", never an I/O error
			if (!next_entry)
			{
				if (!cache_dentry(SharedPointer<Dentry>(new Dentry(nullptr, dentry, name))))
					irrecoverable_error("Too many dentries");
				return MAKE_ERR("%s: no such file or directory", path.data());
			}
		}
		if (!next_entry)
			return MAKE_ERR("%s: no such directory", path.data());
		dentry = Dentry::follow_mount(next_entry);

		if (!cache_dentry(dentry))
			irrecoverable_error("Too many dentries");

		++token;
	}

	// A trailing slash requires the target to be a directory (POSIX ENOTDIR)
	if (path.must_be_dir() && dentry->inode->type != Inode::Dir)
		return MAKE_ERR("%s: not a directory", path.data());

	return make_ok(dentry);
}

Result<SharedPointer<Dentry>> VFS::browse_to(const char* pathname, const SharedPointer<Dentry>& starting_point)
{
	const PathView path = TRY(PathView::build(pathname));
	return browse_to(path, starting_point);
}

bool VFS::cache_dentry(const SharedPointer<Dentry>& dentry)
{
	if (const auto existing_entry = dentries->find(dentry); existing_entry != dentries->end())
	{
		const SharedPointer<Dentry> cached = *existing_entry;
		if (!cached->is_negative())
		{
			// Same object already cached (".", ".." or a mount root resolved by browse_to): nothing to do
			if (cached.get() == dentry.get())
				return true;
			// Two different dentries for the same name
			irrecoverable_error("%s: '%s' already has a different positive cached dentry", __func__, dentry->name);
		}

		// Cached as not existing, replace with whatever new entry says
		dentries->erase(cached);
	}

	if (dentries->size() == MAX_DENTRIES)
		free_unused_dentry_cache_entries();
	// No need to check for lowest_free_inode cause there is one or more dentry per inode,
	// ie there cannot have more inodes than dentries

	if (dentries->size() == MAX_DENTRIES)
		return false;

	dentries->emplace(dentry).expect(); // Should never throw since number of dentries is checked above

	return true;
}

void VFS::free_unused_dentry_cache_entries()
{
	for (auto it = dentries->begin(); it != dentries->end();)
	{
		if (it->use_count() == 1)
			it = dentries->erase(it);
		else
			++it;
	}

	// Inodes of the freed dentries may not be used anymore
	InodeCache::free_unused();
}

Result<SharedPointer<Dentry>> VFS::get_file_parent_dentry(const char* pathname, PathView::Component& file_name,
                                                          const char* work_dir)
{
	const bool is_path_abs = pathname && pathname[0] == '/';
	if (!is_path_abs && !work_dir)
		return MAKE_ERR("non absolute path '%s' without work dir", pathname);

	const PathView path = TRY(PathView::build(pathname));

	// No parent for paths without components, e.g. "/"
	const std::optional<PathView> parent = path.parent();
	if (!parent)
		return MAKE_ERR("invalid_path '%s'", pathname);

	file_name = path.last();

	// Relative paths are resolved from the work dir
	const SharedPointer<Dentry> start = is_path_abs ? get_root_dentry() : TRY_OR(browse_to(work_dir), nullptr);
	if (!start)
		return MAKE_ERR("%s: invalid work dir '%s'", pathname, work_dir);

	const SharedPointer<Dentry> dentry = TRY_OR(browse_to(*parent, start), nullptr);
	if (!dentry || dentry->inode->type != Inode::Dir)
		return MAKE_ERR("%s no such/not a directory", pathname);

	return make_ok(dentry);
}

Result<SharedPointer<Dentry>> VFS::get_file_dentry(const char* pathname, const char* work_dir)
{
	const bool is_path_abs = pathname && pathname[0] == '/';
	if (!pathname || (!is_path_abs && !work_dir))
		return MAKE_ERR("empty path or non absolute path without work dir");
	if (!strcmp("/", pathname))
		return make_ok(get_root_dentry());

	// Absolute: browse to the parent, then its last component. Relative: browse the whole path from the work dir
	PathView::Component file_name{};
	const SharedPointer<Dentry> parent_dentry = TRY(is_path_abs ?
		get_file_parent_dentry(pathname, file_name) : browse_to(work_dir));
	if (!is_path_abs)
		return browse_to(pathname, parent_dentry);

	// file_name is the last component, so up to the end of pathname there are only its trailing slashes, if any.
	// Keeping them preserves the trailing slash => must be a directory check
	return browse_to(PathView(file_name.ptr, strlen(file_name.ptr)), parent_dentry);
}

Result<SharedPointer<Dentry>> VFS::browse_to(const char* path)
{
	// Absolute path
	if (path[0] == '/')
		return browse_to(path, get_root_dentry());
	// Relative path
	if (Scheduler::get_running_process()) // Ensure we're in a process
		if (const auto work_dir = Scheduler::get_running_process()->get_work_dir()) // Ensure there's a wd (ie not in kernel)
			if (auto work_dir_dentry = browse_to(work_dir); work_dir_dentry.is_ok()) // Get wd
				return browse_to(path, std::move(work_dir_dentry).expect());

	return MAKE_ERR("'%s': not such file or directory", path);
}

void* VFS::load_file(const char* path, uint64_t offset, uint length)
{
	if (!path)
		return nullptr;

	if (const SharedPointer<Dentry> dentry = WARN_TRY_OR_RETURN(browse_to(path), nullptr); dentry->inode->type != Inode::File)
	{
		printf_error("%s: no such file", path);
		return nullptr;
	}
	else return load_file(dentry->inode.get(), offset, length);
}

void* VFS::load_file(Inode* inode, uint64_t offset, uint length)
{
	if (!inode)
		return nullptr;

	const uint64_t bytes_to_load = length ? min((uint64_t)length, inode->size) : inode->size;
	if (bytes_to_load > UINT32_MAX)
	{
		printf_error("%s: file of %llu bytes does not fit in memory", __func__, bytes_to_load);
		return nullptr;
	}
	const uint l = (uint)bytes_to_load;
	char* buf = new char[l ? l : 1]; // Dummy buffer for an empty file

	// Read through the page cache, which may be more up to date than the disk
	if (!inode->read_cached(buf, offset, l).warn_is_ok())
	{
		delete[] buf;
		return nullptr;
	}

	return buf;
}

int VFS::read(int fd, uint length, void* buf)
{
	while (true)
	{
		int waited_fd;
		{
			// Must be released before waiting: if a signal kills us meanwhile, our stack is never unwound and the
			// reference would leak
			const auto f = file_descriptors[fd];
			if (!f)
				return -EBADF; // fd not open
			if (!f->is_readable())
				return -EBADF;

			const int status = f->read(buf, length);
			waited_fd = f->get_write_fd();

			if (length == 0 || status != 0 || !f->should_wait_for_data_on_read())
			{
				if (status > 0 && waited_fd != -1)
					Scheduler::wake_up_rw_waiting_processes(fd, waited_fd);
				return status;
			}
		}

		Scheduler::do_rw_wait(Scheduler::get_running_process_pid(), waited_fd);
	}
}

int VFS::write(int fd, void* buf, uint count)
{
	while (true)
	{
		int waited_fd;
		{
			// Must be released before waiting, see read
			const auto f = file_descriptors[fd];
			if (!f)
				return -EBADF; // fd not open
			if (!f->is_writable())
				return -EBADF;

			const int status = f->write(buf, count);
			if (status == -EPIPE)
				Scheduler::get_running_process()->kill(SIGPIPE);
			waited_fd = f->get_read_fd();

			if (count == 0 || status != 0 || !f->should_wait_for_data_on_write())
			{
				if (status > 0 && waited_fd != -1)
					Scheduler::wake_up_rw_waiting_processes(fd, waited_fd);
				return status;
			}
		}

		Scheduler::do_rw_wait(Scheduler::get_running_process_pid(), waited_fd);
	}
}

int VFS::close(int fd)
{
	auto f = file_descriptors[fd];
	if (f == nullptr)
		return -EBADF; // File descriptor not found

	if (f->rc == 0)
	{
		const int write_fd = f->get_write_fd();
		const int read_fd = f->get_read_fd();
		file_descriptors[fd] = nullptr;
		lowest_free_fd = min(lowest_free_fd, fd);
		if (write_fd != -1 && read_fd != -1)
			// Processes wait on the opposite end's fd, i.e. the one being closed
			Scheduler::wake_up_rw_waiting_processes(fd, fd == write_fd ? read_fd : write_fd);
	}

	return 0; // Success
}

static constexpr int open_supported_flags = O_RDONLY | O_RDWR | O_WRONLY | O_TRUNC | O_CREAT | O_SYNC | O_APPEND;

FileInterface* VFS::open_file(const char* pathname, int flags, mode_t mode, int& err, const char* work_dir)
{
	SharedPointer<Dentry> dentry = TRY_OR(get_file_dentry(pathname, work_dir), nullptr);
	if (!dentry)
	{
		if (!(flags & O_CREAT))
		{
			err = -ENOENT; // File not found
			return nullptr;
		}
		if (const int flags_check = flags & ~open_supported_flags) // Check before creating the file
		{
			printf_warn("Open called with the following unsupported flags: 0x%x", flags_check);
			err = -EINVAL;
			return nullptr;
		}
		dentry = touch(pathname, work_dir);
		if (!dentry)
		{
			err = -EACCES;
			return nullptr;
		}
	}

	return open_file(dentry, flags, mode, err);
}

FileInterface* VFS::open_file(const SharedPointer<Dentry>& dentry, int flags, mode_t mode, int& err)
{
#define open_file_leave_with_error(e) { lowest_free_fd=min((int)lowest_free_fd, system_fd); err = e; return nullptr;}

	const int system_fd = get_free_fd();
	if (system_fd == -1)
		open_file_leave_with_error(-ENFILE) // No free file descriptors

	if (const int flags_check = flags & ~open_supported_flags)
	{
		printf_warn("Open called with the following unsupported flags: 0x%x", flags_check);
		open_file_leave_with_error(-EINVAL);
	}

	if ((flags & O_CREAT || flags & O_TMPFILE) && mode != 0777)
		printf_warn("Open called on '%s' with the following unsupported mode: 0%o. File will be opened, "
			  "but with 0777 mode", dentry->get_absolute_path_tmp().c_str(), mode);

	const SharedPointer<Inode> inode = Dentry::follow_mount(dentry)->inode;

	// Block devices are read-only: writing to them would corrupt the file system they hold
	if (inode->type == Inode::BlockDev && flags & (O_WRONLY | O_RDWR | O_TRUNC))
		open_file_leave_with_error(-EACCES)

	// Directories can't be opened for writing (this also prevents truncating them)
	if (inode->type == Inode::Dir && (flags & O_WRONLY || flags & O_RDWR))
		open_file_leave_with_error(-EISDIR)

	// Truncate file if asked and permitted by flags
	if (flags & O_TRUNC && (flags & O_WRONLY || flags & O_RDWR))
		if (!resize(inode.get(), 0))
			open_file_leave_with_error(-EIO) // IO error (I did not check if this whether it's man compliant)
	file_descriptors[system_fd] = SharedPointer<FileInterface>(new File(system_fd, flags, 0, inode));

	return file_descriptors[system_fd].get();
}

FileInterface* VFS::open_tty(TTY::Target target, int& err)
{
#define leave_with_error(e) {err = e; return nullptr;}
	int sys_fd = get_free_fd();
	if (sys_fd == -1)
		leave_with_error(-EMFILE); // No more FDs available

	return (file_descriptors[sys_fd] = SharedPointer<FileInterface>(new TTY(sys_fd, O_RDWR, target))).get();
}


off_t VFS::lseek(int fd, off_t offset, int whence)
{
	// Check if fd is valid
	auto f = file_descriptors[fd];
	if (f == nullptr)
		return -EBADF; // File descriptor not found

	return f->lseek(offset, whence);
}

int VFS::fstat(int fd, struct stat* statbuf)
{
	// Check if fd is valid
	auto f = file_descriptors[fd];
	if (f == nullptr)
		return -EBADF; // File descriptor not found

	return f->fstat(statbuf);
}

bool VFS::resize(Inode* inode, uint64_t new_size)
{
	const uint64_t old_size = inode->size; // Updated by the FS
	if (!inode->fs->resize(inode, new_size).warn_is_ok())
		return false;

	if (new_size < old_size)
		inode->truncate_cached_pages(new_size);

	return true;
}

int VFS::pipe(int pipefd[2])
{
	int rfd = get_free_fd();
	if (rfd == -1)
		return -ENFILE; // No more free FD
	int wfd = get_free_fd();
	if (wfd == -1)
	{
		lowest_free_fd = min(rfd, lowest_free_fd);
		return -ENFILE;
	}
	Pipe* pipes[2];
	Pipe::create_pipe(rfd, wfd, 0, pipes);
	pipefd[0] = pipes[0]->fd;
	pipefd[1] = pipes[1]->fd;
	file_descriptors[rfd] = SharedPointer<FileInterface>(pipes[0]);
	file_descriptors[wfd] = SharedPointer<FileInterface>(pipes[1]);

	return 0;
}

int VFS::isatty(int fd)
{
	if (fd >= MAX_FD)
		return -EBADF;
	const auto& sys_fd = file_descriptors[fd];
	if (sys_fd == nullptr)
		return -EBADF;

	if (sys_fd->type == FileInterface::TTY)
		return 0;

	return -ENOTTY;
}

int VFS::getdents(int fd, void* buffer, size_t max_size, size_t* bytes_read)
{
	const auto sys_fd = file_descriptors[fd];
	if (sys_fd == nullptr)
		return -EBADF;

	if (sys_fd->type != FileInterface::File)
		return -ENOTDIR;

	const auto dir = (File*)sys_fd.get();
	if (dir->inode->type != Inode::Dir)
		return -ENOTDIR;

	if (!dir->inode->fs->getdents(dir->inode.get(), buffer, max_size, bytes_read, sys_fd->offset).warn_is_ok())
		return -EIO;

	return 0;
}

int VFS::get_free_fd()
{
	for (size_t i = lowest_free_fd; i < MAX_FD; ++i)
	{
		if (file_descriptors[i] == nullptr)
		{
			lowest_free_fd = i + 1;
			while (lowest_free_fd < MAX_FD && file_descriptors[lowest_free_fd] != nullptr)
				lowest_free_fd++;
			return (int)i;
		}
	}

	return -1; // No free file descriptor
}

template <typename Container, typename Key>
static auto find_expect(const Container& container, const Key& key, const char* format, ...)
{
	auto it = container.find(key);
	if (it == container.end())
	{
		va_list list;
		va_start(list, format);
		irrecoverable_error_aux(format, list);
	}

	return *it;
}

SharedPointer<Dentry> VFS::get_root_dentry()
{
	return find_expect(*dentries, dentry_cache_key{"/", nullptr}, "%s: couldn't find root", __func__);
}

/**
 * Prints a byte count in the largest unit that keeps it >= 1, with one decimal place.
 * Stays in integer arithmetic as the kernel's printf has no floating point conversion.
 */
static void print_capacity(uint64_t bytes)
{
	static const char* units[] = {"B", "KB", "MB", "GB", "TB"};
	constexpr size_t last_unit = sizeof(units) / sizeof(*units) - 1;

	size_t unit = 0;
	uint64_t scaled = bytes;
	uint64_t remainder = 0; // Whatever the last division dropped, used for the decimal place

	while (scaled >= 1024 && unit < last_unit)
	{
		remainder = scaled % 1024;
		scaled /= 1024;
		unit++;
	}

	if (unit == 0)
		printf("%llu %s", scaled, units[unit]);
	else
		printf("%llu.%llu %s", scaled, remainder * 10 / 1024, units[unit]);
}

void VFS::display_ready_usb_devices()
{
	for (const auto& msd : USB::get_mass_storage_devices())
	{
		const auto [last_lba, block_length] = SCSI::send_read_capacity_10(&msd).expect();

		// 64-bit: both operands are 32 bit, so the product overflows for any device >= 4GB.
		// last_lba is the address of the last block, hence the +1 to get a block count.
		const uint64_t device_capacity = ((uint64_t)last_lba + 1) * block_length;
		printf(" USB drive ");
		FB::set_fg(FB_LIGHTMAGENTA);
		printf("%i", msd.device->get_slot());
		FB::set_fg(FB_WHITE);
		printf(": Mass Storage ");
		print_capacity(device_capacity);
		printf(" - ");
		FB::set_fg(FB_LIGHTRED);
		printf("%s %s\n", msd.manufacturer_name, msd.product_name);
		FB::set_fg(FB_WHITE);
	}
}

bool VFS::mount(const PathView& mount_path, FS* fs)
{
	const std::optional<PathView> dir_path = mount_path.parent();
	if (!dir_path)
		return false;

	const SharedPointer<Dentry> parent_dentry = get_or_create_dir(dir_path.value());
	if (!parent_dentry)
		irrecoverable_error("%s: mkdir '%s' failed", __PRETTY_FUNCTION__, dir_path->data());
	if (!get_or_create_dir(mount_path))
		irrecoverable_error("%s: mkdir '%s' failed", __PRETTY_FUNCTION__, mount_path.data());

	// Get and register FS root
	const auto fs_root = fs->get_root_node();
	SharedPointer<Dentry> d(new Dentry(fs_root, parent_dentry, mount_path.last()));

	// If there's a cached (positive) dentry at that path, update it
	SharedPointer<Dentry> cached = get_cached_dentry(parent_dentry, mount_path.last());
	if (cached && !cached->is_negative())
		cached->mount_at(d);
	// Otherwise, insert new dentry in cache. cache_dentry replaces a negative dentry at that path, if any
	else
	{
		if (!cache_dentry(d))
			return false;
		cached = d;
	}

	// Keep the cached dentry alive: evicting it would lose the mount. If it is not d, it owns d through mount_pointer
	if (!mount_points->emplace(cached).is_ok())
		irrecoverable_error("%s: cannot mount as mount_points is full! (%u elements)", __PRETTY_FUNCTION__, mount_points->size());

	return true;
}

bool VFS::mount_rootfs(FS* fs)
{
	if (dentries->contains(dentry_cache_key{"/", nullptr}))
		return false;

	// Compute mount point
	char mount_point[] = {'/', '\0'};

	// Get and register FS root
	SharedPointer<Inode> n = fs->get_root_node();
	SharedPointer<Dentry> null_parent = {nullptr};
	SharedPointer<Dentry> d(new Dentry(n, null_parent, mount_point));

	if (!cache_dentry(d))
		return false;
	if (!mount_points->emplace(d).is_ok())
		irrecoverable_error("%s: failed to mount rootfs as mount_points is full! (%u elements)", __PRETTY_FUNCTION__, mount_points->size());

	return true;
}
