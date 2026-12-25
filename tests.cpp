#include "index_file.hpp"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <random>
#include <stdexcept>
#include <unistd.h>

namespace {
using Lines = std::vector<std::string>;

void require(bool value, const std::string& label) {
    if (!value) throw std::logic_error(label);
}

// Every path over one corpus, including an index that went through the file format.
struct Engines {
    explicit Engines(const Lines& lines)
        : corpus(lines), index(corpus), pruned(corpus), saved(search::decode(search::encode(pruned, lines))) {}
    search::Corpus corpus;
    search::Index index;
    search::PrunedIndex pruned;
    search::SavedIndex saved;
};

search::Hits exact(const Engines& e, const std::string& q, std::size_t k) {
    auto reference = e.corpus.scan(q, k);
    require(reference == e.index.retrieve(q, k), "index: score or order mismatch: " + q);
    require(reference == e.pruned.retrieve(q, k), "pruned: score or order mismatch: " + q);
    require(reference == e.saved.index.retrieve(q, k), "saved: score or order mismatch: " + q);
    return reference;
}

void ids(const search::Hits& hits, const std::vector<search::Id>& wanted) {
    require(hits.size() == wanted.size(), "wrong number of hits");
    for (std::size_t i = 0; i < wanted.size(); ++i) require(hits[i].doc == wanted[i], "incorrect rank");
}

void examples() {
    const Engines e({"stock amber amber", "stock blue blue", "stock blue blue", "stock rare", ""});
    ids(exact(e, "RARE.", 10), {3});
    ids(exact(e, "stock", 10), {3, 0, 1, 2});
    ids(exact(e, "blue", 1), {1});
    ids(exact(e, "absent", 10), {});
    ids(exact(e, "!", 10), {});
    ids(exact(e, "stock", 0), {});
    auto once = exact(e, "blue", 3);
    auto twice = exact(e, "BLUE,blue absent", 3);
    ids(twice, {1, 2});
    require(twice.front().score == 2 * once.front().score, "repeated terms must count");
    // Five documents, two containing blue, length three vs. mean length 2.2.
    const double known = std::log(1.0 + 3.5 / 2.5) * 4.4 / (2.0 + 1.2 * (0.25 + 0.75 * 3.0 / 2.2));
    require(std::abs(once.front().score - known) < 1e-12, "BM25 example disagrees");
    ids(exact(Engines({}), "rare", 1), {});
    ids(exact(Engines({"", "!"}), "x", 5), {});
}

// Squaring a uniform draw makes low-numbered terms common and high-numbered ones rare.
std::string words(std::mt19937& rng, std::size_t count, unsigned vocabulary) {
    std::string text;
    for (std::size_t i = 0; i < count; ++i) {
        const double u = rng() / 4294967296.0;
        text += " t" + std::to_string(static_cast<unsigned>(u * u * vocabulary));
    }
    return text;
}

void random_corpora(int corpora) {
    std::mt19937 rng(7301);
    std::size_t queries = 0, matched = 0, scored = 0;
    for (int c = 0; c < corpora; ++c) {
        // Mostly small corpora, plus some whose lists span several blocks.
        const std::size_t docs = c % 8 ? rng() % 60 : rng() % (12 * search::PrunedIndex::block_size);
        const unsigned vocabulary = 1 + rng() % 30, longest = 1 + rng() % 13;
        Lines lines;
        for (std::size_t d = 0; d < docs; ++d) lines.push_back(words(rng, rng() % longest, vocabulary));
        const Engines e(lines);
        for (int i = 0; i < 12; ++i, ++queries) {
            // The extra vocabulary gives unknown terms; repeats come from the small range.
            const auto q = words(rng, rng() % 10, vocabulary + 2);
            exact(e, q, i % 3 ? rng() % 12 : rng() % (docs + 3));
            std::size_t all = 0, some = 0, expected = 0;
            for (const auto& t : e.corpus.analyze(q)) {
                expected += e.pruned.postings().starts[t.id + 1] - e.pruned.postings().starts[t.id];
            }
            e.pruned.retrieve(q, docs + 1, &all);
            e.pruned.retrieve(q, 3, &some);
            require(all == expected && some <= all, "wrong count of scored postings");
            matched += all;
            scored += some;
        }
    }
    require(scored < matched * 3 / 4, "pruning skipped too little");
    std::cout << "PASS: " << corpora << " random corpora, " << queries << " queries identical on scan, index, pruned and saved; top 3 scored "
              << scored << " of " << matched << " postings\n";
}

void skipping() {
    // One match early beats every later block, and the equal scores after it lose on document ID.
    const std::size_t blocks = 20, block = search::PrunedIndex::block_size;
    Lines lines(blocks * block, "stock filler");
    lines[3] = "stock";
    const Engines e(lines);
    ids(exact(e, "stock", 3), {3, 0, 1});
    std::size_t scored = 0;
    e.pruned.retrieve("stock", 3, &scored);
    require(scored == block, "only the first block should be scored");
    // A better match in the last position must still be found.
    lines.back() = "stock";
    ids(exact(Engines(lines), "stock", 2), {3, static_cast<search::Id>(lines.size() - 1)});
}

// "a a b c" and "a b c c" score the same on paper, but adding p + q + q and q + q + p can round
// differently. When the second document wins by that last bit, its block bound is exactly its
// score, so a bound that is even slightly low loses it.
void near_ties() {
    int decided_by_rounding = 0;
    std::string pad;
    for (int length = 1; length <= 200; ++length) {
        pad += " z";
        Lines lines(search::PrunedIndex::block_size + 1, "a b c" + pad);
        lines.front() = "a a b c";
        lines.back() = "a b c c";
        const Engines e(lines);
        const auto hits = exact(e, "a b c", 1);
        decided_by_rounding += hits.front().doc != 0;
    }
    require(decided_by_rounding > 0, "no near tie was decided by rounding");
}

template <class Work>
std::string error_of(Work work) {
    try { work(); } catch (const std::runtime_error& e) { return e.what(); }
    return "";
}

// Bit by bit, so it does not share code with the table in index_file.cpp.
void reseal(std::string& file) {
    std::uint32_t crc = ~0u;
    for (std::size_t i = 0; i + 4 < file.size(); ++i) {
        crc ^= static_cast<unsigned char>(file[i]);
        for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (crc & 1 ? 0xEDB88320u : 0);
    }
    for (int i = 0; i < 4; ++i) file[file.size() - 4 + i] = static_cast<char>(~crc >> (8 * i) & 255);
}

// The heap copy has no terminator, so the address sanitizer sees a read one byte too far.
std::string decode_error(const std::string& file) {
    const std::vector<char> bytes(file.begin(), file.end());
    return error_of([&] {
        const auto saved = search::decode({bytes.data(), bytes.size()});
        // A file that is accepted must also be safe to query.
        std::string all;
        for (const auto& term : saved.index.dictionary().ids) all += term.first + ' ';
        for (std::size_t k : {std::size_t{1}, saved.lines.size()}) {
            for (auto hit : saved.index.retrieve(all, k)) require(hit.doc < saved.lines.size(), "document out of range");
        }
    });
}

void corruption() {
    const Lines lines{"stock amber amber", "Stock, blue blue", "", "stock rare\r", "tab\tand \xff bytes"};
    const auto good = search::encode(search::PrunedIndex(search::Corpus(lines)), lines);
    auto file = good;
    reseal(file);
    require(file == good, "checksum is not CRC-32");
    require(decode_error(good).empty(), "valid file rejected");

    for (std::size_t i = 0; i < good.size(); ++i) {
        for (int mask = 1; mask < 256; ++mask) {
            file = good;
            file[i] = static_cast<char>(file[i] ^ mask);
            require(!decode_error(file).empty(), "changed byte accepted at " + std::to_string(i));
        }
        require(!decode_error(good.substr(0, i)).empty(), "truncated file accepted at " + std::to_string(i));
    }
    require(!decode_error(good + '\0').empty(), "trailing byte accepted");
    file = good;
    file[8] = 2;
    reseal(file);
    require(decode_error(file) == "unsupported index version 2, expected 1", "wrong version not named");

    // With the checksum made right again, only the parser's own checks stand in the way.
    const std::size_t header = 20;
    std::size_t rejected = 0, accepted = 0;
    const auto hostile = [&](std::string bytes) {
        const auto payload = bytes.size() - header - 4;
        for (int i = 0; i < 8; ++i) bytes[12 + i] = static_cast<char>(payload >> (8 * i) & 255);
        reseal(bytes);
        ++(decode_error(bytes).empty() ? accepted : rejected);
    };
    for (std::size_t i = header; i + 4 < good.size(); ++i) {
        for (int mask = 1; mask < 256; ++mask) {
            file = good;
            file[i] = static_cast<char>(file[i] ^ mask);
            hostile(file);
        }
        const auto before = accepted;
        hostile(good.substr(0, i) + "0000");
        require(accepted == before, "short payload accepted at " + std::to_string(i));
    }
    std::mt19937 rng(99);
    for (int i = 0; i < 20000; ++i) {
        file = good;
        for (auto edits = 2 + rng() % 6; edits > 0; --edits) {
            file[header + rng() % (good.size() - header - 4)] = static_cast<char>(rng() % 2 ? rng() : 255);
        }
        hostile(file);
    }
    require(accepted > 0 && rejected > 0, "hostile files should reach both outcomes");
    std::cout << "PASS: " << good.size() << "-byte index: every byte value change and truncation rejected; "
              << rejected << " resealed hostile files rejected, " << accepted << " loaded and queried safely\n";
}

void files() {
    namespace fs = std::filesystem;
    const auto directory = fs::temp_directory_path() / ("postings-tests-" + std::to_string(getpid()));
    fs::create_directory(directory);
    struct Cleanup { fs::path path; ~Cleanup() { std::error_code ignored; fs::remove_all(path, ignored); } } cleanup{directory};
    const auto path = (directory / "index").string();
    const Lines first{"copper lantern", "copper"}, second{"lantern oil", "", "oil oil\r"};
    for (const auto& lines : {first, second}) {  // the second save replaces the first
        const search::PrunedIndex index{search::Corpus(lines)};
        require(search::save(path, index, lines) == fs::file_size(path), "wrong file size");
        const auto saved = search::load(path);
        require(saved.lines == lines, "text changed in the file");
        require(search::encode(saved.index, saved.lines) == search::encode(index, lines), "round trip changed the index");
    }
    const auto count = [&] { return std::distance(fs::directory_iterator(directory), fs::directory_iterator{}); };
    require(count() == 1, "temporary file left behind");
    // The rename fails on a directory. The temporary file must go too.
    const auto occupied = directory / "occupied";
    fs::create_directory(occupied);
    const search::PrunedIndex index{search::Corpus(first)};
    require(!error_of([&] { search::save(occupied.string(), index, first); }).empty(), "saved over a directory");
    require(count() == 2, "failed save left a temporary file");
    require(!error_of([&] { search::load((directory / "missing").string()); }).empty(), "loaded a missing file");
    require(!error_of([&] { search::load(directory.string()); }).empty(), "loaded a directory");
    require(search::load(path).lines == second, "failed save damaged another index");
}
}

int main() {
    try {
        examples();
        skipping();
        near_ties();
        random_corpora(4000);
        files();
        corruption();
        std::cout << "PASS: rare/common, OOV, repeated terms, ties, k limits, empty corpora, BM25 value, block skipping, near ties, file replacement\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
