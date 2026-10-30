#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

// Saving the files recovery depends on. A backup that silently failed, or that
// overwrote an earlier one, is worse than none: it gets trusted.
namespace safefile {

// `base + ext`, or `base_2 + ext`, ... : the first name not already taken.
std::string freshPath(const std::string& base, const std::string& ext);

// Create `path` (failing if it already exists), flush it to disk, then read it
// back and compare. True only if the bytes are really there.
bool writeNew(const std::string& path, const uint8_t* data, size_t size);

// Append one line and flush it to disk before returning.
bool appendLine(const std::string& path, const std::string& line);

} // namespace safefile
