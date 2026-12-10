#include "cstagedfilecopy.h"

#include "cfilesystemmutator.h"
#include "operationtesthooks.h"
#include "thiniobridge.h"


// Submodule includes
#include "assert/advanced_assert.h"
#include "compiler/compiler_warnings_control.h"
#include "fs.hpp" // thin_io
#include "lang/utils.hpp" // mv()


DISABLE_COMPILER_WARNINGS
#include <QStringBuilder>
#include <QUuid>
RESTORE_COMPILER_WARNINGS

#ifndef _WIN32
#include <errno.h>
#endif

#include <algorithm>
#include <string.h>
#include <utility>

using OperationTestHooks::fireHook;
using OperationTestHooks::Point;

namespace
{

FailureDetails makeFailure(const FailedAction action, const CEntryPath& path, const NativeErrorCode code)
{
	return FailureDetails{ action, path, makeFileSystemError(code) };
}

std::unexpected<FailureDetails> fail(const FailedAction action, const CEntryPath& path, const NativeErrorCode code)
{
	return std::unexpected{ makeFailure(action, path, code) };
}

// Files below this size are written through the system cache: doc/transfer-performance.md, "Copies to a hard disk"
constexpr uint64_t uncachedWriteThreshold = 512 * 1024;

#ifdef _WIN32
// Smaller staging files stay visible: hiding one took about 15% of a 4 KB or 64 KB copy (doc/transfer-performance.md, "Hiding the staging file")
constexpr uint64_t hiddenStagingThreshold = 512 * 1024;
#endif

constexpr int maxStagingNameAttempts = 10;

// The .tmp extension keeps OneDrive from uploading it ("Temporary TMP files don't sync to OneDrive"), a leftover one included
[[nodiscard]] CEntryPath newStagingPath(const CEntryPath& destination)
{
	return destination.parent().child(
		QStringLiteral(".file-commander-copy-") % QUuid::createUuid().toString(QUuid::WithoutBraces) % QStringLiteral(".tmp"));
}

[[nodiscard]] std::unexpected<FailureDetails> failSourceChanged(const CEntryPath& source)
{
	return std::unexpected{ FailureDetails{ FailedAction::ReadSource, source,
		CFileSystemError{ FileErrorCategory::IoFailure, 0, QStringLiteral("The file changed while it was being copied") } } };
}

[[nodiscard]] std::unexpected<FailureDetails> failNoUniqueStagingName(const CEntryPath& destination)
{
	return std::unexpected{ FailureDetails{ FailedAction::PrepareStagingFile, destination.parent(),
		CFileSystemError{ FileErrorCategory::AlreadyExists, 0, QStringLiteral("Could not create a unique temporary file next to the destination") } } };
}

#ifndef _WIN32

// After a failed uncached transfer: a filesystem may accept an uncached open and refuse the I/O
[[nodiscard]] bool switchToCached(thin_io::file& file, bool& uncached, const NativeErrorCode failure)
{
	return failure == EINVAL && std::exchange(uncached, false) && file.enable_caching();
}

// Preallocation is an optimization, so a filesystem that cannot service it must not fail the copy.
// The arguments are validated by construction, which is what makes the invalid-argument code here mean
// "cannot service the request" rather than a real argument error.
bool isUnsupportedPreallocationError(const NativeErrorCode code) noexcept
{
	return classifyNativeError(code) == FileErrorCategory::Unsupported || code == EINVAL;
}

#endif // _WIN32

} // namespace

