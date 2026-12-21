/* Copyright 2026 ETF2L Contributors, Dave
 *
 * The file system calls of the jobs, one implementation per platform:
 * fs_posix.cpp (Linux) and fs_windows.cpp; fs.cpp holds what both share.
 * Every path is UTF-8 with "/" between its parts, as paths.h makes them. */
#ifndef SMARCHIVE_CORE_FS_H
#define SMARCHIVE_CORE_FS_H

#include "stream.h"

#include <cstdint>
#include <string>
#include <vector>

namespace smarchive {

namespace fs {

/* Whether extraction creates the symlinks of an archive. Windows: never,
 * since creating them needs a privilege and its case-insensitive names
 * would defeat the link resolution of the extraction. */
#ifdef _WIN32
constexpr bool kCreatesSymlinks = false;
#else
constexpr bool kCreatesSymlinks = true;
#endif

/* Whether anything (a dangling symlink too) is at path. */
bool Exists(const std::string &path);

bool IsDirectory(const std::string &path);

/* mkdir -p of path itself (mode 0775 less the umask on Linux). */
bool CreateDirectories(const std::string &path);

/* mkdir -p of the directory the file is in. */
bool CreateParentDirectories(const std::string &filePath);

/* Deletes path and, for a directory, everything in it, never following a
 * symlink. Missing paths are fine. */
void RemoveTree(const std::string &path);

/* Opens a file for reading; empty when it cannot be opened. */
UniqueFile OpenForReading(const std::string &path);

/* The size of an open file, -1 if it cannot be told. */
int64_t SizeOf(FILE *file);

/* Moves an open file's position as fseek() does, with 64-bit offsets;
 * false when that fails. */
bool Seek(FILE *file, int64_t offset, int whence);

/* An open file's position, -1 if it cannot be told. */
int64_t Tell(FILE *file);

/* Creates a file that was not there, never through a symlink, for
 * writing; empty when it cannot be created. Linux: mode 0775 for an
 * executable, 0664 otherwise, less the umask; Windows ignores isExecutable. */
UniqueFile CreateNewFile(const std::string &path, bool isExecutable);

/* Sets the access and modification times of an open file to mtime
 * (seconds since 1970); flush it first, or a later flush changes them. */
void SetModifiedTime(FILE *file, int64_t mtime);

/* Sets the access and modification times of what is at path to mtime,
 * never following a symlink. */
void SetModifiedTime(const std::string &path, int64_t mtime);

/* A symlink at path to target; false where it cannot be created and on
 * Windows (see kCreatesSymlinks). */
bool CreateSymlink(const std::string &target, const std::string &path);

/* A hardlink at path to the file at existing. */
bool CreateHardlink(const std::string &existing, const std::string &path);

enum class EntryKind {
	File,
	Directory,
	/* A symlink; on Windows also a junction or another reparse point that
	 * stands for a name elsewhere. */
	Symlink,
	/* A device, FIFO or socket. */
	Other,
};

/* What lstat() tells of an entry. */
struct EntryInfo {
	EntryKind kind = EntryKind::File;
	int64_t size = 0;
	/* Seconds since 1970. */
	int64_t mtime = 0;
	/* Linux: any execute bit; Windows: never. */
	bool isExecutable = false;
};

/* What is at path, never following a symlink; false when nothing is. */
bool Inspect(const std::string &path, EntryInfo &info);

/* The names in a directory, without "." and "..", in no order; false when
 * it cannot be read. On Windows a name that is not valid UTF-16 comes out
 * as invalid UTF-8, so IsValidUtf8() refuses it. */
bool ListDirectory(const std::string &path, std::vector<std::string> &names);

enum class RenameResult {
	Renamed,
	TargetExists,
	Failed,
};

/* The outcome of creating a temp file or staging directory. */
enum class CreateResult {
	Created,
	/* Something was at the path, or vanished or changed before it was
	 * locked: another job's sweep. Worth another try at once. */
	Raced,
	/* Another job holds a lock on what was created. Worth another try
	 * after a while. */
	Held,
	Failed,
};

/* Called with the path of a temp file or staging directory right after it
 * was created, before it is locked on Linux (tests step in there). */
using CreatedHook = void (*)(const std::string &path);

/* What a running job holds on its temp file or staging directory, so that
 * other jobs, of other server processes too, can tell it from one an
 * interrupted job left behind. Linux: a flock(). Windows: a handle that
 * does not share deleting, so no other holder can open it with delete
 * access meanwhile; a temp file's handle has delete access itself, a
 * staging directory's takes it only to be renamed or deleted. Released
 * when destroyed. */
class TempLock {
public:
	TempLock() = default;
	~TempLock();
	TempLock(const TempLock &) = delete;
	TempLock &operator=(const TempLock &) = delete;

	/* Holds the file or directory at path as a running job holds its own;
	 * false when another holds it or it cannot be opened. The tests stand
	 * in for another job with it. */
	bool Hold(const std::string &path);

	/* Renames what it holds onto target and lets go: replacing a file at
	 * target when isReplacing, else only while nothing is at target,
	 * checked atomically. Still held when it fails, unless it was lost
	 * while taking delete access. */
	RenameResult Publish(const std::string &target, bool isReplacing);

	/* Deletes what it holds (a directory with everything in it, never
	 * following a symlink) and lets go; nothing when it was lost while
	 * taking delete access. */
	void Delete();

private:
	friend CreateResult CreateLockedFile(const std::string &path, TempLock &lock, UniqueFile &file,
	                                     CreatedHook onCreated);
	friend CreateResult CreateLockedDirectory(const std::string &path, TempLock &lock, CreatedHook onCreated);

	void Release();

	std::string m_path;
#ifdef _WIN32
	/* Takes delete access on what it holds, if its handle lacks it: closes
	 * the handle and opens the path again, keeping it only if it is still
	 * the same file or directory. False, and let go, when it is not. */
	bool TakeDeleteAccess();

	void *m_handle = nullptr;
	bool m_hasDeleteAccess = false;
#else
	int m_descriptor = -1;
#endif
};

/* Creates a temp file at path anew (never through a symlink, never into a
 * file already there), locks it in lock and opens it for writing in file. */
CreateResult CreateLockedFile(const std::string &path, TempLock &lock, UniqueFile &file, CreatedHook onCreated);

/* Creates a staging directory at path anew and locks it in lock. */
CreateResult CreateLockedDirectory(const std::string &path, TempLock &lock, CreatedHook onCreated);

/* Deletes the temp file or staging directory at path (everything in it,
 * never following a symlink) unless a running job holds its TempLock or it
 * cannot be opened to be locked; anything else at path, a symlink too, is
 * deleted outright. Whether nothing is at path now. */
bool RemoveIfAbandoned(const std::string &path);

/* Clears path for a temp file: deletes a regular file there unless a
 * running job holds its TempLock, or a symlink. False when that file is
 * held or anything else is there, a directory too, which is left alone. */
bool RemoveAbandonedFile(const std::string &path);

/* Deletes every UniqueTempPath() of outputPath, of any job id, that no
 * running job holds: what interrupted jobs (a crash, a server stopped
 * meanwhile) left behind. */
void RemoveAbandonedTemps(const std::string &outputPath);

} // namespace fs

} // namespace smarchive

#endif // SMARCHIVE_CORE_FS_H
