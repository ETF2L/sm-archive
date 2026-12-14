/* Copyright 2026 ETF2L Contributors, Dave
 *
 * Path rules. Paths a plugin passes must stay below the game directory;
 * paths inside archives are normalized before anything is made of them.
 * Inside the core every path is UTF-8 with "/" between its parts. */
#ifndef SMARCHIVE_CORE_PATHS_H
#define SMARCHIVE_CORE_PATHS_H

#include "status.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace smarchive {

/* A path a plugin passes: relative to the game directory, not starting with
 * "/" or "file://", without "\" (which SourceMod's BuildPath() turns into
 * "/"), with no empty, "." or ".." parts, and each part an
 * IsSystemFileName(). */
bool IsGameRelativePath(std::string_view path);

/* The text of the rule IsGameRelativePath() checks, for native errors. */
extern const char *const kGamePathRule;

/* Whether name can be one part of a path on this system. Windows: no
 * reserved device name ("con", "nul", "com1", ... also with an extension),
 * no ":" (drive letters, alternate data streams), none of <>"|?* or control
 * characters, and no "." or space at its end, which Windows drops. Linux:
 * any name. */
bool IsSystemFileName(std::string_view name);

/* The text of the rule IsSystemFileName() checks, for job errors; empty
 * where it allows any name. */
extern const char *const kSystemFileNameRule;

/* A path as the system gives it in the core's form: on Windows from the
 * system's code page (in which SourceMod has the game directory) to UTF-8,
 * with "\" between the parts turned into "/"; empty when it cannot be
 * converted. */
std::string FromSystemPath(std::string_view path);

/* Strict UTF-8: no overlong forms, no surrogates, nothing above U+10FFFF. */
bool IsValidUtf8(std::string_view text);

/* Turns an archive entry's stored name into a clean relative path: "\" and
 * "/" separate parts, empty and "." parts are dropped (so "./a//b/" is
 * "a/b"). EntryName for invalid UTF-8, UnsafeEntry for an absolute path or a
 * ".." part. An empty result names the archive's root. */
ErrorCode NormalizeEntryPath(std::string_view stored, std::string &normalized);

/* A path inside an archive a plugin names when creating one: what
 * NormalizeEntryPath() leaves unchanged; empty for the archive's root. */
bool IsCleanArchivePath(std::string_view path);

/* "<path>.<jobId>.smarchive.tmp": unique per job, next to path. */
std::string UniqueTempPath(const std::string &path, uint64_t jobId);

/* Whether name is the last part of a UniqueTempPath() of a file named
 * outputName, for any job id. */
bool IsUniqueTempNameOf(std::string_view name, std::string_view outputName);

/* a + "/" + b, or the one that is not empty. */
std::string JoinPath(const std::string &a, const std::string &b);

/* Everything before the last "/", empty for a single part. */
std::string ParentOf(const std::string &path);

} // namespace smarchive

#endif // SMARCHIVE_CORE_PATHS_H
