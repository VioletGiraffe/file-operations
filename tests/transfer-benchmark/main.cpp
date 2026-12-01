// Times comparing and copying files by each way of reading and writing them, and how much the system cache grows by each.
// How to run it, and what to check before trusting the numbers: doc/testing.md, "Transfer benchmark".

#include "fileoperations/centrypath.h"
#include "fileoperations/cstagedfilecopy.h"

#include "foldercomparison/filecontentcomparison.h"


// Submodule includes
#include "compiler/compiler_warnings_control.h"
#include "file.hpp" // thin_io
#include "qt_paths.hpp" // thin_io
#include "uncached_io.hpp" // thin_io
#include "utility/performance_cores.hpp"
#include "utility/power_throttling.hpp"


DISABLE_COMPILER_WARNINGS
#include <QByteArray>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QString>
#include <QStringList>
#include <QTemporaryDir>
RESTORE_COMPILER_WARNINGS

#ifdef _WIN32
#include <Windows.h>
#include <Psapi.h> // Requires Windows.h first
#elif defined(__linux__)
#include <fcntl.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <random>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using Clock = std::chrono::steady_clock;
using CacheMode = thin_io::file::sys_cache_mode;
using AccessMode = thin_io::file::access_mode;
using Disposition = thin_io::file::open_disposition;

[[noreturn]] static void fail(const QString& message)
{
	fprintf(stderr, "%s\n", qUtf8Printable(message));
	exit(EXIT_FAILURE);
}

[[noreturn]] static void fail(const FailureDetails& failure)
{
	fail(QStringLiteral("%1: %2 (native error %3)").arg(failure.path.value(), failure.filesystemError.diagnostic).arg(failure.filesystemError.nativeCode));
}

[[nodiscard]] static double secondsSince(const Clock::time_point start)
{
	return std::chrono::duration<double>(Clock::now() - start).count();
}

// --- The files ---

struct FileSet
{
	const char* name;
	uint64_t fileSize;
	size_t fileCount;
};

// 740 MB per variant, from many small files, where the cost per file dominates, to one file large enough to stream
static constexpr FileSet fileSets[] = {
	{ "4k", 4ull << 10, 1024 }, { "64k", 64ull << 10, 512 }, { "1m", 1ull << 20, 64 }, { "16m", 16ull << 20, 8 }, { "512m", 512ull << 20, 1 }
};

// Every variant has files of its own, so that one remount leaves each variant's files cold for the round.
//   compare: <source>/<variant>/<set>/<n> against its identical copy <destination>/<variant>/<set>/<n>
//   copy: <source>/<variant>/<set>/<n> to <destination>/copied/<variant>/<set>/<n>
[[nodiscard]] static QString setFolder(const QString& root, const QString& variant, const FileSet& set)
{
	return QDir{ root }.filePath(variant + '/' + set.name);
}

[[nodiscard]] static QString copiedRoot(const QString& destinationRoot)
{
	return QDir{ destinationRoot }.filePath(QStringLiteral("copied"));
}

// --- I/O ---

// The engine's chunk: CFileOperationJob's default
static constexpr uint64_t copyChunkSize = 8ull << 20;

[[nodiscard]] static thin_io::file openFile(const QString& path, const AccessMode access, const Disposition disposition, const CacheMode cacheMode)
{
	thin_io::file file;
	const auto nativePath = thin_io::native_path(path);
	if (!file.open(nativePath.data(), access, disposition, cacheMode))
		fail("Cannot open " + path);
	return file;
}

[[nodiscard]] static CEntryPath entryPath(const QString& path)
{
	auto parsed = parseOperationPath(path);
	if (!parsed)
		fail("Not an operation path: " + path);
	return std::move(*parsed);
}

// Reads one file's chunk on its own thread while the caller reads the other file's
class BackgroundReader
{
public:
	BackgroundReader() : _thread{ [this] { run(); } } {}

	~BackgroundReader()
	{
		{
			std::lock_guard lock{ _mutex };
			_quit = true;
		}
		_wake.notify_all();
		_thread.join();
	}

	BackgroundReader(const BackgroundReader&) = delete;
	BackgroundReader& operator=(const BackgroundReader&) = delete;

	// The file and the buffer belong to the reader until wait() returns
	void start(thin_io::file& file, std::byte* const buffer, const uint64_t size)
	{
		{
			std::lock_guard lock{ _mutex };
			_task = Task{ &file, buffer, size };
		}
		_wake.notify_all();
	}

