#pragma once
// sst-plugininfra's filesystem/import.h (normally generated) with the standard library: ghc::filesystem doesn't know WASI.
// The build sets -fno-char8_t like sst-plugininfra's own, so that path::u8string() is a std::string.
#include <filesystem>
#include <string>
#include <utility>

namespace fs = std::filesystem;

inline std::string path_to_string(const fs::path &path) { return path.generic_string(); }

template <typename T> inline fs::path string_to_path(T &&path) { return fs::path(std::forward<T>(path)); }

void string_to_path(fs::path) = delete;
