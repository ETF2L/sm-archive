/* Copyright 2026 ETF2L Contributors, Dave
 *
 * The file system calls on Linux. */
#include "fs.h"
#include "paths.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <stdio.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace smarchive {

namespace fs {

namespace {

constexpr mode_t kDirectoryMode = 0775;
constexpr mode_t kFileMode = 0664;
constexpr mode_t kExecutableMode = 0775;
/* As fopen() creates files: read and write for all, less the umask. */
constexpr mode_t kTempFileMode = 0666;
constexpr int kExecutableBits = 0111;

/* Whether a failed creation met another job's sweep: something was in the
 * way, or a directory vanished meanwhile. */
bool IsRaceError(int error)
{
	return error == EEXIST || error == ENOENT;
}

/* Whether path still names the file or directory open at descriptor: a
 * job may have deleted it and created its own there since it was opened. */
bool IsStillAt(int descriptor, const std::string &path)
{
	struct stat opened, named;
	return fstat(descriptor, &opened) == 0 && lstat(path.c_str(), &named) == 0 && opened.st_dev == named.st_dev &&
	       opened.st_ino == named.st_ino;
}

/* Opens what is at path and locks it, as a job deleting it holds it; -1
 * when it cannot be opened, a running job holds it or path names something
 * else by the time it is locked. */
int LockAbandoned(const std::string &path)
{
	int descriptor = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (descriptor < 0)
		return -1;
	if (flock(descriptor, LOCK_EX | LOCK_NB) == 0 && IsStillAt(descriptor, path))
		return descriptor;
	close(descriptor);
	return -1;
}

int RemoveOne(const char *path, const struct stat *, int type, struct FTW *)
{
	if (type == FTW_DP)
		rmdir(path);
	else
		unlink(path);
	return 0;
}

/* Locks the file or directory open at descriptor, which this job just
 * created at path; on success the lock is kept on a duplicate of
 * descriptor, so it outlives the caller's close. */
CreateResult LockCreated(int descriptor, const std::string &path, int &lockDescriptor)
{
	lockDescriptor = -1;
	if (flock(descriptor, LOCK_EX | LOCK_NB) != 0)
		return CreateResult::Held;
	if (IsStillAt(descriptor, path))
		lockDescriptor = fcntl(descriptor, F_DUPFD_CLOEXEC, 0);
	if (lockDescriptor >= 0)
		return CreateResult::Created;
	flock(descriptor, LOCK_UN);
	return CreateResult::Raced;
}

RenameResult RenameReplacing(const std::string &from, const std::string &to)
{
	return rename(from.c_str(), to.c_str()) == 0 ? RenameResult::Renamed : RenameResult::Failed;
}

RenameResult RenameIfAbsent(const std::string &from, const std::string &to)
{
	if (renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0)
		return RenameResult::Renamed;
	if (errno == EEXIST)
		return RenameResult::TargetExists;
	if (errno != EINVAL && errno != ENOSYS)
		return RenameResult::Failed;

	/* A file system without RENAME_NOREPLACE: link() refuses an existing
	 * target for files; for a directory, rename() refuses a non-empty one
	 * and the check before it covers the rest. */
	struct stat info;
	if (lstat(from.c_str(), &info) != 0)
		return RenameResult::Failed;
	if (!S_ISDIR(info.st_mode)) {
		if (link(from.c_str(), to.c_str()) != 0)
			return errno == EEXIST ? RenameResult::TargetExists : RenameResult::Failed;
		unlink(from.c_str());
		return RenameResult::Renamed;
	}
	if (Exists(to))
		return RenameResult::TargetExists;
	return rename(from.c_str(), to.c_str()) == 0 ? RenameResult::Renamed : RenameResult::Failed;
}

void SetTimesAt(int descriptor, const char *path, int64_t mtime)
{
	if (mtime == 0)
		return;
	time_t seconds = static_cast<time_t>(mtime);
	struct timespec times[2] = {{seconds, 0}, {seconds, 0}};
	if (descriptor >= 0)
		futimens(descriptor, times);
	else
		utimensat(AT_FDCWD, path, times, AT_SYMLINK_NOFOLLOW);
}

} // namespace

bool Exists(const std::string &path)
{
	struct stat info;
	return lstat(path.c_str(), &info) == 0;
}

bool IsDirectory(const std::string &path)
{
	struct stat info;
	return stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
}

bool CreateDirectories(const std::string &path)
{
	if (path.empty() || IsDirectory(path))
		return true;
	if (!CreateDirectories(ParentOf(path)))
		return false;
	return mkdir(path.c_str(), kDirectoryMode) == 0 || (errno == EEXIST && IsDirectory(path));
}

void RemoveTree(const std::string &path)
{
	struct stat info;
	if (lstat(path.c_str(), &info) != 0)
		return;
	if (!S_ISDIR(info.st_mode)) {
		unlink(path.c_str());
		return;
	}
	constexpr int kOpenDirectories = 16;
	nftw(path.c_str(), RemoveOne, kOpenDirectories, FTW_DEPTH | FTW_PHYS | FTW_MOUNT);
}

UniqueFile OpenForReading(const std::string &path)
{
	return UniqueFile(fopen(path.c_str(), "rb"));
}

int64_t SizeOf(FILE *file)
{
	struct stat info;
	if (fstat(fileno(file), &info) != 0)
		return -1;
	return static_cast<int64_t>(info.st_size);
}

bool Seek(FILE *file, int64_t offset, int whence)
{
	return fseeko(file, static_cast<off_t>(offset), whence) == 0;
}

int64_t Tell(FILE *file)
{
	return static_cast<int64_t>(ftello(file));
}

UniqueFile CreateNewFile(const std::string &path, bool isExecutable)
{
	mode_t mode = isExecutable ? kExecutableMode : kFileMode;
	int descriptor = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
	if (descriptor < 0)
		return UniqueFile();
	UniqueFile file(fdopen(descriptor, "wb"));
	if (!file)
		close(descriptor);
	return file;
}

void SetModifiedTime(FILE *file, int64_t mtime)
{
	SetTimesAt(fileno(file), nullptr, mtime);
}

void SetModifiedTime(const std::string &path, int64_t mtime)
{
	SetTimesAt(-1, path.c_str(), mtime);
}

bool CreateSymlink(const std::string &target, const std::string &path)
{
	return symlink(target.c_str(), path.c_str()) == 0;
}

bool CreateHardlink(const std::string &existing, const std::string &path)
{
	return link(existing.c_str(), path.c_str()) == 0;
}

bool Inspect(const std::string &path, EntryInfo &info)
{
	struct stat status;
	if (lstat(path.c_str(), &status) != 0)
		return false;
	if (S_ISREG(status.st_mode))
		info.kind = EntryKind::File;
	else if (S_ISDIR(status.st_mode))
		info.kind = EntryKind::Directory;
	else if (S_ISLNK(status.st_mode))
		info.kind = EntryKind::Symlink;
	else
		info.kind = EntryKind::Other;
	info.size = static_cast<int64_t>(status.st_size);
	info.mtime = static_cast<int64_t>(status.st_mtime);
	info.isExecutable = (status.st_mode & kExecutableBits) != 0;
	return true;
}

bool ListDirectory(const std::string &path, std::vector<std::string> &names)
{
	DIR *directory = opendir(path.c_str());
	if (!directory)
		return false;
	while (struct dirent *entry = readdir(directory)) {
		std::string name = entry->d_name;
		if (name != "." && name != "..")
			names.push_back(std::move(name));
	}
	closedir(directory);
	return true;
}

TempLock::~TempLock()
{
	Release();
}

void TempLock::Release()
{
	if (m_descriptor >= 0)
		close(m_descriptor);
	m_descriptor = -1;
	m_path.clear();
}

bool TempLock::Hold(const std::string &path)
{
	Release();
	int descriptor = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (descriptor < 0)
		return false;
	bool isTaken = LockCreated(descriptor, path, m_descriptor) == CreateResult::Created;
	close(descriptor);
	if (isTaken)
		m_path = path;
	return isTaken;
}

RenameResult TempLock::Publish(const std::string &target, bool isReplacing)
{
	RenameResult result = isReplacing ? RenameReplacing(m_path, target) : RenameIfAbsent(m_path, target);
	if (result == RenameResult::Renamed)
		Release();
	return result;
}

void TempLock::Delete()
{
	if (m_descriptor >= 0)
		RemoveTree(m_path);
	Release();
}

CreateResult CreateLockedFile(const std::string &path, TempLock &lock, UniqueFile &file, CreatedHook onCreated)
{
	lock.Release();
	int descriptor = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, kTempFileMode);
	if (descriptor < 0)
		return IsRaceError(errno) ? CreateResult::Raced : CreateResult::Failed;
	if (onCreated)
		onCreated(path);
	CreateResult locked = LockCreated(descriptor, path, lock.m_descriptor);
	if (locked != CreateResult::Created) {
		close(descriptor);
		return locked;
	}
	lock.m_path = path;
	file.reset(fdopen(descriptor, "wb"));
	if (file)
		return CreateResult::Created;
	close(descriptor);
	/* Locked, so the path is still this job's. */
	lock.Delete();
	return CreateResult::Failed;
}

