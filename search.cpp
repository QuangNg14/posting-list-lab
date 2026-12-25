#include "search.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <stdexcept>

namespace search {
namespace {

std::vector<std::string> tokens(std::string_view text) {
    std::vector<std::string> result;
    std::string token;
    for (char c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) token += c;
        else if (!token.empty()) { result.push_back(token); token.clear(); }
    }
    if (!token.empty()) result.push_back(token);
    return result;
}

std::vector<Entry> frequencies(std::vector<Id>& ids) {
    std::sort(ids.begin(), ids.end());
    std::vector<Entry> result;
    for (Id id : ids) {
        if (result.empty() || id != result.back().id) result.push_back({id, 1});
        else ++result.back().count;
    }
    return result;
}

double saturation(std::uint32_t count, double norm) { return count * 2.2 / (count + norm); }

// Paths agree bit for bit only if each contribution is rounded before it is added to a total.
// GCC may fuse the two steps on targets with FMA (ARM, -march=native); -ffp-contract=off stops it.
double contribution(const Term& t, const Entry& e, double norm) {
    return t.weight * saturation(e.count, norm);
}

double inverse_frequency(std::size_t documents, std::size_t matching) {
    return std::log1p((documents - matching + 0.5) / (matching + 0.5));
}

// Turns document lengths into BM25 length normalization, in place.
void normalize(std::vector<double>& lengths) {
    double total = 0;
    for (double length : lengths) total += length;
    const double average = total == 0 ? 1.0 : total / lengths.size();
    for (double& length : lengths) length = 1.2 * (0.25 + 0.75 * length / average);
}

bool ranks_before(const Hit& a, const Hit& b) {
    return a.score != b.score ? a.score > b.score : a.doc < b.doc;
}

Hits top(Hits hits, std::size_t k) {
    const auto count = std::min(k, hits.size());
    std::partial_sort(hits.begin(), hits.begin() + count, hits.end(), ranks_before);
    hits.resize(count);
    return hits;
}

constexpr Id no_doc = std::numeric_limits<Id>::max();

Id checked_id(std::size_t value) {
    if (value >= no_doc) throw std::length_error("corpus exceeds 32-bit index");
    return static_cast<Id>(value);
}
}

Corpus::Corpus(const std::vector<std::string>& lines) {
    checked_id(lines.size());
    Dictionary dictionary;
    std::vector<std::size_t> df;
    std::vector<double> norms;
    for (const auto& line : lines) {
        std::vector<Id> ids;
        for (const auto& token : tokens(line)) {
            auto [it, fresh] = dictionary.ids.try_emplace(token, checked_id(dictionary.ids.size()));
            if (fresh) df.push_back(0);
            ids.push_back(it->second);
        }
        checked_id(ids.size());
        auto terms = frequencies(ids);
        for (auto e : terms) ++df[e.id];
        docs_.push_back({std::move(terms), 0});
        norms.push_back(static_cast<double>(ids.size()));
    }
    normalize(norms);
    for (std::size_t i = 0; i < docs_.size(); ++i) docs_[i].norm = norms[i];
    for (auto n : df) dictionary.idf.push_back(inverse_frequency(docs_.size(), n));
    dictionary_ = std::make_shared<const Dictionary>(std::move(dictionary));
}

std::vector<Term> Dictionary::analyze(std::string_view query) const {
    std::vector<Id> found;
    for (const auto& token : tokens(query)) {
        if (auto it = ids.find(token); it != ids.end()) found.push_back(it->second);
    }
    checked_id(found.size());
    std::vector<Term> terms;
    for (auto e : frequencies(found)) terms.push_back({e.id, e.count * idf[e.id]});
    return terms;
}

