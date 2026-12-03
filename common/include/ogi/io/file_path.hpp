#pragma once

#include <ogi/io/owned_readonly_file.hpp>

namespace ogi::io {

// Synchronous POSIX operations on borrowed path bytes. A null or empty path
// is EINVAL. Return zero or a captured errno, with no EINTR retry.
[[nodiscard]] int create_directory_exclusive(const char* path,unsigned mode=0700) noexcept;
[[nodiscard]] int canonical_path(const char* path,span<char> buffer) noexcept;
[[nodiscard]] int inspect_path(const char* path,readonly_file_status&) noexcept;
[[nodiscard]] int remove_file(const char* path) noexcept;
// Remove a single non-dot filename relative to an open directory. The caller
// supplies the name of its own entry inside the directory.
[[nodiscard]] int remove_child(int directory,const char* name) noexcept;

// Compare two regular files using disjoint borrowed spans. Each file must
// fit max_bytes and remain unchanged during comparison. Permission, read,
// truncation and close errors are returned without assigning identical.
[[nodiscard]] int compare_regular_files(const char* left,const char* right,
    span<uint8_t> first,span<uint8_t> second,uint64_t max_bytes,bool& identical) noexcept;

} // namespace ogi::io
