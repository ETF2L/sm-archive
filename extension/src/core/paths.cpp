/* Copyright 2026 ETF2L Contributors, Dave */
#include "paths.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <cstring>
#include <vector>

namespace smarchive {

namespace {

/* SourceMod's BuildPath() takes a path with this prefix as absolute. */
constexpr std::string_view kAbsolutePathPrefix = "file://";

bool IsDotPart(std::string_view part)
{
	return part == "." || part == "..";
}

/* The parts of path between its "/" (and, when backslashes count, "\"). */
std::vector<std::string_view> SplitParts(std::string_view path, bool isBackslashASeparator)
{
	std::vector<std::string_view> parts;
	size_t start = 0;
	for (size_t i = 0; i <= path.size(); i++) {
		bool isSeparator = i == path.size() || path[i] == '/' || (isBackslashASeparator && path[i] == '\\');
		if (!isSeparator)
			continue;
		parts.push_back(path.substr(start, i - start));
		start = i + 1;
	}
	return parts;
}

#ifdef _WIN32
/* Whether name, up to its first "." and without the spaces before it, is
 * one of the devices Windows finds in every directory. */
bool IsReservedDeviceName(std::string_view name)
{
	std::string_view base = name.substr(0, name.find('.'));
	while (!base.empty() && base.back() == ' ')
		base.remove_suffix(1);
	std::string lower(base);
	std::transform(lower.begin(), lower.end(), lower.begin(),
	               [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
	static const char *const kDevices[] = {"con", "prn", "aux", "nul", "conin$", "conout$"};
	for (const char *device : kDevices)
		if (lower == device)
			return true;
	if (lower.size() < 4 || (lower.compare(0, 3, "com") != 0 && lower.compare(0, 3, "lpt") != 0))
		return false;
	/* com0 to com9 and lpt0 to lpt9, and with the superscripts 1, 2 and 3
	 * (UTF-8 "\xc2\xb9", "\xc2\xb2", "\xc2\xb3"). */
	std::string_view number = std::string_view(lower).substr(3);
	bool isDigit = number.size() == 1 && number[0] >= '0' && number[0] <= '9';
	bool isSuperscript = number == "\xc2\xb9" || number == "\xc2\xb2" || number == "\xc2\xb3";
	return isDigit || isSuperscript;
}
#endif

} // namespace

#ifdef _WIN32
const char *const kSystemFileNameRule =
	"Windows refuses device names such as \"nul\", names ending in \".\" or a space and the characters "
	":<>\"|?* and control characters";
const char *const kGamePathRule =
	"not start with \"/\" or \"file://\", have no \"\\\" and no empty, \".\" or \"..\" parts, and no part "
	"Windows refuses: a device name such as \"nul\", one ending in \".\" or a space, or one with any of "
	":<>\"|?* or control characters";
#else
const char *const kSystemFileNameRule = "";
const char *const kGamePathRule =
	"not start with \"/\" or \"file://\", have no \"\\\" and no empty, \".\" or \"..\" parts";
#endif

bool IsSystemFileName(std::string_view name)
{
#ifdef _WIN32
	if (name.empty() || name.back() == '.' || name.back() == ' ')
		return false;
	for (char c : name)
		if (static_cast<unsigned char>(c) < 0x20 || std::strchr(":<>\"|?*", c))
			return false;
	return !IsReservedDeviceName(name);
#else
	return !name.empty();
#endif
}

std::string FromSystemPath(std::string_view path)
{
#ifdef _WIN32
	/* The system code page to UTF-16 to UTF-8; empty when that fails. */
	if (path.empty())
		return std::string();
	int size = static_cast<int>(path.size());
	int wideLength = MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, path.data(), size, nullptr, 0);
	if (wideLength <= 0)
		return std::string();
	std::wstring wide(static_cast<size_t>(wideLength), L'\0');
	MultiByteToWideChar(CP_ACP, MB_ERR_INVALID_CHARS, path.data(), size, &wide[0], wideLength);
	int length = WideCharToMultiByte(CP_UTF8, 0, wide.data(), wideLength, nullptr, 0, nullptr, nullptr);
	std::string converted(static_cast<size_t>(length), '\0');
	WideCharToMultiByte(CP_UTF8, 0, wide.data(), wideLength, &converted[0], length, nullptr, nullptr);
	std::replace(converted.begin(), converted.end(), '\\', '/');
	return converted;
#else
	return std::string(path);
#endif
}

bool IsGameRelativePath(std::string_view path)
{
	if (path.empty() || path[0] == '/' || path.substr(0, kAbsolutePathPrefix.size()) == kAbsolutePathPrefix)
		return false;
	/* SourceMod's BuildPath() turns "\" into "/", so "..\x" would leave
	 * the game directory after this check. */
	if (path.find('\\') != std::string_view::npos)
		return false;
	for (std::string_view part : SplitParts(path, false))
		if (part.empty() || IsDotPart(part) || !IsSystemFileName(part))
			return false;
	return true;
}

bool IsValidUtf8(std::string_view text)
{
	size_t i = 0;
	while (i < text.size()) {
		uint8_t lead = static_cast<uint8_t>(text[i]);
		size_t length;
		uint32_t point;
		if (lead < 0x80) {
			i++;
			continue;
		} else if ((lead & 0xe0) == 0xc0) {
			length = 2;
			point = lead & 0x1f;
		} else if ((lead & 0xf0) == 0xe0) {
			length = 3;
			point = lead & 0x0f;
		} else if ((lead & 0xf8) == 0xf0) {
			length = 4;
			point = lead & 0x07;
		} else {
			return false;
		}
		if (i + length > text.size())
			return false;
		for (size_t k = 1; k < length; k++) {
			uint8_t next = static_cast<uint8_t>(text[i + k]);
			if ((next & 0xc0) != 0x80)
				return false;
			point = (point << 6) | (next & 0x3f);
		}
		static const uint32_t kSmallest[] = {0, 0, 0x80, 0x800, 0x10000};
		bool isOverlong = point < kSmallest[length];
		bool isSurrogate = point >= 0xd800 && point <= 0xdfff;
		if (isOverlong || isSurrogate || point > 0x10ffff)
			return false;
		i += length;
	}
	return true;
}

ErrorCode NormalizeEntryPath(std::string_view stored, std::string &normalized)
{
	normalized.clear();
	if (!IsValidUtf8(stored))
		return ErrorCode::EntryName;
	if (!stored.empty() && (stored[0] == '/' || stored[0] == '\\'))
		return ErrorCode::UnsafeEntry;
	for (std::string_view part : SplitParts(stored, true)) {
		if (part.empty() || part == ".")
			continue;
		if (part == "..")
			return ErrorCode::UnsafeEntry;
		if (!normalized.empty())
			normalized += '/';
		normalized += part;
	}
	return ErrorCode::None;
}

bool IsCleanArchivePath(std::string_view path)
{
	std::string normalized;
	return NormalizeEntryPath(path, normalized) == ErrorCode::None && normalized == path;
}

std::string UniqueTempPath(const std::string &path, uint64_t jobId)
{
	return path + "." + std::to_string(jobId) + ".smarchive.tmp";
}

bool IsUniqueTempNameOf(std::string_view name, std::string_view outputName)
{
	constexpr std::string_view kSuffix = ".smarchive.tmp";
	size_t idStart = outputName.size() + 1;
	if (name.size() <= idStart + kSuffix.size() || name.substr(0, outputName.size()) != outputName ||
	    name[outputName.size()] != '.' || name.substr(name.size() - kSuffix.size()) != kSuffix)
		return false;
	std::string_view id = name.substr(idStart, name.size() - kSuffix.size() - idStart);
	return id.find_first_not_of("0123456789") == std::string_view::npos;
}

std::string JoinPath(const std::string &a, const std::string &b)
{
	if (a.empty())
		return b;
	if (b.empty())
		return a;
	return a + "/" + b;
}

std::string ParentOf(const std::string &path)
{
	size_t separator = path.rfind('/');
	return separator == std::string::npos ? std::string() : path.substr(0, separator);
}

} // namespace smarchive
