#pragma once

// Alternate data streams, for the Windows tests that need them.

// Submodule includes
#include "compiler/compiler_warnings_control.h"
#include "file.hpp" // thin_io
#include "qt_paths.hpp" // thin_io


DISABLE_COMPILER_WARNINGS
#include <QString>
RESTORE_COMPILER_WARNINGS

#ifdef _WIN32
// Whether the file's volume has them. By handle: QStorageInfo does not resolve a RAM disk the mount manager does not know.
inline bool volumeHasAlternateStreams(const QString& existingFile)
{
	thin_io::file file;
	return file.open(thin_io::native_path(existingFile).data(), thin_io::file::access_mode::Read)
		&& file.volume_has_alternate_streams().value_or(false);
}
#endif