std::expected<CStagedFileCopy, FailureDetails> CStagedFileCopy::begin(CEntryPath source, CEntryPath destination)
{
	assert_debug_only(!destination.isRoot());

	thin_io::file sourceFile;
	const auto sourceNative = thinIoPath(source);
#ifdef _WIN32
	if (!sourceFile.open(nativeCStr(sourceNative), thin_io::file::access_mode::Read)) [[unlikely]]
		return fail(FailedAction::ReadSource, source, captureNativeError());
#else
	const bool sourceUncached = sourceFile.open(nativeCStr(sourceNative), thin_io::file::access_mode::Read, thin_io::file::sys_cache_mode::NoOsCaching);
	if (!sourceUncached && !sourceFile.open(nativeCStr(sourceNative), thin_io::file::access_mode::Read)) [[unlikely]]
		return fail(FailedAction::ReadSource, source, captureNativeError());

	const auto sourceIsRegularFile = sourceFile.is_regular_file();
	if (!sourceIsRegularFile) [[unlikely]]
		return fail(FailedAction::ReadSource, source, captureNativeError());
	if (!*sourceIsRegularFile) [[unlikely]]
	{
		return std::unexpected{ FailureDetails{ FailedAction::ReadSource, source,
			CFileSystemError{ FileErrorCategory::Unsupported, 0, QStringLiteral("The opened source is not a regular file") } } };
	}
#endif

	// Metadata comes from the open handle, which follows a link being materialized.
	thin_io::entry_times sourceTimes;
	thin_io::file_permissions sourcePermissions;
	if (const auto forcedError = fireHook(Point::StagedCopy_CaptureMetadata_Native))
		return fail(FailedAction::PreserveFileMetadata, source, *forcedError);

	if (const auto times = sourceFile.times(); times) [[likely]]
		sourceTimes = *times;
	else
		return fail(FailedAction::PreserveFileMetadata, source, captureNativeError());
	sourceTimes.last_access = {}; // Never transferred: reading the source for this copy already changed it

	if (const auto permissions = sourceFile.permissions(); permissions) [[likely]]
		sourcePermissions = *permissions;
	else
		return fail(FailedAction::PreserveFileMetadata, source, captureNativeError());

	uint64_t sourceSize = 0;
	if (const auto size = sourceFile.size(); size) [[likely]]
		sourceSize = *size;
	else
		return fail(FailedAction::ReadSource, source, captureNativeError());

	CStagedFileCopy session{ mv(source), mv(destination), sourceTimes, sourcePermissions, sourceSize };
#ifndef _WIN32
	session._sourceFile = mv(sourceFile);
	session._sourceUncached = sourceUncached;
#endif
	return session;
}

CStagedFileCopy::CStagedFileCopy(CEntryPath source, CEntryPath destination, const thin_io::entry_times& sourceTimes,
								 const thin_io::file_permissions sourcePermissions, const uint64_t sourceSize) noexcept
	: _sourcePath{ mv(source) }
	, _destinationPath{ mv(destination) }
	, _sourceTimes{ sourceTimes }
	, _sourcePermissions{ sourcePermissions }
	, _sourceSize{ sourceSize }
{
}

CStagedFileCopy::CStagedFileCopy(CStagedFileCopy&& other) noexcept
	: _sourcePath{ mv(other._sourcePath) }
	, _destinationPath{ mv(other._destinationPath) }
	, _stagingPath{ mv(other._stagingPath) }
#ifndef _WIN32
	, _sourceFile{ mv(other._sourceFile) }
	, _stagingFile{ mv(other._stagingFile) }
	, _sourceUncached{ other._sourceUncached }
	, _stagingUncached{ other._stagingUncached }
#else
	, _stagingPermissionsChanged{ other._stagingPermissionsChanged }
#endif
	, _sourceTimes{ other._sourceTimes }
	, _sourcePermissions{ other._sourcePermissions }
	, _sourceSize{ other._sourceSize }
	, _state{ other._state }
{
	other._state = State::MovedFrom;
}

CStagedFileCopy::~CStagedFileCopy()
{
	// Safety net only; the executor is expected to commit or abort explicitly.
	if (_state == State::Opened || _state == State::ReadyToCommit)
		(void)abort();
}

#ifdef _WIN32