	// What read() returned
	[[nodiscard]] std::optional<uint64_t> wait()
	{
		std::unique_lock lock{ _mutex };
		_done.wait(lock, [this] { return !_task; });
		return _result;
	}

private:
	struct Task
	{
		thin_io::file* file;
		std::byte* buffer;
		uint64_t size;
	};

	void run()
	{
		std::unique_lock lock{ _mutex };
		for (;;)
		{
			_wake.wait(lock, [this] { return _quit || _task; });
			if (_quit)
				return;

			const Task task = *_task;
			lock.unlock();
			const auto bytesRead = task.file->read(task.buffer, task.size);
			lock.lock();

			_result = bytesRead;
			_task.reset();
			_done.notify_all();
		}
	}

	std::mutex _mutex;
	std::condition_variable _wake;
	std::condition_variable _done;
	std::optional<Task> _task;
	std::optional<uint64_t> _result;
	bool _quit = false;
	std::thread _thread; // Last: it starts using the members above as soon as it is constructed
};

struct ReadBuffers
{
	explicit ReadBuffers(const uint64_t chunkSize, const bool parallel) :
		a{ thin_io::make_uncached_io_buffer(static_cast<size_t>(chunkSize)) }, b{ thin_io::make_uncached_io_buffer(static_cast<size_t>(chunkSize)) },
		reader{ parallel ? std::make_unique<BackgroundReader>() : nullptr }
	{}

	thin_io::uncached_io_buffer a;
	thin_io::uncached_io_buffer b;
	std::unique_ptr<BackgroundReader> reader;
};

// Whole sectors, as uncached reads require, and no further than the end of the file: a larger uncached request is slower
[[nodiscard]] static uint64_t readRequestSize(const uint64_t chunkSize, const uint64_t remaining)
{
	return std::min(chunkSize, thin_io::uncached_io_size(remaining));
}

// With buffers.reader, the second file is read on that thread while this one reads the first
[[nodiscard]] static bool compareByReading(const QString& pathA, const QString& pathB, const uint64_t chunkSize, const CacheMode cacheMode, ReadBuffers& buffers)
{
	thin_io::file fileA = openFile(pathA, AccessMode::Read, Disposition::OpenExisting, cacheMode);
	thin_io::file fileB = openFile(pathB, AccessMode::Read, Disposition::OpenExisting, cacheMode);
	const auto size = fileA.size();
	const auto sizeB = fileB.size();
	if (!size || !sizeB)
		fail("Cannot size " + pathA + " or " + pathB);
	if (*size != *sizeB)
		return false;

	for (uint64_t offset = 0; offset < *size;)
	{
		const uint64_t request = readRequestSize(chunkSize, *size - offset);
		if (buffers.reader)
			buffers.reader->start(fileB, buffers.b.get(), request);
		const auto readA = fileA.read(buffers.a.get(), request);
		const auto readB = buffers.reader ? buffers.reader->wait() : fileB.read(buffers.b.get(), request);
		if (!readA || !readB)
			fail("Cannot read " + pathA + " or " + pathB);

		// Nothing read before the end: the file shrank after its size was read
		if (*readA == 0 || *readA != *readB || ::memcmp(buffers.a.get(), buffers.b.get(), static_cast<size_t>(*readA)) != 0)
			return false;
		offset += *readA;
	}
	return true;
}

enum class Prefetch
{
	No,
	Yes // Windows only
};

[[nodiscard]] static bool compareMapped(const QString& pathA, const QString& pathB, [[maybe_unused]] const Prefetch prefetch)
{
	QFile fileA{ pathA }, fileB{ pathB };
	if (!fileA.open(QFile::ReadOnly) || !fileB.open(QFile::ReadOnly))
		fail("Cannot open " + pathA + " or " + pathB);

	const qint64 size = fileA.size();
	if (size != fileB.size())
		return false;

	static constexpr qint64 blockSize = 1024 * 1024;
	for (qint64 pos = 0; pos < size; pos += blockSize)
	{
		const qint64 blockLength = std::min(blockSize, size - pos);
		uchar* const dataA = fileA.map(pos, blockLength);
		uchar* const dataB = fileB.map(pos, blockLength);
		if (!dataA || !dataB)
			fail("Cannot map " + pathA + " or " + pathB);

#ifdef _WIN32
		if (prefetch == Prefetch::Yes)
		{
			WIN32_MEMORY_RANGE_ENTRY ranges[] = { { dataA, static_cast<SIZE_T>(blockLength) }, { dataB, static_cast<SIZE_T>(blockLength) } };
			if (!::PrefetchVirtualMemory(::GetCurrentProcess(), std::size(ranges), ranges, 0))
				fail("Cannot prefetch " + pathA + " or " + pathB);
		}
#endif

		const bool blockEqual = ::memcmp(dataA, dataB, static_cast<size_t>(blockLength)) == 0;
		fileA.unmap(dataA);
		fileB.unmap(dataB);
		if (!blockEqual)
			return false;
	}
	return true;
}

