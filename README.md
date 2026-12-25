# Posting List Lab

Search a text file with BM25, then measure when a postings index pays for itself. A full scan, an exhaustive index and a block-pruned index return exactly the same documents, scores and order. Each line is one document; the CLI prints the matching line number, relevance score, and text. No external libraries, server, or downloads at runtime.

**Case study:** [When a full scan beats an index](docs/when-a-full-scan-beats-an-index.md) explains why a rare item lookup and a search for `stock` favored opposite retrieval paths, and what it took for an index to win both.

```sh
# Linux or WSL, with a C++17 compiler (c++, clang++, or zig c++).
mkdir -p build
c++ -std=c++17 -O3 -DNDEBUG -ffp-contract=off search.cpp index_file.cpp main.cpp bench.cpp -o build/postings
c++ -std=c++17 -O3 -DNDEBUG -ffp-contract=off search.cpp index_file.cpp tests.cpp -o build/tests
./build/tests
./build/postings search example.txt 3 copper lantern
./build/postings build example.txt build/example.index
./build/postings query build/example.index 3 copper lantern
./build/postings bench
```

`-ffp-contract=off` changes nothing on baseline x86-64. Where fused multiply-add is available (ARM, `-march=native`), GCC may otherwise round the paths differently, and the exactness tests fail.

CI builds with g++ and clang++, warnings as errors, both optimized and under the address and undefined-behavior sanitizers. It also runs the relevance gate below over all 300 SciFact queries.

## What is compared

All paths lowercase ASCII letters, split on non-alphanumeric bytes, and use the same document frequencies and BM25 scoring (`k1=1.2`, `b=0.75`). Multiple query terms are ORed; repeats multiply a term's weight. Only positive-score hits are returned, ordered by score descending, then line number ascending. An all-unknown query stops after the dictionary lookup in every path.

- **Scan** is a competitive reference, not repeated raw-text tokenization: it visits every document for a known query and looks up term frequencies in each sorted document vector.
- **Index** stores `(document ID, term frequency)` once per document/term, traverses only the relevant lists, and accumulates scores in a sparse hash table.
- **Pruned index** stores the same postings back to back and cuts each list into blocks of 128. Each block keeps its last document ID and the largest BM25 contribution inside it, before the query's term weight is applied. Lists are walked together in document order, so there is no hash table.

### Why skipping is safe

Once `k` hits are held, the lowest of their scores is the score to beat. Between two block ends, each list has one bound. If the bounds of some lists add up to no more than the score to beat, a document found only in those lists cannot enter, so they are read only for documents that another list supplies. If that covers every list, the whole stretch is skipped. Documents arrive in ID order, so an equal score loses the tie and can be skipped too.

There is no rounding tolerance. Bounds are maxima of the exact doubles that scoring uses and are added in the same term order. Rounding never reverses an inequality, so a computed bound cannot fall below the computed score.

## Saved index

`build` writes the lines, terms and postings to one file. Postings are varint-coded gaps between document IDs, each with its count. A version, a size and a CRC-32 guard the file. Only integers and text are stored: lengths, IDF and block bounds are recomputed on load, so a loaded index scores identically and a file cannot supply a false bound.

Writes go to a temporary file that is synced, then renamed over the target, so readers see the old index or the new one. A process killed mid-write can leave a `.tmp.PID` file behind. Loading rejects wrong-version, truncated and altered files. The CRC catches accidents, not attackers, so the parser also checks every read against the bytes left.

The whole file is read and decoded before the first query. A one-shot `query` over a million lines took 1.44 s against 2.84 s for `search`, nearly all of it loading. A long-lived process would pay that once; memory-mapping the postings would avoid it.

## Tests

`build/tests` compares scan, index, pruned index and a saved-and-reloaded index on 48,000 seeded queries over 4,000 random corpora, with ties, repeated and unknown terms, empty documents, `k=0` and `k` above the corpus size. Another case builds scores that are equal on paper and differ only in the last bit. For the file format it tries every value of every byte and every truncation of a small index, then repeats the changes with the checksum corrected so that they reach the parser.

## Benchmark protocol

The fixture uses seed `1207`, 12,000 synthetic 12-token documents, and `k=10`. Each document contains `stock`, one unique `itemN`, and ten tokens sampled from 256 parts. Each pass contains 60 queries, 12 per regime: unique-item lookups, repeats of the ubiquitous `stock`, mixed part/item lookups, absent strings, and `stock` again with `k` set to the whole corpus, where nothing can be skipped. A single thread runs every path on the same in-memory snapshot, rotating which goes first. Every query checks **exact score and document order**, outside the timer.

Three warmup passes precede 12 measured passes: 144 single-query samples per path per regime. Reported latencies are nearest-rank microseconds including query analysis, scoring, and top-k selection, excluding corpus setup, checking and I/O. Build timings are separate single observations. Reserved index bytes count vector capacities; this is **additional index storage** without the shared dictionary, not process RSS, peak build memory, or scratch space.

