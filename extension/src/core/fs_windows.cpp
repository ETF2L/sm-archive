/* Copyright 2026 ETF2L Contributors, Dave
 *
 * The file system calls on Windows. Paths become UTF-16 with "\" in their
 * full "\\?\" form, so Windows takes every part as written and no path is
 * capped at MAX_PATH. Deleting goes through a handle opened on what is
 * deleted, never following a link, and with POSIX semantics where the
 * system has them, so a name is gone at once even while a virus scanner
 * holds the file. */
#include "fs.h"
#include "paths.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <fcntl.h>
#include <io.h>

#include <algorithm>
#include <cstring>

namespace smarchive {

namespace fs {

namespace {

/* What a lock opens: deleting and renaming, with deleting not shared, so
 * no other lock can be taken meanwhile. Writing is shared: Windows opens a
 * directory for writing to create a hardlink or rename something into it. */
constexpr DWORD kLockAccess = DELETE | FILE_READ_ATTRIBUTES;
constexpr DWORD kLockShare = FILE_SHARE_READ | FILE_SHARE_WRITE;
/* A staging directory is held without delete access until it is renamed
 * or deleted: Windows Server 2022 refuses to create a hardlink in a
 * directory open with delete access. Not sharing deleting, it still keeps
 * every lock and sweep off, and fails while one holds it; listing is what
 * makes it count, as Windows leaves a handle that only reads attributes
 * out of its sharing checks. */
constexpr DWORD kDirectoryLockAccess = FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES;
constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
/* Opens directories too, and a link itself rather than what it leads to. */
constexpr DWORD kOpenEntryFlags = FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT;

/* FILETIME counts 100 ns from 1601. */
constexpr int64_t kFileTimeUnitsPerSecond = 10000000;
constexpr int64_t kUnixEpochFileTime = 116444736000000000LL;

/* Sockets, and the FIFOs and devices WSL creates: special files. */
constexpr DWORD kSpecialFileTags[] = {0x80000023, 0x80000024, 0x80000025, 0x80000026};

/* How often a rename is tried, and the wait before each next try: a virus
 * scanner that holds a file just written blocks renaming its directory. */
constexpr int kRenameAttempts = 8;
constexpr DWORD kRenameWaitMs = 25;

class UniqueHandle {
public:
	explicit UniqueHandle(HANDLE handle = INVALID_HANDLE_VALUE) : m_handle(handle) {}
	~UniqueHandle()
	{
		if (IsOpen())
			CloseHandle(m_handle);
	}
	UniqueHandle(const UniqueHandle &) = delete;
	UniqueHandle &operator=(const UniqueHandle &) = delete;

	bool IsOpen() const { return m_handle != INVALID_HANDLE_VALUE && m_handle != nullptr; }
	HANDLE Get() const { return m_handle; }

private:
	HANDLE m_handle;
};

bool IsNotFound(DWORD error)
{
	return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

/* Whether a failed creation met another job's sweep: something was in the
 * way, or a directory vanished meanwhile. */
bool IsRaceError(DWORD error)
{
	return error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS || IsNotFound(error);
}

/* UTF-8 to UTF-16; false for invalid UTF-8. */
bool WideOf(const std::string &text, std::wstring &wide)
{
	wide.clear();
	if (text.empty())
		return true;
	int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()),
	                                 nullptr, 0);
	if (length <= 0)
		return false;
	wide.resize(static_cast<size_t>(length));
	MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), &wide[0], length);
	return true;
}

/* UTF-16 to UTF-8. A surrogate without its other half (Windows allows them
 * in names) is written as its own three bytes, which IsValidUtf8() refuses,
 * rather than replaced by U+FFFD, which it would take. */
std::string Utf8Of(const wchar_t *wide)
{
	std::string text;
	for (size_t i = 0; wide[i] != 0; i++) {
		uint32_t point = static_cast<uint16_t>(wide[i]);
		uint32_t next = static_cast<uint16_t>(wide[i + 1]);
		bool isPair = point >= 0xd800 && point <= 0xdbff && next >= 0xdc00 && next <= 0xdfff;
		if (isPair) {
			point = 0x10000 + ((point - 0xd800) << 10) + (next - 0xdc00);
			i++;
		}
		if (point < 0x80) {
			text += static_cast<char>(point);
		} else if (point < 0x800) {
			text += static_cast<char>(0xc0 | (point >> 6));
			text += static_cast<char>(0x80 | (point & 0x3f));
		} else if (point < 0x10000) {
			text += static_cast<char>(0xe0 | (point >> 12));
			text += static_cast<char>(0x80 | ((point >> 6) & 0x3f));
			text += static_cast<char>(0x80 | (point & 0x3f));
		} else {
			text += static_cast<char>(0xf0 | (point >> 18));
			text += static_cast<char>(0x80 | ((point >> 12) & 0x3f));
			text += static_cast<char>(0x80 | ((point >> 6) & 0x3f));
			text += static_cast<char>(0x80 | (point & 0x3f));
		}
	}
	return text;
}