// The copies flush nothing: measure() flushes the destination volume once per set

// The staged copy's I/O without its staging name, metadata and rename: create, set the size, preallocate, write
static void copyByReading(const QString& source, const QString& destination, const CacheMode readMode, const CacheMode writeMode, thin_io::uncached_io_buffer& buffer)
{
	thin_io::file sourceFile = openFile(source, AccessMode::Read, Disposition::OpenExisting, readMode);
	thin_io::file destinationFile = openFile(destination, AccessMode::Write, Disposition::CreateNew, writeMode);
	const auto size = sourceFile.size();
	if (!size || !destinationFile.resize(*size))
		fail("Cannot size " + destination);
	(void)destinationFile.preallocate(*size); // Best-effort, as in the staged copy

	for (uint64_t offset = 0; offset < *size;)
	{
		const auto bytesRead = sourceFile.read(buffer.get(), readRequestSize(copyChunkSize, *size - offset));
		if (!bytesRead || *bytesRead == 0)
			fail("Cannot read " + source);

		// Uncached writes take whole sectors: the last one is padded, and the size set again after the loop
		const uint64_t writeSize = writeMode == CacheMode::NoOsCaching ? thin_io::uncached_io_size(*bytesRead) : *bytesRead;
		const auto written = destinationFile.write(buffer.get(), writeSize);
		if (!written || *written != writeSize)
			fail("Cannot write " + destination);
		offset += *bytesRead;
	}
	if (writeMode == CacheMode::NoOsCaching && !destinationFile.resize(*size))
		fail("Cannot size " + destination);
	if (!destinationFile.close())
		fail("Cannot close " + destination);
}

// The engine's copy of a new file: published by renaming the staging file, unflushed
static void copyStaged(const QString& source, const QString& destination, CTransferBuffer& buffer)
{
	auto session = CStagedFileCopy::begin(entryPath(source), entryPath(destination));
	if (!session)
		fail(session.error());

	if (const auto transferred = session->transfer(buffer, [](uint64_t) { return true; }); !transferred)
		fail(transferred.error());

	if (const auto committed = session->commit(ReplacementMode::RequireAbsent, CommitDurability::NoFlush); !committed)
		fail(committed.error());
}

#ifdef _WIN32
static void copyWithCopyFileEx(const QString& source, const QString& destination, const DWORD flags)
{
	if (!::CopyFileExW(QDir::toNativeSeparators(source).toStdWString().c_str(), QDir::toNativeSeparators(destination).toStdWString().c_str(),
		nullptr, nullptr, nullptr, COPY_FILE_FAIL_IF_EXISTS | flags))
		fail(QStringLiteral("CopyFileExW failed with %1 on %2").arg(::GetLastError()).arg(source));
}
#endif

