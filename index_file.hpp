#pragma once

#include "search.hpp"

namespace search {

struct SavedIndex { std::vector<std::string> lines; PrunedIndex index; };

// Little-endian file: "POSTLIST", u32 version, u64 payload size, payload, u32 CRC-32 of all before it.
// The payload holds varint-coded integers and text only:
//   document count, then each line as (length, bytes)
//   term count, then each term in ID order as (length, bytes, document frequency)
//   each term's postings as (document ID gap, count) pairs
std::string encode(const PrunedIndex& index, const std::vector<std::string>& lines);
// Throws std::runtime_error unless the bytes are a complete, valid index of this version.
SavedIndex decode(std::string_view bytes);

// Readers see the old file or the new one, never a partial write. Returns the file size.
std::size_t save(const std::string& path, const PrunedIndex& index, const std::vector<std::string>& lines);
SavedIndex load(const std::string& path);

}