Hits Corpus::scan(std::string_view query, std::size_t k) const {
    const auto terms = analyze(query);
    Hits hits;
    if (terms.empty() || k == 0) return hits;
    for (Id id = 0; id < docs_.size(); ++id) {
        const auto& doc = docs_[id];
        double score = 0;
        for (const auto& t : terms) {
            const auto pos = std::lower_bound(doc.terms.begin(), doc.terms.end(), t.id,
                                              [](Entry e, Id term) { return e.id < term; });
            if (pos != doc.terms.end() && pos->id == t.id) score += contribution(t, *pos, doc.norm);
        }
        if (score > 0) hits.push_back({id, score});
    }
    return top(std::move(hits), k);
}

Index::Index(const Corpus& corpus) : corpus_(corpus), lists_(corpus.vocabulary_size()) {
    for (Id id = 0; id < corpus.documents().size(); ++id) {
        for (auto e : corpus.documents()[id].terms) lists_[e.id].push_back({id, e.count});
    }
}

Hits Index::retrieve(std::string_view query, std::size_t k) const {
    const auto terms = corpus_.analyze(query);
    if (terms.empty() || k == 0) return {};
    std::unordered_map<Id, double> scores;
    for (const auto& t : terms) {
        for (const auto& e : lists_[t.id]) {
            scores[e.id] += contribution(t, e, corpus_.documents()[e.id].norm);
        }
    }
    Hits hits;
    hits.reserve(scores.size());
    for (auto [id, score] : scores) hits.push_back({id, score});
    return top(std::move(hits), k);
}

std::size_t Index::posting_count() const {
    std::size_t n = 0;
    for (const auto& list : lists_) n += list.size();
    return n;
}

std::size_t Index::reserved_bytes() const {
    std::size_t n = lists_.capacity() * sizeof(std::vector<Entry>);
    for (const auto& list : lists_) n += list.capacity() * sizeof(Entry);
    return n;
}

PrunedIndex::PrunedIndex(const Corpus& corpus) : dictionary_(corpus.dictionary()) {
    auto& [starts, entries] = postings_;
    starts.assign(corpus.vocabulary_size() + 1, 0);
    for (const auto& doc : corpus.documents()) {
        norms_.push_back(doc.norm);
        for (auto e : doc.terms) ++starts[e.id + 1];
    }
    std::partial_sum(starts.begin(), starts.end(), starts.begin());
    entries.resize(starts.back());
    auto next = starts;
    for (Id id = 0; id < corpus.documents().size(); ++id) {
        for (auto e : corpus.documents()[id].terms) entries[next[e.id]++] = {id, e.count};
    }
    build_blocks();
}

PrunedIndex::PrunedIndex(std::unordered_map<std::string, Id> ids, Postings postings, std::size_t documents)
    : postings_(std::move(postings)), norms_(documents) {
    // Document lengths and frequencies follow from the postings, and the doubles from those,
    // through the same functions Corpus uses. A loaded index therefore scores identically.
    Dictionary dictionary{std::move(ids), {}};
    for (std::size_t t = 0; t + 1 < postings_.starts.size(); ++t) {
        dictionary.idf.push_back(inverse_frequency(documents, postings_.starts[t + 1] - postings_.starts[t]));
    }
    dictionary_ = std::make_shared<const Dictionary>(std::move(dictionary));
    for (auto e : postings_.entries) norms_[e.id] += e.count;
    normalize(norms_);
    build_blocks();
}

void PrunedIndex::build_blocks() {
    const auto& [starts, entries] = postings_;
    block_starts_.push_back(0);
    for (std::size_t t = 0; t + 1 < starts.size(); ++t) {
        for (auto i = starts[t]; i < starts[t + 1]; i += block_size) {
            const auto end = std::min(i + block_size, starts[t + 1]);
            Block block{0, entries[end - 1].id};
            for (auto j = i; j < end; ++j) {
                block.bound = std::max(block.bound, saturation(entries[j].count, norms_[entries[j].id]));
            }
            blocks_.push_back(block);
        }
        block_starts_.push_back(blocks_.size());
    }
}