`bench DOCS` changes the corpus size (three measured passes above 100,000). `bench FILE QUERIES` runs your own lines and queries at `k` of 10, 100 and the whole corpus.

### Linux VM, three paths

Shared 4-core VM, Intel Xeon at 2.10 GHz, Ubuntu 24.04, g++ 13.3 with the flags above. Each cell is the median of five runs' p50 / p95, in microseconds.

| 12,000 documents | Scan | Index | Pruned | Postings scored |
| --- | ---: | ---: | ---: | ---: |
| Rare | 134 / 197 | 3.1 / 5.2 | 1.4 / 4.5 | 12 of 12 |
| Common | 218 / 310 | 716 / 1,124 | **5.0 / 7.5** | 1,536 of 144,000 |
| Mixed | 437 / 568 | 42 / 79 | 11 / 19 | 5,173 of 5,529 |
| Unknown | 0.26 / 0.98 | 0.38 / 0.97 | 0.42 / 1.99 | 0 of 0 |
| Common, `k` = all | 1,108 / 1,526 | 1,674 / 2,401 | 905 / 1,218 | 144,000 of 144,000 |

Common-term p50 ranged over 183 to 232 for the scan, 658 to 786 for the index and 4.7 to 5.1 for the pruned path. **It is a best case for skipping:** every document has 12 tokens and one `stock`, so all scores tie and the first block settles the query. With `k` = all, sorting the hits takes most of the time. Unknown-query times are timer overhead.

One million documents, median of three runs, 36 samples per path per run:

| 1,000,000 documents | Scan p50 | Index p50 | Pruned p50 | Postings scored |
| --- | ---: | ---: | ---: | ---: |
| Rare | 28,600 | 11 | 3.2 | 12 of 12 |
| Common | 40,300 | 98,800 | 373 | 1,536 of 12,000,000 |
| Mixed | 53,900 | 10,500 | 96 | 17,164 of 461,788 |

These vary more: 276 to 395 for the pruned common query, 34,800 to 46,200 for the scan. The pruned path still steps over every block, so its cost grows with the list even when it scores 128 postings.

Natural text is the harder test. All 300 judged SciFact queries over 5,183 abstracts, median of three runs:

| SciFact queries | Scan | Index | Pruned | Postings scored | Pruned slower on |
| --- | ---: | ---: | ---: | ---: | ---: |
| `k=10` | 2,212 / 4,036 | 329 / 551 | 119 / 401 | 24% | 18 of 300 |
| `k=100` | 2,214 / 4,081 | 358 / 582 | 210 / 536 | 41% | 38 of 300 |
| `k` = all | 2,752 / 4,661 | 881 / 1,275 | 701 / 1,153 | 100% | 34 of 300 |

**Pruning does not always win.** The last column counts queries whose median pruned time was above the better of the other two. In a separate per-query check against the index, the slower queries averaged about 20 distinct known terms and the others about 11, and the worst took 1.6 times as long: each document costs a pass over every list, while the hash table pays only per posting. Skipping is not the only gain either. For eight very common words (`the`, `of`, `and`, `in`, `to`, `with`, `that`, `for`) at `k=100`, 99% of postings were still scored, yet the median fell from 235 to 65: dropping the hash table did that.

| Storage | Text | Postings | Index in memory | Pruned in memory | On disk, without text | Whole file |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 12,000 synthetic | 1.18 MB | 141,921 | 1.57 MB | 1.76 MB | 0.33 MB | 1.51 MB |
| SciFact | 8.05 MB | 633,514 | 8.03 MB | 6.99 MB | 1.47 MB | 9.52 MB |
| 1,000,000 synthetic | 101 MB | 11,825,697 | 175 MB | 153 MB | 28.7 MB | 130 MB |

Text is the lines plus the dictionary terms, which the in-memory figures leave out.

### Earlier measurement: WSL2 laptop, two paths

Revision `e8d52ec`, before the pruned index. Ubuntu 24.04 under WSL2, x86-64 Intel Core Ultra 7 165H; Zig 0.15.2 `c++ -std=c++17 -O3 -DNDEBUG`. Four regimes, 48 queries per pass. Do not compare its times with the tables above: machine and compiler differ.

| Query regime | Scan p50 | Scan p95 | Postings p50 | Postings p95 |
| --- | ---: | ---: | ---: | ---: |
| Rare | 85.268 | 210.501 | 1.336 | 2.112 |
| Common | 163.842 | 329.113 | 529.334 | 808.187 |
| Mixed | 203.506 | 338.223 | 27.209 | 41.880 |
| Unknown | 0.241 | 0.933 | 0.227 | 0.585 |

Preparing the shared corpus took 13.060 ms. Building the additional index took 1.751 ms and reserved 1,573,912 bytes for 141,921 postings and their list directory. The rare-term query touches just one posting. The common query touches 12,000 and pays hash-accumulation overhead; here **the scan was faster**.

