#pragma once

// Submodule includes
#include "uncached_io.hpp" // thin_io


#include <atomic>
#include <functional>
#include <stdint.h>

class QString;

enum class ContentComparisonResult {
	Equal,
	Different,
	StreamsDiffer, // Equal contents, but different alternate data streams
	Aborted,
	Error // Either file could not be read; the contents remain unknown, which is not the same as differing
};

// Byte-wise comparison of two files. Progress is reported as the size of each block once it has been compared, rather
// than as a percentage, because only the caller knows the denominator: the file size for a single comparison, the
// total across all pairs for a batch of them.
// Equal contents are followed by the alternate data streams, without progress. Windows only, and only where both volumes
// have such streams: a file on FAT equals one with streams.
// Holds the read buffers, 16 MB: use one object for all pairs of a batch.
class CFileContentComparer
{
public:
	CFileContentComparer();

	[[nodiscard]] ContentComparisonResult compare(const QString& pathA, const QString& pathB,
		const std::atomic<bool>& abort = std::atomic<bool>{false}, const std::function<void (uint64_t bytesCompared)>& onProgress = {});

private:
	const thin_io::uncached_io_buffer _bufferA, _bufferB;
};

// A single pair
ContentComparisonResult compareFileContents(const QString& pathA, const QString& pathB,
	const std::atomic<bool>& abort = std::atomic<bool>{false}, const std::function<void (uint64_t bytesCompared)>& onProgress = {});
