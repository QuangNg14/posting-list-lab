#include "index_file.hpp"
#include <array>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <fcntl.h>
#include <unistd.h>

namespace search {
namespace {

constexpr std::string_view magic = "POSTLIST";
constexpr std::uint32_t format_version = 1;
constexpr std::size_t header_size = magic.size() + 4 + 8, checksum_size = 4;

std::uint32_t crc32(std::string_view bytes) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < t.size(); ++i) {
            t[i] = i;
            for (int bit = 0; bit < 8; ++bit) t[i] = (t[i] >> 1) ^ (t[i] & 1 ? 0xEDB88320u : 0);
        }
        return t;
    }();
    std::uint32_t crc = 0xFFFFFFFFu;
    for (char c : bytes) crc = table[(crc ^ static_cast<unsigned char>(c)) & 255] ^ (crc >> 8);
    return ~crc;
}

void put_fixed(std::string& out, std::uint64_t value, int bytes) {
    for (int i = 0; i < bytes; ++i) out += static_cast<char>(value >> (8 * i) & 255);
}

std::uint64_t get_fixed(std::string_view bytes) {
    std::uint64_t value = 0;
    for (std::size_t i = bytes.size(); i-- > 0;) value = value << 8 | static_cast<unsigned char>(bytes[i]);
    return value;
}

void put_varint(std::string& out, std::size_t value) {
    if (value > std::numeric_limits<std::uint32_t>::max()) throw std::length_error("value exceeds the index format");
    for (; value >= 128; value >>= 7) out += static_cast<char>((value & 127) | 128);
    out += static_cast<char>(value);
}

void put_text(std::string& out, const std::string& text) {
    put_varint(out, text.size());
    out += text;
}

[[noreturn]] void invalid(const char* reason) {
    throw std::runtime_error(std::string("invalid index: ") + reason);
}

// Every read is checked against the bytes left, so a file cannot send it out of bounds even
// when its checksum is right.
class Reader {
public:
    explicit Reader(std::string_view bytes) : rest_(bytes) {}
    std::uint32_t varint() {
        std::uint64_t value = 0;
        for (int shift = 0; shift < 35; shift += 7) {
            const auto byte = static_cast<unsigned char>(take(1).front());
            value |= static_cast<std::uint64_t>(byte & 127) << shift;
            if (byte >= 128) continue;
            if (value > std::numeric_limits<std::uint32_t>::max()) break;
            return static_cast<std::uint32_t>(value);
        }
        invalid("number out of range");
    }
    // Every item takes at least one byte. Checking that first keeps a false count from
    // causing a huge allocation.
    std::uint32_t count() {
        const auto n = varint();
        if (n > rest_.size()) invalid("count exceeds file size");
        return n;
    }
    std::string text() { return std::string(take(varint())); }
    std::size_t left() const { return rest_.size(); }
private:
    std::string_view take(std::size_t n) {
        if (n > rest_.size()) invalid("data ends early");
        const auto taken = rest_.substr(0, n);
        rest_.remove_prefix(n);
        return taken;
    }
    std::string_view rest_;
};

[[noreturn]] void system_failure(const std::string& what) {
    throw std::system_error(errno, std::generic_category(), what);
}

void replace_file(const std::string& path, std::string_view bytes) {
    const auto temporary = path + ".tmp." + std::to_string(getpid());
    const int file = open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0666);
    if (file < 0) system_failure("cannot create " + temporary);
    bool ok = true;
    while (ok && !bytes.empty()) {
        const auto written = write(file, bytes.data(), bytes.size());
        if (written >= 0) bytes.remove_prefix(static_cast<std::size_t>(written));
        else ok = errno == EINTR;
    }
    // Sync before renaming: otherwise a crash could leave the new name on missing data.
    ok = ok && fsync(file) == 0;
    int error = errno;
    if (close(file) != 0 && ok) { ok = false; error = errno; }
    if (ok && rename(temporary.c_str(), path.c_str()) != 0) { ok = false; error = errno; }
    if (!ok) {
        unlink(temporary.c_str());
        errno = error;
        system_failure("cannot write " + path);
    }
    // The rename survives a crash only once the directory is synced too.
    const auto parent = std::filesystem::path(path).parent_path();
    const int directory = open(parent.empty() ? "." : parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) system_failure("cannot open the directory of " + path);
    const bool synced = fsync(directory) == 0;
    error = errno;
    close(directory);
    errno = error;
    if (!synced) system_failure("cannot sync the directory of " + path);
}
}

