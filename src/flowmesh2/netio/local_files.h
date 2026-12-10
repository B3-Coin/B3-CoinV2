// Copyright (c) 2026 The B3Coin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or https://opensource.org/license/mit/.

#ifndef B3_FLOWMESH2_NETIO_LOCAL_FILES_H
#define B3_FLOWMESH2_NETIO_LOCAL_FILES_H

#include <flowmesh2/core/result.h>
#include <util/fs.h>

#include <cstdio>
#include <string_view>

namespace flowmesh2::netio {

enum class LocalFileAccess { PUBLIC, PRIVATE };

std::FILE* OpenLocalFile(const fs::path& path);
std::FILE* CreateLocalFile(const fs::path& path, LocalFileAccess access);
//! The caller owns the returned stream. INVALID_INPUT identifies unsafe key permissions.
Result<std::FILE*> OpenPrivateFile(const fs::path& path, bool tighten_posix_mode = false);
//! Publish a complete, committed file at a new path without overwriting an existing file.
bool WriteNewLocalFile(const fs::path& path, std::string_view bytes, LocalFileAccess access);
//! Replace a reconstructible output atomically, such as a ready file or a regtest checkpoint.
bool ReplaceLocalFile(const fs::path& path, std::string_view bytes, LocalFileAccess access);

} // namespace flowmesh2::netio

#endif // B3_FLOWMESH2_NETIO_LOCAL_FILES_H