std::expected<CStagedFileCopy::TransferResult, FailureDetails> CStagedFileCopy::transfer(CTransferBuffer&, const ProgressCallback& onProgress)
{
	assert_debug_only(_state == State::Opened);

	const auto sourceNative = thinIoPath(_sourcePath);
	const auto caching = _sourceSize < uncachedWriteThreshold ? thin_io::copy_caching::cached : thin_io::copy_caching::uncached;
	for (int attempt = 0; attempt < maxStagingNameAttempts; ++attempt)
	{
		const CEntryPath candidate = newStagingPath(_destinationPath);
		const auto stagingNative = thinIoPath(candidate);
		if (const auto forcedError = fireHook(Point::StagedCopy_CreateStaging_Native))
		{
			if (classifyNativeError(*forcedError) != FileErrorCategory::AlreadyExists)
				return fail(FailedAction::PrepareStagingFile, candidate, *forcedError);
			continue;
		}

		uint64_t reported = 0;
		bool hidingPending = _sourceSize >= hiddenStagingThreshold;
		bool cancelled = false;
		std::optional<NativeErrorCode> forcedWriteError;
		const auto onCopyProgress = [&](const uint64_t bytesCopied) {
			if (hidingPending)
			{
				// Cosmetic, so best-effort: hides the in-progress temporary from destination listings. commit() settles the final state.
				(void)thin_io::set_permissions(nativeCStr(stagingNative),
					{ .read_only = _sourcePermissions.read_only, .hidden = true, .system = _sourcePermissions.system }, thin_io::link_behavior::do_not_follow);
				_stagingPermissionsChanged = true;
				hidingPending = false;
			}

			// A source another program is writing may be larger by now than the size the progress totals count
			const uint64_t contents = std::min(bytesCopied, _sourceSize);
			if (!onProgress(contents - std::exchange(reported, contents)))
			{
				cancelled = true;
				return false;
			}

			if (reported < _sourceSize)
				forcedWriteError = fireHook(Point::StagedCopy_WriteStaging_Native);
			return !forcedWriteError;
		};

		_stagingPath = candidate;
		const auto copied = thin_io::copy_file(nativeCStr(sourceNative), nativeCStr(stagingNative), caching, onCopyProgress);
		if (copied)
		{
			// CopyFileEx succeeds on a source that another program shortens meanwhile, and fills the rest of the copy with zeros.
			// It does not promise to report the end of the copy, so a short report alone is not a failure.
			if (reported < _sourceSize) [[unlikely]]
			{
				const auto status = thin_io::get_entry_status(nativeCStr(sourceNative), thin_io::link_behavior::follow);
				if (!status) [[unlikely]]
					return fail(FailedAction::ReadSource, _sourcePath, status.error().native_code);
				// The time: a file shortened and extended again
				if (status->logical_size.value_or(0) < _sourceSize || status->times.last_write != _sourceTimes.last_write)
					return failSourceChanged(_sourcePath);
			}

			_state = State::ReadyToCommit;
			return TransferResult::Transferred;
		}

		if (cancelled)
			return TransferResult::Cancelled;
		if (forcedWriteError)
			return fail(FailedAction::WriteDestination, _destinationPath, *forcedWriteError);

		const NativeErrorCode errorCode = copied.error().native_code;
		switch (classifyNativeError(errorCode))
		{
		case FileErrorCategory::AlreadyExists:
			_stagingPath.reset(); // Not this session's file: another attempt with a fresh name
			break;
		case FileErrorCategory::NotEnoughSpace:
			return fail(FailedAction::WriteDestination, _destinationPath, errorCode);
		default:
			return fail(FailedAction::CopyContents, _sourcePath, errorCode);
		}
	}

	return failNoUniqueStagingName(_destinationPath);
}

#else