bool IsDriveAbsolute(const std::wstring &path)
{
	return path.size() >= 3 && path[1] == L':' && path[2] == L'\\';
}

/* The form Windows takes path in: full, with "\", as "\\?\C:\..." or
 * "\\?\UNC\server\share\..."; empty for a path that is not valid UTF-8,
 * cannot be made full or names a device. An absolute path is taken as it
 * is: GetFullPathNameW() would turn "con.txt" into the device "\\.\con" and
 * drop a trailing "." or space. */
std::wstring SystemPath(const std::string &path)
{
	std::wstring wide;
	if (path.empty() || !WideOf(path, wide))
		return std::wstring();
	std::replace(wide.begin(), wide.end(), L'/', L'\\');
	if (wide.compare(0, 4, L"\\\\?\\") == 0)
		return wide;
	if (IsDriveAbsolute(wide))
		return L"\\\\?\\" + wide;
	if (wide.compare(0, 2, L"\\\\") == 0 && wide.compare(0, 4, L"\\\\.\\") != 0)
		return L"\\\\?\\UNC\\" + wide.substr(2);
	DWORD length = GetFullPathNameW(wide.c_str(), 0, nullptr, nullptr);
	if (length == 0)
		return std::wstring();
	std::wstring full(length, L'\0');
	length = GetFullPathNameW(wide.c_str(), length, &full[0], nullptr);
	if (length == 0 || length >= full.size())
		return std::wstring();
	full.resize(length);
	if (full.compare(0, 4, L"\\\\.\\") == 0)
		return std::wstring();
	if (full.compare(0, 2, L"\\\\") == 0)
		return L"\\\\?\\UNC\\" + full.substr(2);
	return L"\\\\?\\" + full;
}

/* SystemPath() as the kernel names it, which renaming through a handle
 * takes: "\??\C:\...". */
std::wstring KernelPath(const std::string &path)
{
	std::wstring system = SystemPath(path);
	if (system.compare(0, 4, L"\\\\?\\") != 0)
		return std::wstring();
	return L"\\??\\" + system.substr(4);
}

HANDLE OpenEntry(const std::wstring &path, DWORD access, DWORD share)
{
	return CreateFileW(path.c_str(), access, share, nullptr, OPEN_EXISTING, kOpenEntryFlags, nullptr);
}

/* A reparse point that stands for a name elsewhere: a symlink or a
 * junction, unlike a cloud or deduplicated file. */
