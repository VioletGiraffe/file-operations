#include "filecontentcomparison.h"

#include "fileoperations/operationtesthooks.h"

// Submodule includes
#include "compiler/compiler_warnings_control.h"
#include "file.hpp" // thin_io
#include "qt_paths.hpp" // thin_io
#include "uncached_io.hpp" // thin_io


DISABLE_COMPILER_WARNINGS
#include <QString>
RESTORE_COMPILER_WARNINGS

#ifdef _WIN32
#include <Windows.h>
#endif

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string.h>
#include <utility>

namespace
{

using CacheMode = thin_io::file::sys_cache_mode;

// The contents of a file, or one of its alternate data streams.
// Reads uncached, or cached once the filesystem refuses that.
class CComparedData
{
public:
	using OpenFunction = std::function<bool (thin_io::file&, CacheMode)>;

	explicit CComparedData(OpenFunction openFunction) :
		_open{ std::move(openFunction) }
	{
	}

	[[nodiscard]] bool open()
	{
		return open(CacheMode::NoOsCaching) || open(CacheMode::CachingEnabled);
	}

	[[nodiscard]] const thin_io::file& file() const
	{
		return _file;
	}

	[[nodiscard]] std::optional<uint64_t> size() const
	{
		return _file.size();
	}

	// Requires a buffer of uncached_io_size(length) bytes and an offset that is a multiple of uncached_io_alignment.
	// Fails when the file ends before offset + length.
	[[nodiscard]] bool read(std::byte* buffer, const uint64_t offset, const uint64_t length)
	{
		if (OperationTestHooks::fireHook(OperationTestHooks::Point::CompareContents_Read_Native)) [[unlikely]]
			return false;

		if (readWhole(buffer, offset, length))
			return true;

		return _cacheMode == CacheMode::NoOsCaching && open(CacheMode::CachingEnabled) && readWhole(buffer, offset, length);
	}

private:
	[[nodiscard]] bool open(const CacheMode cacheMode)
	{
		_cacheMode = cacheMode;
		return _open(_file, cacheMode);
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

	const OpenFunction _open;
	thin_io::file _file;
	CacheMode _cacheMode = CacheMode::NoOsCaching;
};

// Fails on anything but a regular file
[[nodiscard]] CComparedData::OpenFunction openContents(const QString& path)
{
	return [nativePath{ thin_io::native_path(path) }](thin_io::file& file, const CacheMode cacheMode) {
		if (!file.open(nativePath.data(), thin_io::file::access_mode::Read, cacheMode))
			return false;

#ifdef _WIN32
		return true; // A directory does not open
#else
		return file.is_regular_file().value_or(false);
#endif
	};
}

constexpr uint64_t blockSize = 8 * 1024 * 1024;

// The buffers are of blockSize bytes
[[nodiscard]] ContentComparisonResult compareData(CComparedData& a, CComparedData& b, std::byte* const bufferA, std::byte* const bufferB,
	const std::atomic<bool>& abort, const std::function<void (uint64_t bytesCompared)>& onProgress)
{
	if (!a.open() || !b.open())
		return ContentComparisonResult::Error;

	const auto size = a.size(), sizeB = b.size();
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
		if (!a.read(bufferA, pos, blockLength)) [[unlikely]]
			return ContentComparisonResult::Error;
		if (abort)
			return ContentComparisonResult::Aborted;
		if (!b.read(bufferB, pos, blockLength)) [[unlikely]]
			return ContentComparisonResult::Error;

		if (::memcmp(bufferA, bufferB, static_cast<size_t>(blockLength)) != 0)
			return ContentComparisonResult::Different;

		if (onProgress)
			onProgress(blockLength);
	}

	return ContentComparisonResult::Equal;
}

#ifdef _WIN32
[[nodiscard]] bool isSameStreamName(const std::wstring& a, const std::wstring& b)
{
	return ::CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// mainFile must outlive the returned function
[[nodiscard]] CComparedData::OpenFunction openAlternateStream(const thin_io::file& mainFile, const std::wstring& name)
{
	return [&mainFile, name](thin_io::file& file, const CacheMode cacheMode) { return file.open_alternate_stream(mainFile, name, cacheMode); };
}

[[nodiscard]] ContentComparisonResult compareAlternateStreams(const thin_io::file& fileA, const thin_io::file& fileB,
	std::byte* const bufferA, std::byte* const bufferB, const std::atomic<bool>& abort)
{
	const auto streamsA = fileA.alternate_streams(), streamsB = fileB.alternate_streams();
	if (!streamsA || !streamsB) [[unlikely]]
		return ContentComparisonResult::Error;

	if (streamsA->empty() != streamsB->empty())
	{
		const auto volumeHasStreams = (streamsA->empty() ? fileA : fileB).volume_has_alternate_streams();
		if (!volumeHasStreams) [[unlikely]]
			return ContentComparisonResult::Error;
		return *volumeHasStreams ? ContentComparisonResult::StreamsDiffer : ContentComparisonResult::Equal;
	}

	if (streamsA->size() != streamsB->size())
		return ContentComparisonResult::StreamsDiffer;

	for (const thin_io::alternate_stream& streamA : *streamsA)
	{
		const auto streamB = std::ranges::find_if(*streamsB, [&streamA](const thin_io::alternate_stream& stream) {
			return isSameStreamName(stream.name, streamA.name);
		});
		if (streamB == streamsB->end())
			return ContentComparisonResult::StreamsDiffer;

		CComparedData dataA{ openAlternateStream(fileA, streamA.name) }, dataB{ openAlternateStream(fileB, streamB->name) };
		const auto result = compareData(dataA, dataB, bufferA, bufferB, abort, {});
		if (result == ContentComparisonResult::Different)
			return ContentComparisonResult::StreamsDiffer;
		if (result != ContentComparisonResult::Equal)
			return result;
	}

	return ContentComparisonResult::Equal;
}
#endif

} // namespace

CFileContentComparer::CFileContentComparer() :
	_bufferA{ thin_io::make_uncached_io_buffer(static_cast<size_t>(blockSize)) },
	_bufferB{ thin_io::make_uncached_io_buffer(static_cast<size_t>(blockSize)) }
{
}

ContentComparisonResult CFileContentComparer::compare(const QString& pathA, const QString& pathB, const std::atomic<bool>& abort,
	const std::function<void (uint64_t bytesCompared)>& onProgress)
{
	CComparedData a{ openContents(pathA) }, b{ openContents(pathB) };
	const auto result = compareData(a, b, _bufferA.get(), _bufferB.get(), abort, onProgress);
#ifdef _WIN32
	if (result == ContentComparisonResult::Equal)
		return compareAlternateStreams(a.file(), b.file(), _bufferA.get(), _bufferB.get(), abort);
#endif
	return result;
}

ContentComparisonResult compareFileContents(const QString& pathA, const QString& pathB, const std::atomic<bool>& abort,
	const std::function<void (uint64_t bytesCompared)>& onProgress)
{
	return CFileContentComparer{}.compare(pathA, pathB, abort, onProgress);
}