// The exclusive create is the collision check; a (vanishingly unlikely) name collision just means
// another attempt with a fresh unique name.
std::expected<void, FailureDetails> CStagedFileCopy::createStagingFile()
{
	using file = thin_io::file;

	for (int attempt = 0; attempt < maxStagingNameAttempts && !_stagingPath; ++attempt)
	{
		CEntryPath candidate = newStagingPath(_destinationPath);

		NativeErrorCode errorCode{};
		if (const auto forcedError = fireHook(Point::StagedCopy_CreateStaging_Native))
			errorCode = *forcedError;
		else
		{
			const auto candidateNative = thinIoPath(candidate);
			const auto create = [&](const file::sys_cache_mode cacheMode) {
				if (_stagingFile.open(nativeCStr(candidateNative), file::access_mode::Write, file::open_disposition::CreateNew, cacheMode))
					return true;
				errorCode = captureNativeError();
				return false;
			};

			_stagingUncached = _sourceSize >= uncachedWriteThreshold && create(file::sys_cache_mode::NoOsCaching);
			bool created = _stagingUncached;
			if (!created)
			{
				// Linux: an uncached open that the filesystem refuses may still create the file
				if (_sourceSize >= uncachedWriteThreshold && classifyNativeError(errorCode) != FileErrorCategory::AlreadyExists)
					(void)thin_io::remove_entry(nativeCStr(candidateNative));
				created = create(file::sys_cache_mode::CachingEnabled);
			}
			if (created)
			{
				_stagingPath = mv(candidate);
				break;
			}
		}

		if (classifyNativeError(errorCode) != FileErrorCategory::AlreadyExists)
			return fail(FailedAction::PrepareStagingFile, candidate, errorCode);
	}
	if (!_stagingPath) [[unlikely]]
		return failNoUniqueStagingName(_destinationPath);

	// The final logical size first, then best-effort physical reservation, so storage exhaustion surfaces
	// here rather than mid-transfer and the file is less likely to fragment.
	if (const auto forcedError = fireHook(Point::StagedCopy_ResizeStaging_Native))
		return fail(FailedAction::PrepareStagingFile, *_stagingPath, *forcedError);
	if (!_stagingFile.resize(_sourceSize)) [[unlikely]]
		return fail(FailedAction::PrepareStagingFile, *_stagingPath, captureNativeError());

	NativeErrorCode preallocationError{};
	bool preallocationFailed = false;
	if (const auto forcedError = fireHook(Point::StagedCopy_PreallocateStaging_Native))
	{
		preallocationError = *forcedError;
		preallocationFailed = true;
	}
	else if (!_stagingFile.preallocate(_sourceSize))
	{
		preallocationError = captureNativeError();
		preallocationFailed = true;
	}
	if (preallocationFailed && !isUnsupportedPreallocationError(preallocationError)) [[unlikely]]
		return fail(FailedAction::PrepareStagingFile, *_stagingPath, preallocationError);

	return {};
}

// data must hold uncached_io_size(length) bytes
std::expected<void, FailureDetails> CStagedFileCopy::readSource(std::byte* const data, const uint64_t offset, const uint64_t length)
{
	const uint64_t requestSize = thin_io::uncached_io_size(length);
	for (uint64_t done = 0; done < length; )
	{
		const auto bytesRead = _sourceFile.pread(data + done, requestSize - done, offset + done);
		if (!bytesRead) [[unlikely]]
		{
			const NativeErrorCode errorCode = captureNativeError();
			if (switchToCached(_sourceFile, _sourceUncached, errorCode))
				continue;
			return fail(FailedAction::ReadSource, _sourcePath, errorCode);
		}
		if (*bytesRead == 0) [[unlikely]]
			return failSourceChanged(_sourcePath);
		done += *bytesRead;
	}
	return {};
}

// Pads the last portion of an uncached file to a whole sector: data must hold uncached_io_size(length) bytes
std::expected<void, FailureDetails> CStagedFileCopy::writeStaging(std::byte* const data, const uint64_t offset, const uint64_t length)
{
	if (const auto forcedError = fireHook(Point::StagedCopy_WriteStaging_Native))
		return fail(FailedAction::WriteDestination, _destinationPath, *forcedError);

	const uint64_t size = _stagingUncached ? thin_io::uncached_io_size(length) : length;
	::memset(data + length, 0, static_cast<size_t>(size - length));
	for (uint64_t done = 0; done < size; )
	{
		const auto written = _stagingFile.pwrite(data + done, size - done, offset + done);
		if (!written) [[unlikely]]
		{
			const NativeErrorCode errorCode = captureNativeError();
			if (switchToCached(_stagingFile, _stagingUncached, errorCode))
				continue;
			return fail(FailedAction::WriteDestination, _destinationPath, errorCode);
		}
		if (*written == 0) [[unlikely]] // Would stall the loop forever
			return std::unexpected{ FailureDetails{ FailedAction::WriteDestination, _destinationPath,
				CFileSystemError{ FileErrorCategory::IoFailure, 0, QStringLiteral("Zero bytes written to the staging file") } } };
		done += *written;
	}
	return {};
}