// Flushes everything written to one volume: a copy set's single flush, in place of one per file.
// Windows needs an elevated prompt for it; macOS has no such call.
class VolumeFlush
{
public:
	explicit VolumeFlush(const QString& pathOnVolume)
	{
#ifdef _WIN32
		wchar_t mountPoint[MAX_PATH];
		wchar_t volumeName[MAX_PATH];
		if (!::GetVolumePathNameW(QDir::toNativeSeparators(pathOnVolume).toStdWString().c_str(), mountPoint, MAX_PATH)
			|| !::GetVolumeNameForVolumeMountPointW(mountPoint, volumeName, MAX_PATH))
			return;

		// Without its trailing separator the name opens the volume, not its root folder
		volumeName[::wcslen(volumeName) - 1] = L'\0';
		_volume = ::CreateFileW(volumeName, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
#elif defined(__linux__)
		_folder = ::open(QFile::encodeName(pathOnVolume).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
#else
		(void)pathOnVolume;
#endif
	}

	~VolumeFlush()
	{
#ifdef _WIN32
		if (_volume != INVALID_HANDLE_VALUE)
			::CloseHandle(_volume);
#elif defined(__linux__)
		if (_folder >= 0)
			::close(_folder);
#endif
	}

	VolumeFlush(const VolumeFlush&) = delete;
	VolumeFlush& operator=(const VolumeFlush&) = delete;

	[[nodiscard]] bool isOpen() const noexcept
	{
#ifdef _WIN32
		return _volume != INVALID_HANDLE_VALUE;
#elif defined(__linux__)
		return _folder >= 0;
#else
		return false;
#endif
	}

	[[nodiscard]] bool flush() noexcept
	{
#ifdef _WIN32
		return ::FlushFileBuffers(_volume) != 0;
#elif defined(__linux__)
		return ::syncfs(_folder) == 0;
#else
		return false;
#endif
	}

private:
#ifdef _WIN32
	HANDLE _volume = INVALID_HANDLE_VALUE;
#elif defined(__linux__)
	int _folder = -1; // Any descriptor on the volume selects it for syncfs()
#endif
};

// SystemCache on Windows, Cached on Linux; nullopt elsewhere
[[nodiscard]] static std::optional<int64_t> systemCacheBytes()
{
#ifdef _WIN32
	PERFORMANCE_INFORMATION information{};
	if (!::GetPerformanceInfo(&information, sizeof(information)))
		return {};
	return static_cast<int64_t>(information.SystemCache) * static_cast<int64_t>(information.PageSize);
#elif defined(__linux__)
	QFile memoryInformation{ QStringLiteral("/proc/meminfo") };
	if (!memoryInformation.open(QFile::ReadOnly))
		return {};
	for (const QByteArray& line : memoryInformation.readAll().split('\n'))
	{
		if (line.startsWith("Cached:"))
			return line.mid(7).trimmed().split(' ').front().toLongLong() * 1024;
	}
	return {};
#else
	return {};
#endif
}

// --- The variants ---

enum class Kind
{
	Compare,
	Copy
};

struct Variant
{
	QString name;
	Kind kind;
	bool warmPass; // Compare: times the set again at once; only a read through the cache can differ from the cold pass
	std::function<bool (const QString& a, const QString& b)> compare;
	std::function<void (const QString& source, const QString& destination)> copy;
};

[[nodiscard]] static std::vector<Variant> allVariants()
{
	std::vector<Variant> variants;

	variants.push_back({ "compare-engine", Kind::Compare, false, [comparer = std::make_shared<CFileContentComparer>()](const QString& a, const QString& b) {
		const ContentComparisonResult result = comparer->compare(a, b);
		if (result == ContentComparisonResult::Error)
			fail("Cannot compare " + a + " with " + b);
		return result == ContentComparisonResult::Equal;
	}, {} });
	variants.push_back({ "compare-mapped", Kind::Compare, true, [](const QString& a, const QString& b) { return compareMapped(a, b, Prefetch::No); }, {} });
#ifdef _WIN32
	variants.push_back({ "compare-mapped-prefetch", Kind::Compare, true, [](const QString& a, const QString& b) { return compareMapped(a, b, Prefetch::Yes); }, {} });
#endif

	const auto addCompare = [&variants](const char* name, const uint64_t chunkSize, const CacheMode cacheMode, const bool parallel) {
		auto buffers = std::make_shared<ReadBuffers>(chunkSize, parallel);
		variants.push_back({ name, Kind::Compare, cacheMode != CacheMode::NoOsCaching, [buffers, chunkSize, cacheMode](const QString& a, const QString& b) {
			return compareByReading(a, b, chunkSize, cacheMode, *buffers);
		}, {} });
	};
	addCompare("compare-read-1m", 1ull << 20, CacheMode::CachingEnabled, false);
	addCompare("compare-read-1m-sequential", 1ull << 20, CacheMode::SequentialCaching, false);
	addCompare("compare-read-8m", 8ull << 20, CacheMode::CachingEnabled, false);
	addCompare("compare-read-8m-sequential", 8ull << 20, CacheMode::SequentialCaching, false);
	addCompare("compare-uncached-1m", 1ull << 20, CacheMode::NoOsCaching, false);
	addCompare("compare-uncached-8m", 8ull << 20, CacheMode::NoOsCaching, false);
	addCompare("compare-uncached-8m-parallel", 8ull << 20, CacheMode::NoOsCaching, true);

	variants.push_back({ "copy-staged", Kind::Copy, false, {}, [buffer = std::make_shared<CTransferBuffer>(copyChunkSize)](const QString& source, const QString& destination) {
		copyStaged(source, destination, *buffer);
	} });

	const auto addCopy = [&variants](const char* name, const CacheMode readMode, const CacheMode writeMode) {
		auto buffer = std::make_shared<thin_io::uncached_io_buffer>(thin_io::make_uncached_io_buffer(static_cast<size_t>(copyChunkSize)));
		variants.push_back({ name, Kind::Copy, false, {}, [buffer, readMode, writeMode](const QString& source, const QString& destination) {
			copyByReading(source, destination, readMode, writeMode, *buffer);
		} });
	};
	addCopy("copy-read", CacheMode::CachingEnabled, CacheMode::CachingEnabled);
	addCopy("copy-read-sequential", CacheMode::SequentialCaching, CacheMode::CachingEnabled);
	addCopy("copy-uncached-read", CacheMode::NoOsCaching, CacheMode::CachingEnabled);
	addCopy("copy-uncached", CacheMode::NoOsCaching, CacheMode::NoOsCaching);

#ifdef _WIN32
	variants.push_back({ "copy-copyfileex", Kind::Copy, false, {}, [](const QString& source, const QString& destination) {
		copyWithCopyFileEx(source, destination, 0);
	} });
	variants.push_back({ "copy-copyfileex-nobuffering", Kind::Copy, false, {}, [](const QString& source, const QString& destination) {
		copyWithCopyFileEx(source, destination, COPY_FILE_NO_BUFFERING);
	} });
#endif

	return variants;
}

// --- Generating the files ---

// Random content, so that no layer below can compress it; a compared pair is identical
static void writeRandomFile(std::mt19937_64& random, std::vector<uint64_t>& block, const uint64_t size, const QStringList& paths)
{
	std::vector<std::unique_ptr<QFile>> files;
	for (const QString& path : paths)
	{
		files.push_back(std::make_unique<QFile>(path));
		if (!files.back()->open(QFile::WriteOnly | QFile::Truncate))
			fail("Cannot create " + path);
	}

	for (uint64_t written = 0; written < size;)
	{
		const uint64_t length = std::min<uint64_t>(size - written, block.size() * sizeof(uint64_t));
		std::generate(block.begin(), block.end(), std::ref(random));
		for (const auto& file : files)
		{
			if (file->write(reinterpret_cast<const char*>(block.data()), static_cast<qint64>(length)) != static_cast<qint64>(length))
				fail("Cannot write " + file->fileName());
		}
		written += length;
	}
}

// Files that already have their size are kept, so that an interrupted generation can simply be rerun
static void generate(const QString& sourceRoot, const QString& destinationRoot, const std::vector<const Variant*>& variants, const std::vector<const FileSet*>& sets)
{
	std::mt19937_64 random{ 1 };
	std::vector<uint64_t> block((8ull << 20) / sizeof(uint64_t));
	for (const Variant* variant : variants)
	{
		printf("Generating %s\n", qUtf8Printable(variant->name));
		fflush(stdout);
		for (const FileSet* set : sets)
		{
			QStringList folders{ setFolder(sourceRoot, variant->name, *set) };
			if (variant->kind == Kind::Compare)
				folders.push_back(setFolder(destinationRoot, variant->name, *set));
			for (const QString& folder : folders)
			{
				if (!QDir{}.mkpath(folder))
					fail("Cannot create " + folder);
			}

			for (size_t index = 0; index < set->fileCount; ++index)
			{
				QStringList paths;
				for (const QString& folder : folders)
					paths.push_back(folder + '/' + QString::number(index));

				const bool present = std::ranges::all_of(paths, [set](const QString& path) {
					const QFileInfo file{ path };
					return file.isFile() && static_cast<uint64_t>(file.size()) == set->fileSize;
				});
				if (!present)
					writeRandomFile(random, block, set->fileSize, paths);
			}
		}
	}
}

// --- Measuring ---

struct Roots
{
	QString source;
	QString destination;
};

// The command prints the source root, then the destination root, as its last two lines
[[nodiscard]] static Roots remountVolumes(const QStringList& command)
{
	QProcess process;
	process.setProcessChannelMode(QProcess::ForwardedErrorChannel);
	process.start(command.front(), command.mid(1));
	if (!process.waitForFinished(-1) || process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
		fail("The remount command failed: " + command.join(' '));

	const QStringList lines = QString::fromLocal8Bit(process.readAllStandardOutput()).split('\n', Qt::SkipEmptyParts);
	if (lines.size() < 2)
		fail("The remount command did not print the two volume roots: " + command.join(' '));

	return { lines[lines.size() - 2].trimmed(), lines.back().trimmed() };
}

struct Sample
{
	double seconds = 0; // The whole set; for a copy, until the destination volume is flushed
	double writeSeconds = 0; // Copy: until the last file was closed
	std::optional<int64_t> cacheGrowth;
	std::optional<double> warmSeconds; // Variant::warmPass
};

struct Job
{
	const Variant* variant;
	const FileSet* set;
};

[[nodiscard]] static std::vector<std::pair<QString, QString>> jobFiles(const Job& job, const Roots& roots)
{
	const QString sourceFolder = setFolder(roots.source, job.variant->name, *job.set);
	const QString otherFolder = setFolder(job.variant->kind == Kind::Compare ? roots.destination : copiedRoot(roots.destination), job.variant->name, *job.set);

	std::vector<std::pair<QString, QString>> files;
	for (size_t index = 0; index < job.set->fileCount; ++index)
		files.emplace_back(sourceFolder + '/' + QString::number(index), otherFolder + '/' + QString::number(index));
	return files;
}

[[nodiscard]] static double timeCompare(const Variant& variant, const std::vector<std::pair<QString, QString>>& files)
{
	const auto start = Clock::now();
	for (const auto& [a, b] : files)
	{
		if (!variant.compare(a, b))
			fail("Generated copies differ: " + a + " and " + b);
	}
	return secondsSince(start);
}

// volumeFlush: the destination volume's, or null where it cannot be flushed
[[nodiscard]] static Sample measure(const Job& job, const Roots& roots, VolumeFlush* const volumeFlush)
{
	const auto files = jobFiles(job, roots);
	Sample sample;
	const auto cacheBefore = systemCacheBytes();
	if (job.variant->kind == Kind::Compare)
		sample.seconds = timeCompare(*job.variant, files);
	else
	{
		const auto start = Clock::now();
		for (const auto& [source, destination] : files)
			job.variant->copy(source, destination);
		sample.writeSeconds = secondsSince(start);
		if (volumeFlush && !volumeFlush->flush())
			fail("Cannot flush the volume of " + roots.destination);
		sample.seconds = secondsSince(start);
	}

	if (const auto cacheAfter = systemCacheBytes(); cacheBefore && cacheAfter)
		sample.cacheGrowth = *cacheAfter - *cacheBefore;

	if (job.variant->warmPass)
		sample.warmSeconds = timeCompare(*job.variant, files);
	return sample;
}

static void prepareCopyFolders(const QString& destinationRoot, const std::vector<Job>& jobs)
{
	const QString copied = copiedRoot(destinationRoot);
	if (!QDir{ copied }.removeRecursively())
		fail("Cannot remove " + copied);

	for (const Job& job : jobs)
	{
		const QString folder = setFolder(copied, job.variant->name, *job.set);
		if (job.variant->kind == Kind::Copy && !QDir{}.mkpath(folder))
			fail("Cannot create " + folder);
	}
}

// First-use costs (loading CopyFileEx's machinery, the first mapping) stay out of the samples: each variant runs once on a small pair first
static void warmUpVariants(const std::vector<const Variant*>& variants, const Roots& roots)
{
	// On the measured volumes: another one may not support the variants' uncached opens
	const QString folderTemplate = QStringLiteral("warmup-XXXXXX");
	const QTemporaryDir sourceFolder{ QDir{ roots.source }.filePath(folderTemplate) }, destinationFolder{ QDir{ roots.destination }.filePath(folderTemplate) };
	if (!sourceFolder.isValid() || !destinationFolder.isValid())
		fail("Cannot create the warm-up folders in " + roots.source + " and " + roots.destination);

	const Roots warmUpRoots{ sourceFolder.path(), destinationFolder.path() };

	const FileSet set{ "warmup", 64ull << 10, 1 };
	std::mt19937_64 random{ 2 };
	std::vector<uint64_t> block(set.fileSize / sizeof(uint64_t));
	for (const Variant* variant : variants)
	{
		const auto [source, other] = jobFiles({ variant, &set }, warmUpRoots).front();
		if (!QDir{}.mkpath(QFileInfo{ source }.path()) || !QDir{}.mkpath(QFileInfo{ other }.path()))
			fail("Cannot create the folders of " + source + " and " + other);

		QStringList paths{ source };
		if (variant->kind == Kind::Compare)
			paths.push_back(other);
		writeRandomFile(random, block, set.fileSize, paths);

		if (variant->kind == Kind::Compare)
			(void)variant->compare(source, other);
		else
			variant->copy(source, other);
	}
}

[[nodiscard]] static double median(std::vector<double> values)
{
	std::ranges::sort(values);
	const size_t middle = values.size() / 2;
	return values.size() % 2 != 0 ? values[middle] : (values[middle - 1] + values[middle]) / 2.0;
}

static void printReport(const std::vector<Job>& jobs, const std::vector<std::vector<Sample>>& samples)
{
	for (const Kind kind : { Kind::Compare, Kind::Copy })
	{
		if (kind == Kind::Compare)
			printf("\nCompare: ms for the set, every pair read in full; MB/s of one side at the median; cache growth in MB; warm: the set again at once\n");
		else
			printf("\nCopy: ms for the set until the destination volume is flushed; write: until the last file was closed; MB/s at the flushed median; cache growth in MB\n");

		for (const FileSet& set : fileSets)
		{
			bool headerPrinted = false;
			for (size_t index = 0; index < jobs.size(); ++index)
			{
				const Job& job = jobs[index];
				if (job.variant->kind != kind || std::string_view{ job.set->name } != set.name || samples[index].empty())
					continue;

				if (!headerPrinted)
				{
					printf("  %s: %zu x %llu KB\n", set.name, set.fileCount, (unsigned long long)(set.fileSize >> 10));
					printf("    %-30s %9s %9s %9s %8s %9s %9s\n", "variant", "min", "median", "max", "MB/s", "cache MB", kind == Kind::Compare ? "warm" : "write");
					headerPrinted = true;
				}

				std::vector<double> seconds, others, growths;
				for (const Sample& sample : samples[index])
				{
					seconds.push_back(sample.seconds);
					if (kind == Kind::Copy)
						others.push_back(sample.writeSeconds);
					else if (sample.warmSeconds)
						others.push_back(*sample.warmSeconds);
					if (sample.cacheGrowth)
						growths.push_back(static_cast<double>(*sample.cacheGrowth) / (1 << 20));
				}

				const double medianSeconds = median(seconds);
				const double megabytes = static_cast<double>(set.fileSize * set.fileCount) / (1 << 20);
				const QString growth = growths.empty() ? QStringLiteral("n/a") : QString::number(median(growths), 'f', 0);
				const QString other = others.empty() ? QStringLiteral("n/a") : QString::number(median(others) * 1000, 'f', 1);
				printf("    %-30s %9.1f %9.1f %9.1f %8.0f %9s %9s\n", qUtf8Printable(job.variant->name), std::ranges::min(seconds) * 1000, medianSeconds * 1000,
					std::ranges::max(seconds) * 1000, megabytes / medianSeconds, qUtf8Printable(growth), qUtf8Printable(other));
			}
		}
	}
}

static void run(const QStringList& remountCommand, const Roots& fixedRoots, const std::vector<const Variant*>& variants,
	const std::vector<const FileSet*>& sets, const size_t rounds, const QString& logPath)
{
	std::vector<Job> jobs;
	for (const Variant* variant : variants)
	{
		for (const FileSet* set : sets)
			jobs.push_back({ variant, set });
	}

	QFile log{ logPath };
	if (!logPath.isEmpty() && !log.open(QFile::WriteOnly | QFile::Append | QFile::Text))
		fail("Cannot open " + logPath);

	// A remount of its own: the first round's discards what the warm-up cached
	warmUpVariants(variants, remountCommand.isEmpty() ? fixedRoots : remountVolumes(remountCommand));

	std::vector<std::vector<Sample>> samples(jobs.size());
	std::vector<size_t> order(jobs.size());
	std::iota(order.begin(), order.end(), size_t{ 0 });
	std::mt19937 random{ std::random_device{}() };
	Roots roots = fixedRoots;
	for (size_t round = 1; round <= rounds; ++round)
	{
		const auto roundStart = Clock::now();
		if (!remountCommand.isEmpty())
			roots = remountVolumes(remountCommand);
		prepareCopyFolders(roots.destination, jobs);

		// Opened per round: an open volume handle would hold up the next remount
		VolumeFlush volumeFlush{ roots.destination };
		if (!volumeFlush.isOpen())
		{
			// A timed run must flush: without it, a cached write's time ends before its data reaches the disk
			if (!remountCommand.isEmpty())
				fail("Cannot open the volume of " + roots.destination + " to flush it; on Windows that needs an elevated prompt");
			if (round == 1)
				printf("The destination volume cannot be flushed: copy times end when the last file is closed\n");
		}
		// The folder removal above must not land in the first copy's flush
		else if (!volumeFlush.flush())
			fail("Cannot flush the volume of " + roots.destination);

		// The drive's own cache survives a remount: a fixed order would favour the same jobs every round
		std::ranges::shuffle(order, random);
		for (const size_t index : order)
		{
			const Sample sample = measure(jobs[index], roots, volumeFlush.isOpen() ? &volumeFlush : nullptr);
			samples[index].push_back(sample);
			if (log.isOpen())
			{
				log.write(QStringLiteral("%1\t%2\t%3\t%4\t%5\t%6\t%7\n").arg(round).arg(jobs[index].variant->name, QString::fromLatin1(jobs[index].set->name))
					.arg(sample.seconds * 1000, 0, 'f', 2).arg(sample.writeSeconds * 1000, 0, 'f', 2)
					.arg(sample.cacheGrowth ? QString::number(*sample.cacheGrowth >> 20) : QStringLiteral("n/a"))
					.arg(sample.warmSeconds ? QString::number(*sample.warmSeconds * 1000, 'f', 2) : QStringLiteral("n/a")).toUtf8());
				log.flush();
			}
		}

		printf("Round %zu of %zu: %.0f s\n", round, rounds, secondsSince(roundStart));
		// Into a pipe, stdout is fully buffered
		fflush(stdout);
	}

	if (!QDir{ copiedRoot(roots.destination) }.removeRecursively())
		fail("Cannot remove " + copiedRoot(roots.destination));

	printReport(jobs, samples);
}

// --- Arguments ---

[[nodiscard]] static size_t countOption(const QCommandLineParser& parser, const QCommandLineOption& option, const size_t minimum)
{
	bool isNumber = false;
	const size_t value = parser.value(option).toULongLong(&isNumber);
	if (!isNumber || value < minimum)
		fail(QStringLiteral("--%1 must be a number of at least %2").arg(option.names().front()).arg(minimum));
	return value;
}

template <class Item, class Name>
[[nodiscard]] static std::vector<const Item*> selected(const QString& names, const std::vector<Item>& items, const Name& nameOf)
{
	if (names.isEmpty())
	{
		std::vector<const Item*> all;
		for (const Item& item : items)
			all.push_back(&item);
		return all;
	}

	std::vector<const Item*> chosen;
	for (const QString& name : names.split(',', Qt::SkipEmptyParts))
	{
		const auto item = std::ranges::find_if(items, [&](const Item& candidate) { return nameOf(candidate) == name.trimmed(); });
		if (item == items.end())
			fail("Unknown name: " + name);
		// A second job on the same files would find them warm
		if (std::ranges::find(chosen, &*item) != chosen.end())
			fail("Named twice: " + name);
		chosen.push_back(&*item);
	}
	return chosen;
}

int main(int argc, char* argv[])
{
	disablePowerThrottling();
	QCoreApplication app{ argc, argv };

	QCommandLineParser parser;
	parser.setApplicationDescription("Times comparing and copying files each way they can be read and written. See doc/testing.md, \"Transfer benchmark\".");
	parser.addHelpOption();
	parser.addPositionalArgument("roots", "Without --remount: the source volume's root, then the destination volume's.", "source destination");

	const QCommandLineOption generateOption{ "generate", "Create the files on the two roots instead of measuring." };
	const QCommandLineOption roundsOption{ "rounds", "Rounds: every variant on every set once, in a new random order.", "count", "2" };
	const QCommandLineOption remountOption{ "remount",
		"The command run before every round, one --remount per argument, the program first. It must remount both volumes, which discards their "
		"cache, and print the source root and then the destination root as its last two lines.", "argument" };
	const QCommandLineOption variantsOption{ "variants", "The variants to time, comma-separated; all by default.", "names" };
	const QCommandLineOption setsOption{ "sets", "The file sets to time, comma-separated, of 4k, 64k, 1m, 16m and 512m; all by default.", "names" };
	const QCommandLineOption logOption{ "log", "Appends every sample to <file>, one tab-separated line each.", "file" };
	parser.addOptions({ generateOption, roundsOption, remountOption, variantsOption, setsOption, logOption });
	parser.process(app);

	const std::vector<Variant> variants = allVariants();
	const std::vector<FileSet> sets{ std::begin(fileSets), std::end(fileSets) };
	const auto chosenVariants = selected(parser.value(variantsOption), variants, [](const Variant& variant) { return variant.name; });
	const auto chosenSets = selected(parser.value(setsOption), sets, [](const FileSet& set) { return QString{ set.name }; });

	const QStringList arguments = parser.positionalArguments();
	const bool remounting = parser.isSet(remountOption);
	if (arguments.size() != (remounting && !parser.isSet(generateOption) ? 0 : 2))
		parser.showHelp(EXIT_FAILURE);

	if (parser.isSet(generateOption))
	{
		generate(arguments[0], arguments[1], chosenVariants, chosenSets);
		return EXIT_SUCCESS;
	}

	if (!remounting)
		printf("No --remount: the volumes keep their cache, so no sample is cold\n");

	(void)pinToPerformanceCores();
	run(parser.values(remountOption), remounting ? Roots{} : Roots{ arguments[0], arguments[1] }, chosenVariants, chosenSets,
		countOption(parser, roundsOption, 1), parser.value(logOption));
	return EXIT_SUCCESS;
}
