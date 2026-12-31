#pragma once

// Submodule includes
#include "uncached_io.hpp" // thin_io


#include <atomic>
#include <functional>
#include <optional>
#include <span>
#include <stdint.h>
#include <vector>

class QString;

enum class ContentComparisonResult {
	Equal,
	Different,
	StreamsDiffer, // Equal contents, but different alternate data streams
	Aborted,
	Error // Either file could not be read; the contents remain unknown, which is not the same as differing
};

// Byte-wise comparison of files. Progress is reported as the size of each block once it has been compared, rather
// than as a percentage, because only the caller knows the denominator: the file size for a single comparison, the
// total across all pairs for a batch of them.
// Holds the read buffers, 16 MB: use one object for all comparisons of a batch.
class CFileContentComparer
{
public:
	CFileContentComparer();

	// Equal contents are followed by the alternate data streams, without progress. Windows only, and only where both volumes
	// have such streams: a file on FAT equals one with streams.
	[[nodiscard]] ContentComparisonResult compare(const QString& pathA, const QString& pathB,
		const std::atomic<bool>& abort = std::atomic<bool>{false}, const std::function<void (uint64_t bytesCompared)>& onProgress = {});

	// Compares the reference's contents with those of each other file, never their alternate data streams. Returns one result per item of otherPaths.
	// Nullopt if the reference could not be read.
	// Reads each of the other files at most once, and the reference once per few dozen of them.
	// Progress is reported per file: a block equal in N files is reported N times.
	[[nodiscard]] std::optional<std::vector<ContentComparisonResult>> compareContentsWithEach(const QString& referencePath, std::span<const QString> otherPaths,
		const std::atomic<bool>& abort = std::atomic<bool>{false}, const std::function<void (uint64_t bytesCompared)>& onProgress = {});

private:
	const thin_io::uncached_io_buffer _bufferA, _bufferB;
};

// A single pair
ContentComparisonResult compareFileContents(const QString& pathA, const QString& pathB,
	const std::atomic<bool>& abort = std::atomic<bool>{false}, const std::function<void (uint64_t bytesCompared)>& onProgress = {});