std::expected<CStagedFileCopy::TransferResult, FailureDetails> CStagedFileCopy::transfer(CTransferBuffer& buffer, const ProgressCallback& onProgress)
{
	assert_debug_only(_state == State::Opened);

	if (auto created = createStagingFile(); !created) [[unlikely]]
		return std::unexpected{ mv(created.error()) };
	if (!onProgress(0))
		return TransferResult::Cancelled;

	const bool padded = _stagingUncached && _sourceSize != thin_io::uncached_io_size(_sourceSize);
	for (uint64_t offset = 0; offset < _sourceSize; offset += buffer.size())
	{
		const uint64_t length = std::min(buffer.size(), _sourceSize - offset);
		if (auto read = readSource(buffer.data(), offset, length); !read) [[unlikely]]
			return std::unexpected{ mv(read.error()) };
		if (auto written = writeStaging(buffer.data(), offset, length); !written) [[unlikely]]
			return std::unexpected{ mv(written.error()) };
		if (!onProgress(length))
			return TransferResult::Cancelled;
	}

	if (padded && !_stagingFile.resize(_sourceSize)) [[unlikely]]
		return fail(FailedAction::WriteDestination, _destinationPath, captureNativeError());

	_state = State::ReadyToCommit;
	return TransferResult::Transferred;
}

#endif // _WIN32

std::expected<void, FailureDetails> CStagedFileCopy::commit(const ReplacementMode replacement, const CommitDurability durability)
{
	assert_debug_only(_state == State::ReadyToCommit);

	if (durability == CommitDurability::FlushBeforePublish)
	{
		if (const auto forcedError = fireHook(Point::StagedCopy_FlushStaging_Native))
			return fail(FailedAction::WriteDestination, _destinationPath, *forcedError);
#ifdef _WIN32
		if (auto flushed = flushStagingFile(); !flushed) [[unlikely]]
			return flushed;
#else
		if (!_stagingFile.fdatasync()) [[unlikely]]
			return fail(FailedAction::WriteDestination, _destinationPath, captureNativeError());
#endif
	}

	if (const auto forcedError = fireHook(Point::StagedCopy_ApplyMetadata_Native))
		return fail(FailedAction::PreserveFileMetadata, _destinationPath, *forcedError);
#ifdef _WIN32
	// By path: an attribute handle opens whatever sharing mode other programs hold the file with
	const auto stagingNative = thinIoPath(*_stagingPath);
	if (!thin_io::set_times(nativeCStr(stagingNative), _sourceTimes)) [[unlikely]]
		return fail(FailedAction::PreserveFileMetadata, _destinationPath, captureNativeError());
	// CopyFileEx copied the source's permissions
	if (_stagingPermissionsChanged)
	{
		if (const auto applied = thin_io::set_permissions(nativeCStr(stagingNative), _sourcePermissions, thin_io::link_behavior::do_not_follow); !applied) [[unlikely]]
			return fail(FailedAction::PreserveFileMetadata, _destinationPath, applied.error().native_code);
	}
#else
	if (!_stagingFile.set_times(_sourceTimes)) [[unlikely]]
		return fail(FailedAction::PreserveFileMetadata, _destinationPath, captureNativeError());
	if (!_stagingFile.set_permissions(_sourcePermissions)) [[unlikely]]
		return fail(FailedAction::PreserveFileMetadata, _destinationPath, captureNativeError());

	(void)_sourceFile.close(); // A read-side close failure puts no data at risk

	if (const auto forcedError = fireHook(Point::StagedCopy_CloseStaging_Native))
		return fail(FailedAction::WriteDestination, _destinationPath, *forcedError);
	if (!_stagingFile.close()) [[unlikely]]
		return fail(FailedAction::WriteDestination, _destinationPath, captureNativeError());
#endif

	if (auto published = CFileSystemMutator::renameEntry(*_stagingPath, _destinationPath, replacement); !published) [[unlikely]]
		return std::unexpected{ FailureDetails{ FailedAction::PublishDestination, _destinationPath, mv(published.error()) } };

	_state = State::Committed;
	return {};
}

