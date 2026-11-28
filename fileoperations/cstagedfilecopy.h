#pragma once

#include "fileoperationtypes.h"


// Submodule includes
#include "file.hpp" // thin_io
#include "uncached_io.hpp" // thin_io


#include <cstddef>
#include <expected>
#include <functional>
#include <optional>
#include <stdint.h>

// The memory files are copied through, for many copies: allocated by the first that needs it.
// Not used on Windows, where CopyFileEx chooses the portions.
class CTransferBuffer
{
public:
	explicit CTransferBuffer(const uint64_t size) noexcept : _size{ thin_io::uncached_io_size(size) } {}

	[[nodiscard]] uint64_t size() const noexcept { return _size; }
	[[nodiscard]] std::byte* data()
	{
		if (!_buffer)
			_buffer = thin_io::make_uncached_io_buffer(static_cast<size_t>(_size));
		return _buffer.get();
	}

private:
	const uint64_t _size;
	thin_io::uncached_io_buffer _buffer;
};

// One staged copy of one regular file, or of a materialized file link's target: an exclusively created,
// temporary sibling of the destination receives the data and the required source metadata, then atomically becomes
// the destination entry. It is hidden, except for small files on Windows. Move-only; a session that was neither committed nor aborted
// cleans up best-effort in the destructor. The executor owns prompts, retry, progress, and the durability choice.
class CStagedFileCopy
{
public:
	enum class TransferResult
	{
		Transferred,
		Cancelled
	};

	// Receives the contents copied since the previous call: first 0, once the staging file exists. False cancels.
	// Windows: runs inside CopyFileEx.
	using ProgressCallback = std::function<bool (uint64_t bytesCopied)>;

	// Opens the source (following a link) and captures the required metadata and the size from that handle.
	// POSIX: the same handle supplies the contents. Windows: CopyFileEx opens the source again by its path.
	[[nodiscard]] static std::expected<CStagedFileCopy, FailureDetails> begin(CEntryPath source, CEntryPath destination);

	CStagedFileCopy(CStagedFileCopy&& other) noexcept;
	CStagedFileCopy(const CStagedFileCopy&) = delete;
	CStagedFileCopy& operator=(const CStagedFileCopy&) = delete;
	CStagedFileCopy& operator=(CStagedFileCopy&&) = delete;
	~CStagedFileCopy();

	// Exclusively creates the staging sibling and copies the contents into it. Called once.
	// POSIX: at most the captured size, with the staging file's size fixed and its space best-effort preallocated first.
	[[nodiscard]] std::expected<TransferResult, FailureDetails> transfer(CTransferBuffer& buffer, const ProgressCallback& onProgress);

	// Flushes per the durability policy, applies the captured metadata, and publishes the staging file as the
	// destination entry. The publishing rename is the last action, so the only two outcomes are
	// failure-before-publication and successful publication.
	[[nodiscard]] std::expected<void, FailureDetails> commit(ReplacementMode replacement, CommitDurability durability);

	// Removes the staging data of a not-yet-published session; reports what could not be cleaned up.
	// One-shot: after abort(), the destructor does not retry.
	[[nodiscard]] std::expected<void, FailureDetails> abort();

private:
	CStagedFileCopy(CEntryPath source, CEntryPath destination, const thin_io::entry_times& sourceTimes, thin_io::file_permissions sourcePermissions,
					uint64_t sourceSize) noexcept;

#ifdef _WIN32
	[[nodiscard]] std::expected<void, FailureDetails> flushStagingFile();
#else
	[[nodiscard]] std::expected<void, FailureDetails> createStagingFile();
	[[nodiscard]] std::expected<void, FailureDetails> readSource(std::byte* data, uint64_t offset, uint64_t length);
	[[nodiscard]] std::expected<void, FailureDetails> writeStaging(std::byte* data, uint64_t offset, uint64_t length);
#endif
	[[nodiscard]] static std::optional<NativeErrorCode> removeStagingFile(const CEntryPath& stagingPath);

	enum class State
	{
		Opened,
		ReadyToCommit,
		Committed,
		Aborted,
		MovedFrom
	};

	CEntryPath _sourcePath;
	CEntryPath _destinationPath;
	std::optional<CEntryPath> _stagingPath; // Set while the staging file may exist
#ifndef _WIN32
	thin_io::file _sourceFile;
	thin_io::file _stagingFile;
	bool _sourceUncached = false;
	bool _stagingUncached = false;
#else
	bool _stagingPermissionsChanged = false; // From what CopyFileEx copied; commit() settles them
#endif
	thin_io::entry_times _sourceTimes; // Access time already cleared: it is never transferred
	thin_io::file_permissions _sourcePermissions;
	uint64_t _sourceSize = 0;
	State _state = State::Opened;
};