struct PrunedIndex::Cursor {
    double weight;
    const Entry* begin;
    const Entry* end;
    const Block* blocks_begin;
    const Block* blocks_end;
    const Entry* at = begin;            // first posting not yet passed
    const Block* block = blocks_begin;  // first block not yet passed
    double bound = 0;                   // most this list can add to a document in this window
    double score = 0;                   // what it adds to the current document
    bool required = true;

    Id doc() const { return at == end ? no_doc : at->id; }
    Id block_last() const { return block == blocks_end ? no_doc : block->last; }
    void seek(Id target) {
        while (block != blocks_end && block->last < target) ++block;
        if (block == blocks_end) { at = end; return; }
        at = std::max(at, begin + (block - blocks_begin) * block_size);
        while (at->id < target) ++at;  // stays inside the block, whose last ID is >= target
    }
};

// Document-at-a-time MaxScore over block bounds. Document IDs are cut into windows that end
// where the nearest block ends, so each list has a single bound inside a window.
//
// Skipping needs no tolerance. Every total, bound or score, is added in term order, and rounded
// addition and multiplication never reverse an inequality: replacing contributions with values
// at least as large yields a computed total at least as large as the computed score.
Hits PrunedIndex::retrieve(std::string_view query, std::size_t k, std::size_t* scored) const {
    std::vector<Cursor> lists;
    if (k > 0) {
        for (const auto& t : dictionary_->analyze(query)) {
            const auto* entries = postings_.entries.data();
            lists.push_back({t.weight, entries + postings_.starts[t.id], entries + postings_.starts[t.id + 1],
                             blocks_.data() + block_starts_[t.id], blocks_.data() + block_starts_[t.id + 1]});
        }
    }
    std::size_t work = 0;
    const auto contribute = [&](Cursor& list, Id doc) {
        if (list.doc() != doc) return 0.0;
        ++work;
        return list.weight * saturation(list.at++->count, norms_[doc]);
    };
    Hits best;             // once it holds k hits, a heap with the lowest-ranked in front
    double threshold = 0;  // score to beat; documents arrive in ID order, so a tie loses
    for (Id from = 0;;) {
        Id last = no_doc;
        for (auto& list : lists) {
            list.seek(from);
            last = std::min(last, list.block_last());
        }
        if (last == no_doc) break;
        // Lists whose bounds together stay within the threshold are optional: a document found
        // only in those cannot enter. If every list is optional, the window is skipped.
        double optional = 0;
        Id next = no_doc;
        for (auto& list : lists) {
            list.bound = list.doc() > last ? 0 : list.weight * list.block->bound;
            list.required = optional + list.bound > threshold;
            if (list.required) next = std::min(next, list.doc());
            else optional += list.bound;
        }
        while (next <= last) {
            const Id doc = next;
            next = no_doc;
            double bound = 0;
            for (auto& list : lists) {
                if (list.required) {
                    list.score = contribute(list, doc);
                    next = std::min(next, list.doc());
                }
                bound += list.required ? list.score : list.bound;
            }
            if (bound <= threshold) continue;
            Hit hit{doc, 0};
            for (auto& list : lists) {
                if (!list.required) {
                    list.seek(doc);
                    list.score = contribute(list, doc);
                }
                hit.score += list.score;
            }
            if (hit.score <= threshold) continue;
            if (best.size() == k) {
                std::pop_heap(best.begin(), best.end(), ranks_before);
                best.back() = hit;
                std::push_heap(best.begin(), best.end(), ranks_before);
            } else {
                best.push_back(hit);
                if (best.size() == k) std::make_heap(best.begin(), best.end(), ranks_before);
            }
            if (best.size() == k) threshold = best.front().score;
        }
        from = last + 1;
    }
    std::sort(best.begin(), best.end(), ranks_before);
    if (scored) *scored = work;
    return best;
}

std::size_t PrunedIndex::reserved_bytes() const {
    return postings_.starts.capacity() * sizeof(std::size_t) + postings_.entries.capacity() * sizeof(Entry)
        + norms_.capacity() * sizeof(double) + blocks_.capacity() * sizeof(Block)
        + block_starts_.capacity() * sizeof(std::size_t);
}
}