#ifdef _WIN32
std::expected<void, FailureDetails> CStagedFileCopy::flushStagingFile()
{
	using file = thin_io::file;

	const auto stagingNative = thinIoPath(*_stagingPath);
	if (_sourcePermissions.read_only) // Copied by CopyFileEx; denies the write access that flushing requires
	{
		_stagingPermissionsChanged = true;
		if (const auto writable = thin_io::set_permissions(nativeCStr(stagingNative), { .read_only = false, .hidden = true, .system = false },
			thin_io::link_behavior::do_not_follow); !writable) [[unlikely]]
			return fail(FailedAction::WriteDestination, _destinationPath, writable.error().native_code);
	}

	file stagingFile;
	if (!stagingFile.open(nativeCStr(stagingNative), file::access_mode::Write, file::open_disposition::OpenExisting, file::sys_cache_mode::CachingEnabled,
			file::sharing_mode::ShareRead | file::sharing_mode::ShareWrite | file::sharing_mode::ShareDelete)
		|| !stagingFile.fdatasync() || !stagingFile.close()) [[unlikely]]
		return fail(FailedAction::WriteDestination, _destinationPath, captureNativeError());
	return {};
}
#endif

std::expected<void, FailureDetails> CStagedFileCopy::abort()
{
	assert_debug_only(_state == State::Opened || _state == State::ReadyToCommit);
	_state = State::Aborted; // One-shot even on failure: the destructor must not retry a reported cleanup

	std::optional<NativeErrorCode> cleanupErrorCode;
#ifndef _WIN32
	(void)_sourceFile.close(); // A read-side close failure puts no data at risk
	if (_stagingFile.is_open() && !_stagingFile.close()) [[unlikely]]
		cleanupErrorCode = captureNativeError();
#endif

	if (!_stagingPath)
		return {};
	if (const auto removalErrorCode = removeStagingFile(*_stagingPath)) [[unlikely]]
		cleanupErrorCode = removalErrorCode; // Staging data left behind outweighs a close failure in the report
	if (cleanupErrorCode) [[unlikely]]
		return fail(FailedAction::CleanupStaging, *_stagingPath, *cleanupErrorCode);
	return {};
}

// nullopt on success, which includes a file that is gone already: CopyFileEx removes the file of a failed copy.
// The staging file may already be read-only (copied from a read-only source), which fails Windows deletion
// with PermissionDenied - remediated and retried once.
std::optional<NativeErrorCode> CStagedFileCopy::removeStagingFile(const CEntryPath& stagingPath)
{
	const auto stagingNative = thinIoPath(stagingPath);

	NativeErrorCode errorCode;
	if (const auto forcedError = fireHook(Point::StagedCopy_RemoveStaging_Native))
		errorCode = *forcedError;
	else if (const auto removed = thin_io::remove_entry(nativeCStr(stagingNative)))
		return {};
	else
		errorCode = removed.error().native_code;

	if (classifyNativeError(errorCode) == FileErrorCategory::NotFound)
		return {};

	if (classifyNativeError(errorCode) == FileErrorCategory::PermissionDenied)
	{
		const EntrySnapshot stagingEntry{ stagingPath, OperationEntryKind::RegularFile, 0 };
		if (CFileSystemMutator::setEntryWritable(stagingEntry, true).has_value() && thin_io::remove_entry(nativeCStr(stagingNative)))
			return {};
	}

	return errorCode; // The original failure explains the cleanup problem better than a retry side effect would
}
