/* Copyright 2026 ETF2L Contributors, Dave */
#include "support.h"

#ifdef _WIN32
#include <windows.h>
#include <winioctl.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>

namespace tests {

namespace {

std::string g_workDirectory;
std::string g_fixtures;

/* The core's paths are UTF-8, which a narrow path on Windows is not. */
std::filesystem::path FsPath(const std::string &path)
{
	return std::filesystem::u8path(path);
}

} // namespace

void SetWorkDirectory(const std::string &directory)
{
	g_workDirectory = directory;
}

void SetFixtures(const std::string &directory)
{
	g_fixtures = directory;
}

const std::string &Fixtures()
{
	return g_fixtures;
}

std::string PathOf(const std::string &name)
{
	return g_workDirectory + "/" + name;
}

std::string ReadFile(const std::string &path)
{
	std::ifstream in(FsPath(path), std::ios::binary);
	return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

void WriteFile(const std::string &path, const std::string &content)
{
	std::filesystem::create_directories(FsPath(path).parent_path());
	std::ofstream(FsPath(path), std::ios::binary) << content;
}

bool Exists(const std::string &path)
{
	std::error_code error;
	return std::filesystem::exists(std::filesystem::symlink_status(FsPath(path), error));
}

#ifdef _WIN32
void MakeExecutable(const std::string &)
{
}

bool IsExecutable(const std::string &)
{
	return false;
}

bool MakeDirectoryLink(const std::string &directory, const std::string &path)
{
	/* A junction: the REPARSE_DATA_BUFFER of a mount point, which the
	 * user-mode headers leave out. */
	struct MountPointBuffer {
		DWORD ReparseTag;
		WORD ReparseDataLength;
		WORD Reserved;
		WORD SubstituteNameOffset;
		WORD SubstituteNameLength;
		WORD PrintNameOffset;
		WORD PrintNameLength;
		WCHAR PathBuffer[1];
	};
	std::filesystem::path link = FsPath(path);
	std::wstring print = std::filesystem::absolute(FsPath(directory)).make_preferred().wstring();
	std::wstring substitute = L"\\??\\" + print;
	if (!CreateDirectoryW(link.c_str(), nullptr))
		return false;
	HANDLE handle = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
	                            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
	if (handle == INVALID_HANDLE_VALUE)
		return false;
	size_t substituteBytes = substitute.size() * sizeof(wchar_t), printBytes = print.size() * sizeof(wchar_t);
	size_t pathBytes = substituteBytes + sizeof(wchar_t) + printBytes + sizeof(wchar_t);
	std::vector<char> buffer(offsetof(MountPointBuffer, PathBuffer) + pathBytes);
	auto *data = reinterpret_cast<MountPointBuffer *>(buffer.data());
	data->ReparseTag = IO_REPARSE_TAG_MOUNT_POINT;
	data->ReparseDataLength = static_cast<WORD>(pathBytes + 4 * sizeof(WORD));
	data->SubstituteNameOffset = 0;
	data->SubstituteNameLength = static_cast<WORD>(substituteBytes);
	data->PrintNameOffset = static_cast<WORD>(substituteBytes + sizeof(wchar_t));
	data->PrintNameLength = static_cast<WORD>(printBytes);
	std::memcpy(data->PathBuffer, substitute.c_str(), substituteBytes + sizeof(wchar_t));
	std::memcpy(reinterpret_cast<char *>(data->PathBuffer) + substituteBytes + sizeof(wchar_t), print.c_str(),
	            printBytes + sizeof(wchar_t));
	DWORD returned = 0;
	BOOL isSet = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, data, static_cast<DWORD>(buffer.size()), nullptr, 0,
	                             &returned, nullptr);
	CloseHandle(handle);
	return isSet != 0;
}

int ProcessId()
{
	return static_cast<int>(GetCurrentProcessId());
}
#else
void MakeExecutable(const std::string &path)
{
	chmod(path.c_str(), 0755);
}

bool IsExecutable(const std::string &path)
{
	struct stat info;
	return stat(path.c_str(), &info) == 0 && (info.st_mode & 0100) != 0;
}

bool MakeDirectoryLink(const std::string &directory, const std::string &path)
{
	return symlink(directory.c_str(), path.c_str()) == 0;
}

int ProcessId()
{
	return static_cast<int>(getpid());
}
#endif

std::string SampleText(size_t length)
{
	std::string text;
	for (unsigned line = 0; text.size() < length; line++)
		text += "L 11/21/2026 - 12:00:" + std::to_string(line % 60) + ": \"player<" + std::to_string(line * 7 % 97) +
		        ">\" triggered \"damage\" (damage \"" + std::to_string(line % 113) + "\")\n";
	text.resize(length);
	return text;
}

std::string RandomBytes(size_t length, unsigned seed)
{
	std::mt19937 random(seed);
	std::string bytes(length, '\0');
	for (char &c : bytes)
		c = static_cast<char>(random() & 0xff);
	return bytes;
}

smarchive::JobOutcome Run(const smarchive::JobSpec &spec, const smarchive::Limits &limits)
{
	std::atomic<bool> abort{false};
	smarchive::Progress progress;
	return smarchive::RunJob(kTestJobId, smarchive::Job{spec, limits}, abort, progress);
}

smarchive::OutputFile Output(const std::string &path, bool overwrite)
{
	return smarchive::OutputFile{path, std::nullopt, overwrite, true};
}

smarchive::CodecChoice Compress(const smarchive::CodecOptions &options)
{
	return smarchive::CodecChoice{true, options, std::nullopt};
}

smarchive::CodecChoice Decompress(std::optional<smarchive::Codec> codec)
{
	return smarchive::CodecChoice{false, smarchive::GzipOptions{}, codec};
}

smarchive::ArchiveChoice AutoArchive()
{
	return smarchive::ArchiveChoice{};
}

bool HoldTemp(smarchive::fs::TempLock &lock, const std::string &path)
{
	return lock.Hold(path);
}

std::vector<std::string> PathsOf(const std::vector<smarchive::EntryRecord> &entries)
{
	std::vector<std::string> paths;
	for (const smarchive::EntryRecord &entry : entries)
		paths.push_back(entry.path);
	return paths;
}

std::vector<std::string> TreeOf(const std::string &directory)
{
	std::vector<std::string> paths;
	std::filesystem::path root = FsPath(directory);
	for (const auto &entry : std::filesystem::recursive_directory_iterator(root))
		paths.push_back(entry.path().lexically_relative(root).generic_u8string());
	std::sort(paths.begin(), paths.end());
	return paths;
}

} // namespace tests