std::string encode(const PrunedIndex& index, const std::vector<std::string>& lines) {
    if (lines.size() != index.document_count()) throw std::invalid_argument("lines do not match the index");
    const auto& [starts, entries] = index.postings();
    std::vector<const std::string*> terms(index.dictionary().ids.size());
    for (const auto& [term, id] : index.dictionary().ids) terms[id] = &term;

    std::string payload;
    put_varint(payload, lines.size());
    for (const auto& line : lines) put_text(payload, line);
    put_varint(payload, terms.size());
    for (std::size_t t = 0; t < terms.size(); ++t) {
        put_text(payload, *terms[t]);
        put_varint(payload, starts[t + 1] - starts[t]);
    }
    for (std::size_t t = 0; t < terms.size(); ++t) {
        Id lowest = 0;  // the lowest ID the next posting can have
        for (auto i = starts[t]; i < starts[t + 1]; ++i) {
            put_varint(payload, entries[i].id - lowest);
            put_varint(payload, entries[i].count);
            lowest = entries[i].id + 1;
        }
    }
    std::string bytes(magic);
    put_fixed(bytes, format_version, 4);
    put_fixed(bytes, payload.size(), 8);
    bytes += payload;
    put_fixed(bytes, crc32(bytes), checksum_size);
    return bytes;
}

SavedIndex decode(std::string_view bytes) {
    if (bytes.substr(0, magic.size()) != magic) throw std::runtime_error("not a postings index");
    if (bytes.size() < header_size + checksum_size) throw std::runtime_error("truncated index");
    const auto version = get_fixed(bytes.substr(magic.size(), 4));
    if (version != format_version) {
        throw std::runtime_error("unsupported index version " + std::to_string(version) + ", expected "
                                 + std::to_string(format_version));
    }
    const auto payload_size = get_fixed(bytes.substr(magic.size() + 4, 8));
    if (payload_size != bytes.size() - header_size - checksum_size) {
        throw std::runtime_error("truncated index: size does not match its header");
    }
    const auto body = bytes.substr(0, bytes.size() - checksum_size);
    if (get_fixed(bytes.substr(body.size())) != crc32(body)) throw std::runtime_error("corrupt index: checksum mismatch");

    Reader in(body.substr(header_size));
    std::vector<std::string> lines(in.count());
    if (lines.size() >= std::numeric_limits<Id>::max()) invalid("too many documents");
    for (auto& line : lines) line = in.text();
    std::unordered_map<std::string, Id> ids;
    PrunedIndex::Postings postings{{0}, {}};
    const auto term_count = in.count();
    for (Id t = 0; t < term_count; ++t) {
        if (!ids.try_emplace(in.text(), t).second) invalid("duplicate term");
        const auto frequency = in.varint();
        if (frequency == 0 || frequency > lines.size()) invalid("impossible document frequency");
        postings.starts.push_back(postings.starts.back() + frequency);
    }
    if (postings.starts.back() > in.left() / 2) invalid("posting count exceeds file size");
    postings.entries.reserve(postings.starts.back());
    for (Id t = 0; t < term_count; ++t) {
        std::uint64_t lowest = 0;
        for (auto i = postings.starts[t]; i < postings.starts[t + 1]; ++i) {
            const auto id = lowest + in.varint();
            const auto count = in.varint();
            if (id >= lines.size()) invalid("document ID out of range");
            if (count == 0) invalid("zero term count");
            postings.entries.push_back({static_cast<Id>(id), count});
            lowest = id + 1;
        }
    }
    if (in.left() != 0) invalid("unexpected data after the postings");
    PrunedIndex index(std::move(ids), std::move(postings), lines.size());
    return {std::move(lines), std::move(index)};
}

std::size_t save(const std::string& path, const PrunedIndex& index, const std::vector<std::string>& lines) {
    const auto bytes = encode(index, lines);
    replace_file(path, bytes);
    return bytes.size();
}

SavedIndex load(const std::string& path) {
    std::string bytes(std::filesystem::file_size(path), '\0');
    std::ifstream file(path, std::ios::binary);
    if (!file.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
        throw std::runtime_error("cannot read " + path);
    }
    return decode(bytes);
}
}
