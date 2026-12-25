#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace search {

using Id = std::uint32_t;
struct Entry { Id id; std::uint32_t count; };
struct Document { std::vector<Entry> terms; double norm; };
struct Term { Id id; double weight; };
struct Hit { Id doc; double score; };
inline bool operator==(const Hit& a, const Hit& b) { return a.doc == b.doc && a.score == b.score; }
using Hits = std::vector<Hit>;

struct Dictionary {
    std::unordered_map<std::string, Id> ids;
    std::vector<double> idf;
    std::vector<Term> analyze(std::string_view query) const;
};

// Every path reuses token IDs, document frequencies and length normalization.
// The reference has no term-to-document lookup.
class Corpus {
public:
    explicit Corpus(const std::vector<std::string>& lines);
    std::vector<Term> analyze(std::string_view query) const { return dictionary_->analyze(query); }
    const std::vector<Document>& documents() const { return docs_; }
    const std::shared_ptr<const Dictionary>& dictionary() const { return dictionary_; }
    std::size_t vocabulary_size() const { return dictionary_->idf.size(); }
    Hits scan(std::string_view query, std::size_t k) const;
private:
    std::vector<Document> docs_;
    std::shared_ptr<const Dictionary> dictionary_;
};

class Index {
public:
    explicit Index(const Corpus& corpus);
    Index(Corpus&&) = delete;
    Hits retrieve(std::string_view query, std::size_t k) const;
    std::size_t posting_count() const;
    std::size_t reserved_bytes() const;
private:
    const Corpus& corpus_;
    std::vector<std::vector<Entry>> lists_;
};

// Same results as Index, but skips blocks of postings that cannot reach the top k.
// It owns all it needs, so it can outlive the corpus or be loaded without one.
class PrunedIndex {
public:
    static constexpr std::size_t block_size = 128;
    // Lists are stored back to back: term t owns postings [starts[t], starts[t + 1]),
    // with strictly increasing document IDs below `documents`.
    struct Postings { std::vector<std::size_t> starts; std::vector<Entry> entries; };

    explicit PrunedIndex(const Corpus& corpus);
    PrunedIndex(std::unordered_map<std::string, Id> ids, Postings postings, std::size_t documents);
    // `scored`, if given, receives the number of postings whose BM25 contribution was computed.
    Hits retrieve(std::string_view query, std::size_t k, std::size_t* scored = nullptr) const;
    const Dictionary& dictionary() const { return *dictionary_; }
    const Postings& postings() const { return postings_; }
    std::size_t document_count() const { return norms_.size(); }
    std::size_t reserved_bytes() const;
private:
    struct Block { double bound; Id last; };
    struct Cursor;
    void build_blocks();
    std::shared_ptr<const Dictionary> dictionary_;
    Postings postings_;
    std::vector<double> norms_;
    std::vector<Block> blocks_;
    std::vector<std::size_t> block_starts_;
};

}