bool IsLink(DWORD attributes, DWORD tag)
{
	return (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && IsReparseTagNameSurrogate(tag);
}

/* A directory to look into when deleting: no reparse point of any kind. */
bool IsPlainDirectory(DWORD attributes)
{
	return (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0 && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
}

bool TagOf(HANDLE handle, FILE_ATTRIBUTE_TAG_INFO &tag)
{
	return GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &tag, sizeof(tag)) != 0;
}

bool IdOf(HANDLE handle, FILE_ID_INFO &id)
{
	return GetFileInformationByHandleEx(handle, FileIdInfo, &id, sizeof(id)) != 0;
}

bool IsSameId(const FILE_ID_INFO &first, const FILE_ID_INFO &second)
{
	return first.VolumeSerialNumber == second.VolumeSerialNumber &&
	       std::memcmp(&first.FileId, &second.FileId, sizeof(first.FileId)) == 0;
}

/* Marks what handle is open on for deletion: gone from its directory at
 * once with POSIX semantics, else once the last handle on it closes. A
 * directory must be empty. */
bool DeleteByHandle(HANDLE handle)
{
	FILE_DISPOSITION_INFO_EX posix{};
	posix.Flags =
		FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS | FILE_DISPOSITION_FLAG_IGNORE_READONLY_ATTRIBUTE;
	if (SetFileInformationByHandle(handle, FileDispositionInfoEx, &posix, sizeof(posix)))
		return true;
	FILE_DISPOSITION_INFO classic{};
	classic.DeleteFile = TRUE;
	return SetFileInformationByHandle(handle, FileDispositionInfo, &classic, sizeof(classic)) != 0;
}

/* Deletes the file, link or empty directory at path. */
void DeleteEntry(const std::wstring &path)
{
	UniqueHandle handle(OpenEntry(path, DELETE, kShareAll));
	if (handle.IsOpen())
		DeleteByHandle(handle.Get());
}

struct Child {
	std::wstring name;
	DWORD attributes;
	DWORD reparseTag;
};

/* The entries of a directory, without "." and ".."; false when it cannot
 * be read. */
bool ChildrenOf(const std::wstring &directory, std::vector<Child> &children)
{
	WIN32_FIND_DATAW data;
	HANDLE search = FindFirstFileExW((directory + L"\\*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch,
	                                 nullptr, FIND_FIRST_EX_LARGE_FETCH);
	if (search == INVALID_HANDLE_VALUE)
		return GetLastError() == ERROR_FILE_NOT_FOUND;
	do {
		if (std::wcscmp(data.cFileName, L".") == 0 || std::wcscmp(data.cFileName, L"..") == 0)
			continue;
		DWORD tag = (data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ? data.dwReserved0 : 0;
		children.push_back(Child{data.cFileName, data.dwFileAttributes, tag});
	} while (FindNextFileW(search, &data));
	bool isComplete = GetLastError() == ERROR_NO_MORE_FILES;
	FindClose(search);
	return isComplete;
}

/* Deletes everything in a directory, never following a link; a loop, not
 * a recursion, since an archive's tree can be deeper than a worker
 * thread's stack allows. */
void RemoveContents(const std::wstring &root)
{
	std::vector<std::wstring> pending{root}, directories;
	while (!pending.empty()) {
		std::wstring directory = std::move(pending.back());
		pending.pop_back();
		std::vector<Child> children;
		ChildrenOf(directory, children);
		for (const Child &child : children) {
			std::wstring path = directory + L"\\" + child.name;
			if (IsPlainDirectory(child.attributes))
				pending.push_back(std::move(path));
			else
				DeleteEntry(path);
		}
		directories.push_back(std::move(directory));
	}
	/* A directory was found after its parent, so deleting backwards empties
	 * each before it goes; the root stays. */
	for (size_t i = directories.size(); i-- > 1;)
		DeleteEntry(directories[i]);
}

/* Deletes what handle is open on, never following a link: a directory
 * after everything in it. */
bool DeleteHeld(HANDLE handle, const std::wstring &path)
{
	FILE_ATTRIBUTE_TAG_INFO tag;
	if (!TagOf(handle, tag))
		return false;
	if (IsPlainDirectory(tag.FileAttributes))
		RemoveContents(path);
	return DeleteByHandle(handle);
}

FILETIME FileTimeOf(int64_t unixSeconds)
{
	ULARGE_INTEGER value;
	value.QuadPart = static_cast<ULONGLONG>(unixSeconds * kFileTimeUnitsPerSecond + kUnixEpochFileTime);
	FILETIME time;
	time.dwLowDateTime = value.LowPart;
	time.dwHighDateTime = value.HighPart;
	return time;
}

int64_t UnixTimeOf(const FILETIME &time)
{
	ULARGE_INTEGER value;
	value.LowPart = time.dwLowDateTime;
	value.HighPart = time.dwHighDateTime;
	int64_t units = static_cast<int64_t>(value.QuadPart) - kUnixEpochFileTime;
	int64_t seconds = units / kFileTimeUnitsPerSecond;
	return units % kFileTimeUnitsPerSecond < 0 ? seconds - 1 : seconds;
}

/* Whether mtime can be set: 0 means none was stored, and FILETIME cannot
 * go before 1601. */
bool IsSettableTime(int64_t mtime)
{
	constexpr int64_t kEarliest = -kUnixEpochFileTime / kFileTimeUnitsPerSecond;
	constexpr int64_t kLatest = (INT64_MAX - kUnixEpochFileTime) / kFileTimeUnitsPerSecond;
	return mtime != 0 && mtime >= kEarliest && mtime <= kLatest;
}

void SetTimesOf(HANDLE handle, int64_t mtime)
{
	if (!IsSettableTime(mtime))
		return;
	FILETIME time = FileTimeOf(mtime);
	SetFileTime(handle, nullptr, &time, &time);
}

/* A FILE * for writing on handle, which it then owns; empty (and handle
 * closed) when that fails. */
UniqueFile WritableFileOf(HANDLE handle)
{
	int descriptor = _open_osfhandle(reinterpret_cast<intptr_t>(handle), _O_WRONLY | _O_BINARY);
	if (descriptor < 0) {
		CloseHandle(handle);
		return UniqueFile();
	}
	UniqueFile file(_fdopen(descriptor, "wb"));
	if (!file)
		_close(descriptor);
	return file;
}

} // namespace

bool Exists(const std::string &path)
{
	std::wstring wide = SystemPath(path);
	if (wide.empty())
		return false;
	if (GetFileAttributesW(wide.c_str()) != INVALID_FILE_ATTRIBUTES)
		return true;
	/* Anything but a missing name, a file in use too, is something there. */
	return !IsNotFound(GetLastError());
}

bool IsDirectory(const std::string &path)
{
	std::wstring wide = SystemPath(path);
	if (wide.empty())
		return false;
	DWORD attributes = GetFileAttributesW(wide.c_str());
	return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool CreateDirectories(const std::string &path)
{
	/* A loop, not a recursion: see RemoveContents(). */
	std::vector<std::string> missing;
	for (std::string at = path; !at.empty() && !IsDirectory(at); at = ParentOf(at))
		missing.push_back(at);
	for (auto it = missing.rbegin(); it != missing.rend(); ++it) {
		std::wstring wide = SystemPath(*it);
		if (wide.empty())
			return false;
		if (!CreateDirectoryW(wide.c_str(), nullptr) && !(GetLastError() == ERROR_ALREADY_EXISTS && IsDirectory(*it)))
			return false;
	}
	return true;
}

void RemoveTree(const std::string &path)
{
	std::wstring wide = SystemPath(path);
	if (wide.empty())
		return;
	DWORD attributes = GetFileAttributesW(wide.c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES)
		return;
	if (IsPlainDirectory(attributes))
		RemoveContents(wide);
	DeleteEntry(wide);
}

UniqueFile OpenForReading(const std::string &path)
{
	std::wstring wide = SystemPath(path);
	if (wide.empty())
		return UniqueFile();
	/* "N": not inherited by child processes. */
	return UniqueFile(_wfopen(wide.c_str(), L"rbN"));
}

int64_t SizeOf(FILE *file)
{
	return static_cast<int64_t>(_filelengthi64(_fileno(file)));
}

bool Seek(FILE *file, int64_t offset, int whence)
{
	return _fseeki64(file, offset, whence) == 0;
}

int64_t Tell(FILE *file)
{
	return static_cast<int64_t>(_ftelli64(file));
}

UniqueFile CreateNewFile(const std::string &path, bool)
{
	std::wstring wide = SystemPath(path);
	if (wide.empty())
		return UniqueFile();
	HANDLE handle =
		CreateFileW(wide.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (handle == INVALID_HANDLE_VALUE)
		return UniqueFile();
	return WritableFileOf(handle);
}

void SetModifiedTime(FILE *file, int64_t mtime)
{
	SetTimesOf(reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file))), mtime);
}

void SetModifiedTime(const std::string &path, int64_t mtime)
{
	std::wstring wide = SystemPath(path);
	if (wide.empty() || !IsSettableTime(mtime))
		return;
	UniqueHandle handle(OpenEntry(wide, FILE_WRITE_ATTRIBUTES, kShareAll));
	if (handle.IsOpen())
		SetTimesOf(handle.Get(), mtime);
}

bool CreateSymlink(const std::string &, const std::string &)
{
	return false;
}

bool CreateHardlink(const std::string &existing, const std::string &path)
{
	std::wstring wideExisting = SystemPath(existing), widePath = SystemPath(path);
	return !wideExisting.empty() && !widePath.empty() &&
	       CreateHardLinkW(widePath.c_str(), wideExisting.c_str(), nullptr) != 0;
}

bool Inspect(const std::string &path, EntryInfo &info)
{
	std::wstring wide = SystemPath(path);
	WIN32_FILE_ATTRIBUTE_DATA data;
	if (wide.empty() || !GetFileAttributesExW(wide.c_str(), GetFileExInfoStandard, &data))
		return false;
	bool isDirectory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
	info.kind = isDirectory ? EntryKind::Directory : EntryKind::File;
	if ((data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
		UniqueHandle handle(OpenEntry(wide, FILE_READ_ATTRIBUTES, kShareAll));
		FILE_ATTRIBUTE_TAG_INFO tag;
		/* A reparse point that cannot be told counts as a link: skipped. */
		if (!handle.IsOpen() || !TagOf(handle.Get(), tag) || IsLink(tag.FileAttributes, tag.ReparseTag))
			info.kind = EntryKind::Symlink;
		else if (std::find(std::begin(kSpecialFileTags), std::end(kSpecialFileTags), tag.ReparseTag) !=
		         std::end(kSpecialFileTags))
			info.kind = EntryKind::Other;
	}
	info.size = isDirectory ? 0 : static_cast<int64_t>((static_cast<uint64_t>(data.nFileSizeHigh) << 32) | data.nFileSizeLow);
	info.mtime = UnixTimeOf(data.ftLastWriteTime);
	info.isExecutable = false;
	return true;
}

bool ListDirectory(const std::string &path, std::vector<std::string> &names)
{
	std::wstring wide = SystemPath(path);
	std::vector<Child> children;
	if (wide.empty() || !ChildrenOf(wide, children))
		return false;
	for (const Child &child : children)
		names.push_back(Utf8Of(child.name.c_str()));
	return true;
}

TempLock::~TempLock()
{
	Release();
}

void TempLock::Release()
{
	if (m_handle)
		CloseHandle(static_cast<HANDLE>(m_handle));
	m_handle = nullptr;
	m_hasDeleteAccess = false;
	m_path.clear();
}

bool TempLock::TakeDeleteAccess()
{
	if (m_hasDeleteAccess)
		return true;
	FILE_ID_INFO heldId, reopenedId;
	bool isHeldIdKnown = IdOf(static_cast<HANDLE>(m_handle), heldId);
	CloseHandle(static_cast<HANDLE>(m_handle));
	m_handle = nullptr;
	if (!isHeldIdKnown) {
		Release();
		return false;
	}
	HANDLE reopened = OpenEntry(SystemPath(m_path), kLockAccess, kLockShare);
	if (reopened == INVALID_HANDLE_VALUE) {
		Release();
		return false;
	}
	if (!IdOf(reopened, reopenedId) || !IsSameId(heldId, reopenedId)) {
		CloseHandle(reopened);
		Release();
		return false;
	}
	m_handle = reopened;
	m_hasDeleteAccess = true;
	return true;
}

bool TempLock::Hold(const std::string &path)
{
	Release();
	std::wstring wide = SystemPath(path);
	if (wide.empty())
		return false;
	HANDLE handle = OpenEntry(wide, kLockAccess, kLockShare);
	if (handle == INVALID_HANDLE_VALUE)
		return false;
	m_handle = handle;
	m_hasDeleteAccess = true;
	m_path = path;
	return true;
}

RenameResult TempLock::Publish(const std::string &target, bool isReplacing)
{
	std::wstring name = KernelPath(target);
	if (!m_handle || name.empty() || !TakeDeleteAccess())
		return RenameResult::Failed;
	DWORD nameBytes = static_cast<DWORD>(name.size() * sizeof(wchar_t));
	std::vector<uint8_t> buffer(sizeof(FILE_RENAME_INFO) + nameBytes);
	auto *rename = reinterpret_cast<FILE_RENAME_INFO *>(buffer.data());
	rename->RootDirectory = nullptr;
	rename->FileNameLength = nameBytes;
	std::memcpy(rename->FileName, name.data(), nameBytes);
	DWORD size = static_cast<DWORD>(buffer.size());

	DWORD error = ERROR_SUCCESS;
	for (int attempt = 1; attempt <= kRenameAttempts; attempt++) {
		/* POSIX semantics replace a file others have open; systems before
		 * Windows 10 1709 and some file systems refuse them. */
		rename->Flags = FILE_RENAME_FLAG_POSIX_SEMANTICS | (isReplacing ? FILE_RENAME_FLAG_REPLACE_IF_EXISTS : 0);
		BOOL isRenamed = SetFileInformationByHandle(m_handle, FileRenameInfoEx, rename, size);
		error = isRenamed ? ERROR_SUCCESS : GetLastError();
		bool isUnsupported =
			error == ERROR_INVALID_PARAMETER || error == ERROR_NOT_SUPPORTED || error == ERROR_INVALID_FUNCTION;
		if (!isRenamed && isUnsupported) {
			rename->Flags = 0;
			rename->ReplaceIfExists = isReplacing ? TRUE : FALSE;
			isRenamed = SetFileInformationByHandle(m_handle, FileRenameInfo, rename, size);
			error = isRenamed ? ERROR_SUCCESS : GetLastError();
		}
		if (isRenamed) {
			Release();
			return RenameResult::Renamed;
		}
		if (error != ERROR_ACCESS_DENIED && error != ERROR_SHARING_VIOLATION)
			break;
		if (attempt < kRenameAttempts)
			Sleep(kRenameWaitMs * static_cast<DWORD>(attempt));
	}
	return error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS ? RenameResult::TargetExists
	                                                                    : RenameResult::Failed;
}

void TempLock::Delete()
{
	if (m_handle && TakeDeleteAccess())
		DeleteHeld(static_cast<HANDLE>(m_handle), SystemPath(m_path));
	Release();
}

CreateResult CreateLockedFile(const std::string &path, TempLock &lock, UniqueFile &file, CreatedHook onCreated)
{
	lock.Release();
	std::wstring wide = SystemPath(path);
	if (wide.empty())
		return CreateResult::Failed;
	/* Created locked: the handle has the lock's access and sharing, and a
	 * duplicate of it is the lock. */
	HANDLE handle =
		CreateFileW(wide.c_str(), GENERIC_WRITE | kLockAccess, kLockShare, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
	if (handle == INVALID_HANDLE_VALUE) {
		DWORD error = GetLastError();
		if (error == ERROR_SHARING_VIOLATION)
			return CreateResult::Held;
		return IsRaceError(error) ? CreateResult::Raced : CreateResult::Failed;
	}
	HANDLE lockHandle = nullptr;
	if (!DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &lockHandle, 0, FALSE,
	                     DUPLICATE_SAME_ACCESS)) {
		DeleteByHandle(handle);
		CloseHandle(handle);
		return CreateResult::Failed;
	}
	lock.m_handle = lockHandle;
	lock.m_hasDeleteAccess = true;
	lock.m_path = path;
	if (onCreated)
		onCreated(path);
	file = WritableFileOf(handle);
	if (file)
		return CreateResult::Created;
	lock.Delete();
	return CreateResult::Failed;
}

CreateResult CreateLockedDirectory(const std::string &path, TempLock &lock, CreatedHook onCreated)
{
	lock.Release();
	std::wstring wide = SystemPath(path);
	if (wide.empty())
		return CreateResult::Failed;
	if (!CreateDirectoryW(wide.c_str(), nullptr))
		return IsRaceError(GetLastError()) ? CreateResult::Raced : CreateResult::Failed;
	HANDLE handle = OpenEntry(wide, kDirectoryLockAccess, kLockShare);
	if (handle == INVALID_HANDLE_VALUE) {
		DWORD error = GetLastError();
		/* Another job's sweep holds it, and deletes it. */
		if (error == ERROR_SHARING_VIOLATION)
			return CreateResult::Held;
		/* Not left behind unlocked; the failure is the open's. */
		RemoveDirectoryW(wide.c_str());
		return IsRaceError(error) ? CreateResult::Raced : CreateResult::Failed;
	}
	FILE_ATTRIBUTE_TAG_INFO tag;
	if (!TagOf(handle, tag) || !IsPlainDirectory(tag.FileAttributes)) {
		CloseHandle(handle);
		return CreateResult::Raced;
	}
	lock.m_handle = handle;
	lock.m_path = path;
	if (onCreated)
		onCreated(path);
	return CreateResult::Created;
}

bool RemoveIfAbandoned(const std::string &path)
{
	std::wstring wide = SystemPath(path);
	if (wide.empty())
		return false;
	/* Held while deleting, so no job takes it meanwhile; a link is opened
	 * as itself and deleted outright. */
	{
		UniqueHandle handle(OpenEntry(wide, kLockAccess, kLockShare));
		if (!handle.IsOpen())
			return IsNotFound(GetLastError());
		DeleteHeld(handle.Get(), wide);
	}
	/* Asked once the handle is closed: without POSIX semantics the name
	 * stays until then. */
	return !Exists(path);
}

bool RemoveAbandonedFile(const std::string &path)
{
	std::wstring wide = SystemPath(path);
	if (wide.empty())
		return false;
	UniqueHandle handle(OpenEntry(wide, kLockAccess, kLockShare));
	if (!handle.IsOpen())
		return IsNotFound(GetLastError());
	FILE_ATTRIBUTE_TAG_INFO tag;
	if (!TagOf(handle.Get(), tag))
		return false;
	bool isLink = (tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
	if (!isLink && (tag.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
		return false;
	return DeleteByHandle(handle.Get());
}

} // namespace fs

} // namespace smarchive
