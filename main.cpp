#include "index_file.hpp"
#include <charconv>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>

void benchmark(std::size_t docs);
void benchmark(const std::vector<std::string>& lines, const std::vector<std::string>& queries);

namespace {
std::size_t number(std::string_view arg, const char* name) {
    std::size_t value{};
    auto [p, err] = std::from_chars(arg.data(), arg.data() + arg.size(), value);
    if (p != arg.data() + arg.size() || err != std::errc{}) {
        throw std::invalid_argument(std::string(name) + " must be a non-negative integer");
    }
    return value;
}

std::vector<std::string> read_lines(const char* path) {
    std::ifstream file(path);
    if (!file) throw std::runtime_error(std::string("cannot open ") + path);
    std::vector<std::string> lines;
    for (std::string line; std::getline(file, line);) lines.push_back(line);
    if (file.bad()) throw std::runtime_error(std::string("cannot read ") + path);
    return lines;
}

std::string join(char** first, char** last) {
    std::string query = *first;
    while (++first != last) { query += ' '; query += *first; }
    return query;
}

void print(const search::Hits& hits, const std::vector<std::string>& lines) {
    for (auto h : hits) std::cout << h.doc + 1 << '\t' << std::fixed << std::setprecision(6)
                                  << h.score << '\t' << lines[h.doc] << '\n';
}
}

int main(int argc, char** argv) {
    try {
        const std::string_view command = argc > 1 ? argv[1] : "";
        if (command == "search" && argc >= 5) {
            const auto k = number(argv[3], "K");
            const auto lines = read_lines(argv[2]);
            const search::Corpus corpus(lines);
            print(search::Index(corpus).retrieve(join(argv + 4, argv + argc), k), lines);
        } else if (command == "build" && argc == 4) {
            const auto lines = read_lines(argv[2]);
            const search::PrunedIndex index{search::Corpus(lines)};
            const auto bytes = search::save(argv[3], index, lines);
            std::cout << "documents=" << lines.size() << " terms=" << index.dictionary().ids.size()
                      << " postings=" << index.postings().entries.size() << " file_bytes=" << bytes << '\n';
        } else if (command == "query" && argc >= 5) {
            const auto k = number(argv[3], "K");
            const auto saved = search::load(argv[2]);
            print(saved.index.retrieve(join(argv + 4, argv + argc), k), saved.lines);
        } else if (command == "bench" && argc == 2) {
            benchmark(12000);
        } else if (command == "bench" && argc == 3) {
            benchmark(number(argv[2], "DOCS"));
        } else if (command == "bench" && argc == 4) {
            benchmark(read_lines(argv[2]), read_lines(argv[3]));
        } else {
            std::cerr << "Usage: postings search FILE K QUERY...\n"
                         "       postings build FILE INDEX\n"
                         "       postings query INDEX K QUERY...\n"
                         "       postings bench [DOCS | FILE QUERIES]\n";
            return 2;
        }
        // A full disk or closed pipe must not look like a complete result.
        if (!std::cout.flush()) throw std::runtime_error("cannot write output");
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
