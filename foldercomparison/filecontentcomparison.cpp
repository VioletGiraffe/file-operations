#include "filecontentcomparison.h"

// Submodule includes
#include "compiler/compiler_warnings_control.h"
#include "file.hpp" // thin_io
#include "qt_paths.hpp" // thin_io
#include "uncached_io.hpp" // thin_io


DISABLE_COMPILER_WARNINGS
#include <QString>
RESTORE_COMPILER_WARNINGS

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string.h>

namespace
{

// Reads uncached, or cached once the filesystem refuses that
class CComparedFile
{
public:
	explicit CComparedFile(const QString& path) :
		_path{ thin_io::native_path(path) }
	{
	}

	// Fails on anything but a regular file
	[[nodiscard]] bool open()
	{
		return open(CacheMode::NoOsCaching) || open(CacheMode::CachingEnabled);
	}

	[[nodiscard]] std::optional<uint64_t> size() const
	{
		return _file.size();
	}

	// Requires a buffer of uncached_io_size(length) bytes and an offset that is a multiple of uncached_io_alignment.
	// Fails when the file ends before offset + length.
	[[nodiscard]] bool read(std::byte* buffer, const uint64_t offset, const uint64_t length)
	{
		if (readWhole(buffer, offset, length))
			return true;

		return _cacheMode == CacheMode::NoOsCaching && open(CacheMode::CachingEnabled) && readWhole(buffer, offset, length);
	}

private:
	using CacheMode = thin_io::file::sys_cache_mode;

	[[nodiscard]] bool open(const CacheMode cacheMode)
	{
		_cacheMode = cacheMode;
		if (!_file.open(_path.data(), thin_io::file::access_mode::Read, cacheMode))
			return false;

#ifdef _WIN32
		return true; // A directory does not open
#else
		return _file.is_regular_file().value_or(false);
#endif
	}

	[[nodiscard]] bool readWhole(std::byte* buffer, const uint64_t offset, const uint64_t length)
	{
		const uint64_t requestSize = thin_io::uncached_io_size(length);
		for (uint64_t bytesRead = 0; bytesRead < length; )
		{
			const auto chunk = _file.pread(buffer + bytesRead, requestSize - bytesRead, offset + bytesRead);
			if (!chunk || *chunk == 0)
				return false;

			bytesRead += *chunk;
		}

		return true;
	}

	const decltype(thin_io::native_path(QString{})) _path;
	thin_io::file _file;
	CacheMode _cacheMode = CacheMode::NoOsCaching;
};

constexpr uint64_t blockSize = 8 * 1024 * 1024;

} // namespace

CFileContentComparer::CFileContentComparer() :
	_bufferA{ thin_io::make_uncached_io_buffer(static_cast<size_t>(blockSize)) },
	_bufferB{ thin_io::make_uncached_io_buffer(static_cast<size_t>(blockSize)) }
{
}

ContentComparisonResult CFileContentComparer::compare(const QString& pathA, const QString& pathB, const std::atomic<bool>& abort,
	const std::function<void (uint64_t bytesCompared)>& onProgress)
{
	CComparedFile fileA{ pathA }, fileB{ pathB };
	if (!fileA.open() || !fileB.open())
		return ContentComparisonResult::Error;

	const auto size = fileA.size(), sizeB = fileB.size();
	if (!size || !sizeB) [[unlikely]]
		return ContentComparisonResult::Error;
	if (*size != *sizeB)
		return ContentComparisonResult::Different;

	for (uint64_t pos = 0; pos < *size; pos += blockSize)
	{
		const uint64_t blockLength = std::min(blockSize, *size - pos);

		// Checked before each read: one read from a slow drive takes long
		if (abort)
			return ContentComparisonResult::Aborted;
		if (!fileA.read(_bufferA.get(), pos, blockLength)) [[unlikely]]
			return ContentComparisonResult::Error;
		if (abort)
			return ContentComparisonResult::Aborted;
		if (!fileB.read(_bufferB.get(), pos, blockLength)) [[unlikely]]
			return ContentComparisonResult::Error;

		if (::memcmp(_bufferA.get(), _bufferB.get(), static_cast<size_t>(blockLength)) != 0)
			return ContentComparisonResult::Different;

		if (onProgress)
			onProgress(blockLength);
	}

	return ContentComparisonResult::Equal;
}

ContentComparisonResult compareFileContents(const QString& pathA, const QString& pathB, const std::atomic<bool>& abort,
	const std::function<void (uint64_t bytesCompared)>& onProgress)
{
	return CFileContentComparer{}.compare(pathA, pathB, abort, onProgress);
}