None of these measurements establish throughput under concurrency or a universal speedup.

## Relevance on BEIR SciFact

The separate `retrieval/` benchmark uses all 5,183 documents and 300 judged queries in the [BEIR SciFact test split](https://github.com/beir-cellar/beir#beers-available-datasets). BM25 calls this repository's C++ pruned index for the full ranking, so nothing is skipped; its output is byte-identical to the exhaustive index used for the latencies below. Dense search uses exact cosine ranking with [all-MiniLM-L6-v2](https://huggingface.co/sentence-transformers/all-MiniLM-L6-v2/tree/1110a243fdf4706b3f48f1d95db1a4f5529b4d41), the AVX2 uint8 ONNX export, a 256-token limit, attention-mask mean pooling and L2 normalization. Both see title plus abstract. Hybrid uses reciprocal rank fusion of each system's top 100, with equal weights and `k=60`. No training or threshold tuning is needed to run it.

```sh
# Linux or WSL, x86-64/AVX2, Python 3.11+ and a C++17 compiler
mkdir -p build/retrieval
python3 -m venv build/retrieval/venv
. build/retrieval/venv/bin/activate
python -m pip install -r retrieval/requirements.txt
python retrieval/prepare.py
c++ -std=c++17 -O3 -DNDEBUG search.cpp retrieval/bm25.cpp -o build/retrieval/bm25
python -m unittest discover -s retrieval
OPENBLAS_NUM_THREADS=1 OMP_NUM_THREADS=1 TOKENIZERS_PARALLELISM=false python retrieval/benchmark.py
# The engine alone, on the lines and queries the benchmark just wrote
./build/postings bench build/retrieval/corpus.lines build/retrieval/queries.lines
```

For one local quality gate, run `OPENBLAS_NUM_THREADS=1 OMP_NUM_THREADS=1 TOKENIZERS_PARALLELISM=false python retrieval/gate.py` after setup. It rebuilds the C++ adapter, reissues all 300 queries to all three systems, writes fresh results, and exits nonzero if any of the nine [checked-in floors](retrieval/thresholds.json) is missed. The floors sit 0.006 to 0.015 below the measured baselines; they are drift tolerances, not generalization targets. The gate never uses an old report as evidence. Only document embeddings are cached across runs, keyed by the model, tokenizer, corpus, runtime and encoding code. `--thresholds FILE` substitutes a different set of floors; latency is reported but not gated on shared hardware.

| System | Recall@10 | nDCG@10 | MRR | p50 ms | p95 ms |
|---|---:|---:|---:|---:|---:|
| C++ BM25 | 0.7843 | 0.6622 | 0.6348 | 5.64 | 12.49 |
| MiniLM | 0.7806 | 0.6391 | 0.6037 | 17.83 | 39.63 |
| RRF hybrid | 0.8089 | 0.6772 | 0.6462 | 23.71 | 47.62 |

This run used Ubuntu under WSL2 on a shared Core Ultra 7 165H, Zig 0.15.2 `c++ -O3`, ONNX Runtime 1.23.2 CPU, one inference/BLAS thread and sequential queries. Each system received five warm-up queries, then one timed observation per judged query, rotating system order. Percentiles use nearest rank. These are warm single-query latencies, not an isolated throughput benchmark.

Hybrid improved mean nDCG@10 by 0.0150 over BM25 but lost on **38 of 300** queries. On query 303, which names DMRT1 and MHM, BM25 ranked the first relevant document 2nd and dense ranked it 507th. The document got no dense vote in the top-100 fusion pool and fell to 14th. On query 660 it moved from 1st in BM25 to 8th in hybrid (dense: 620th). Exact-term evidence can be outweighed by agreement on other documents. The result is specific to these judgments, this encoder and this corpus.

Recall@10 and nDCG@10 are macro averages over judged queries. MRR uses the first judged-relevant document in each system's **returned list**, not just its top ten; a miss scores zero. The lexical system returns positive-score matches, dense ranks the whole corpus, and hybrid can return at most 200 candidates. Unjudged documents count as nonrelevant. Ties use corpus row order. The per-query timer includes query processing, ranking, BM25 subprocess communication, and both retrieval calls plus fusion for hybrid. It excludes model loading, document encoding, index construction, warm-up, and metric calculation. Disk artifacts stay under ignored `build/retrieval/`.

Data: [SciFact, Wadden et al.](https://aclanthology.org/2020.emnlp-main.609/), [CC BY-NC 2.0 per AllenAI](https://huggingface.co/datasets/allenai/scifact); [BEIR, Thakur et al.](https://arxiv.org/abs/2104.08663). The model is [Apache-2.0](https://huggingface.co/sentence-transformers/all-MiniLM-L6-v2). Neither weights nor dataset text are vendored.