CreateResult CreateLockedDirectory(const std::string &path, TempLock &lock, CreatedHook onCreated)
{
	lock.Release();
	if (mkdir(path.c_str(), kDirectoryMode) != 0)
		return IsRaceError(errno) ? CreateResult::Raced : CreateResult::Failed;
	int descriptor = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (descriptor < 0) {
		/* Not left behind unlocked; the failure is the open's. */
		int openError = errno;
		rmdir(path.c_str());
		return IsRaceError(openError) ? CreateResult::Raced : CreateResult::Failed;
	}
	if (onCreated)
		onCreated(path);
	CreateResult locked = LockCreated(descriptor, path, lock.m_descriptor);
	close(descriptor);
	if (locked == CreateResult::Created)
		lock.m_path = path;
	return locked;
}

bool RemoveIfAbandoned(const std::string &path)
{
	struct stat info;
	if (lstat(path.c_str(), &info) != 0)
		return true;
	if (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) {
		RemoveTree(path);
		return !Exists(path);
	}
	/* Held while deleting, so no job takes it meanwhile. */
	int descriptor = LockAbandoned(path);
	if (descriptor < 0)
		return false;
	RemoveTree(path);
	close(descriptor);
	return !Exists(path);
}

bool RemoveAbandonedFile(const std::string &path)
{
	struct stat info;
	if (lstat(path.c_str(), &info) != 0)
		return true;
	if (S_ISLNK(info.st_mode))
		return unlink(path.c_str()) == 0 || errno == ENOENT;
	if (!S_ISREG(info.st_mode))
		return false;
	/* Held while deleting, so no job takes it meanwhile. */
	int descriptor = LockAbandoned(path);
	if (descriptor < 0)
		return false;
	struct stat opened;
	bool isRemoved = fstat(descriptor, &opened) == 0 && S_ISREG(opened.st_mode) &&
	                 (unlink(path.c_str()) == 0 || errno == ENOENT);
	close(descriptor);
	return isRemoved;
}

} // namespace fs

} // namespace smarchive
