/* Copyright 2026 ETF2L Contributors, Dave
 *
 * The file system calls both platforms share, built on their own. */
#include "fs.h"
#include "paths.h"

namespace smarchive {

namespace fs {

bool CreateParentDirectories(const std::string &filePath)
{
	return CreateDirectories(ParentOf(filePath));
}

void RemoveAbandonedTemps(const std::string &outputPath)
{
	size_t separator = outputPath.rfind('/');
	std::string directoryPath = separator == std::string::npos ? "." : outputPath.substr(0, separator);
	std::string outputName = separator == std::string::npos ? outputPath : outputPath.substr(separator + 1);
	std::vector<std::string> names;
	if (!ListDirectory(directoryPath.empty() ? "/" : directoryPath, names))
		return;
	for (const std::string &name : names)
		if (IsUniqueTempNameOf(name, outputName))
			RemoveIfAbandoned(directoryPath + "/" + name);
}

} // namespace fs

} // namespace smarchive
