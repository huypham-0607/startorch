# PageRank Design

Global PageRank over the full-en citation graph: a one-time offline computation that gives every full-en paper an
authority score, later combined with BM25 when reranking search results.

**Status:** design complete, implementation not started. Drafted by the user, reviewed and completed together
(2026-11-28 to 2026-12-05). The work has two stages:

1. **Graph and PageRank** (this document's plan, §4): build the citation graph, compute the scores, check them.
2. **Reranking** (later): use the scores in search. §1.5 records the agreed starting points; it gets its own
   design pass and plan once stage 1's scores have been checked.

Sizes for full-en use n = 345,897,793 papers (measured) and m ≈ 2.8B citations. **m is an estimate** from 24 of the
2,446 corpus files; the graph build reports the exact count.

### Decisions

| # | Decision |
|---|---|
| 1 | **The graph covers full-en only,** and uses full-en's mapped ids, so scores and search results need no extra id mapping. |
| 2 | **The lookup stays where it is** (`<index_root>/lookup/doc_ids.bin`) and is shared by search, the graph and the scores. The tokenizer keeps writing it; lexical search is unchanged. |
| 3 | **Files are tied to the lookup by `n` and its first and last raw ids,** a quick check at load. If the corpus or a profile's filter changes, run the whole pipeline in one go (§2), so the index, graph and scores always come from the same lookup. A full checksum is a separate, later change (`algorithm_design.md` §3.10). |
| 4 | **Only edges with both papers in full-en are kept.** Duplicates and self-citations are dropped. Out-degree is counted after cleaning, so every non-dangling paper's links add up to 1. |
| 5 | **CSC layout** (grouped by cited paper), built through temporary files split by cited-id range. Paper ids are `uint32`; the build fails above 2³² papers (§1.1). |
| 6 | **The user's α formulation** of the power method, with links and dangling mass using the full score `s + α`. |
| 7 | **`follow_prob` = 0.5** (Chen et al.), uniform teleport vector `v`. |
| 8 | **Stop when the L1 change is at most `1e-10`,** with a configurable cap of 50 iterations. Every iteration is logged, to the log and a CSV. |
| 9 | **Scores are saved as float32 `n × s`,** memory-mapped at search time, with `n × α` in the metadata. |
| 10 | **Python** reads the corpus and cleans references; **C++** builds the CSC and runs PageRank. |
| 11 | **Commands:** `build-graph` and `compute-pagerank`, each verifying its own output; `verify-graph` and `verify-pagerank` for checking later, for example after a copy. |
| 12 | **Memory caps for full-en runs:** 8 GB for `build-graph`, 16 GB for `compute-pagerank`, each in its own systemd scope. |
| 13 | **xpac is ignored for now.** If needed later, `is_xpac` is added to the ingest pipeline at the next snapshot, not fetched by a one-off script. |

---

## 1. Design

### 1.1 Graph data

**Ids.** A paper's mapped id is its position in `doc_ids.bin`, which lists the profile's raw ids in ascending order.
Graph arrays are indexed by mapped id.

**Paper ids are stored as `uint32`, unlike the index's 64-bit `doc_id_t`** (user's decision, 2026-12-05, for
memory). **The build fails if the profile has more than 2³² papers**, so every mapped id fits; it never wraps.
`out_degree` is `uint32` too, and the build fails if a paper's count would overflow it. Offsets, m, n and every
other count stay `uint64`.

The index stores a doc id once per block (94M blocks), so 64-bit cost about 1.1 GiB there. The graph stores one per
citation, in `sources`, its largest file, which PageRank reads in full on every iteration:

| `sources` as | Disk | Temporary files | Read per PageRank iteration |
|---|---|---|---|
| `uint32` (chosen) | about 11.2 GB | about 22.5 GB | about 11.2 GB |
| `uint64` (not chosen) | about 22.5 GB | about 45 GB | about 22.5 GB |

With `uint64`, under the 16 GB cap and with 5.5 GB of score arrays, `sources` could not stay cached, and each
iteration would re-read most of it from disk. 2³² is 12 times full-en and 8 times the whole corpus. The numbers are
the same mapped ids as the index's, only stored narrower: the reranker takes BMW's 64-bit ids, checks each is below
n, and reads `pagerank.bin` at that position.

**Which papers.** The graph reads the same papers as the tokenizer: the profile's materialized subset, or the full
corpus through its filter. Only `id` and `referenced_works` are read. The build fails if the number of rows is not
exactly n, or a row's id is not in the lookup: either means the lookup is from another build.

**Cleaning,** for each citing paper:

| Case | Action |
|---|---|
| Cited paper not in full-en (outside the subset, or missing from the corpus) | Drop the edge; count it in the report only |
| The same reference listed more than once | Keep one |
| The paper cites itself | Drop the edge |
| Null or empty reference list | Keep the paper; it is dangling |
| A malformed id (not `W` plus digits) | Fail, naming the file and the id |

Edges from papers outside full-en are never read. Each paper is one row in one file, so removing duplicates file by
file removes them for each paper. A paper whose references are all dropped becomes dangling.

**Finding cited papers.** For each file, sort its unique cited ids, then binary-search them in the memory-mapped
lookup (`np.searchsorted`). Ids that are not found are dropped. `DocIdLookup.mapped_ids` raises on unknown ids, so
the graph code gets a variant that returns the matches and a mask.

**Building the CSC within fixed memory.** The approach resembles SPIMI, but needs no k-way merge, because each
temporary file covers its own range of cited papers:

1. **Python, one batch of rows at a time (100,000 works by default):** read, map and clean the references, then
   append each kept edge as a `(cited, citing)` pair of `uint32`s to one of 256 temporary files, chosen by the cited
   paper's id range (equal ranges of ⌈n/256⌉ ids). Memory stays flat: one batch's references, plus the mapped
   lookup. Batches, not whole files, because a subset can be one large file (math-en's is 955 MB). The temporary
   files take about 22.5 GB (estimate), and go in `graph/partial/`.
2. **C++, one temporary file at a time, in id order:** read it, sort it by `(cited, citing)`, and append the citing
   ids to `sources.bin`. Count each cited paper's edges for `offsets.bin`, and each citing paper's edges for
   `out_degree.bin`. A repeated pair here means a cleaning bug, and fails the build.

The largest temporary file sets the C++ step's memory. Citations are uneven, so the build reports every file's size,
and fails with a clear message if one is over a limit (for example 2 GiB); the fix is more files.

**Files** in `<index_root>/graph/`. Each data file starts with the same 16-byte header as the lexical index's files
(magic, version, element size, reserved):

| File | Contents | full-en size |
|---|---|---|
| `offsets.bin` | `uint64[n+1]`: paper p's citing papers are `sources[offsets[p] .. offsets[p+1])` | 2.77 GB |
| `sources.bin` | `uint32[m]`: citing paper ids, ascending within each cited paper | about 11.2 GB |
| `out_degree.bin` | `uint32[n]`: each paper's references after cleaning; 0 means dangling | 1.38 GB |
| `graph_meta.bin`, `graph_meta.txt` | Written last: format version, n, m, the lookup's first and last raw ids, and the report below | small |

**The report** (in `graph_meta.txt` and the log): papers read, references read, references dropped because the cited
paper is not in full-en, duplicates, self-citations, edges kept, dangling papers (and how many became dangling
through cleaning), uncited papers, and the largest in- and out-degree.

**Rebuilding.** `build-graph` first removes `graph_meta.bin`/`.txt`, then the data files and anything in
`graph/partial/`, so an interrupted build never leaves a graph that looks finished. There is no resume within a
build: an interrupted build starts again. After the graph passes verification, `graph/partial/` is deleted.

### 1.2 Power method

A paper's full score is `x[p] = s[p] + α`. `s` is the part that comes from citations; `α` is the part every paper
gets, from teleporting and from dangling papers. Uniform `v` makes that part the same for every paper, so one number
holds it. Writing `d` for `follow_prob`:

```text
start:   s[p] = 0 for every paper, α = 1/n
repeat:
  pass 1, over papers:
    c[u] = (s[u] + α) / out[u]           if out[u] > 0
    δ   += s[u] + α                      if out[u] = 0   (dangling mass)
  α' = (1 - d + d·δ) / n
  pass 2, over cited papers:
    s'[p] = d · sum of c[u] over u in sources[offsets[p] .. offsets[p+1])
    Δ    += |(s'[p] + α') - (s[p] + α)|  (the L1 change of the full score)
  s = s', α = α'
until Δ ≤ tolerance, or the iteration cap is reached
```

- **Both `c` and `δ` must use `s + α`.** Leaving α out of the links gave the wrong order in tests (total score 0.6
  instead of 1); leaving it out of `δ` shrank all scores (total 0.82).
- **Pass 2 reads the current α,** not the next one, so each step is a true power-iteration step.
- **`s` is overwritten in place:** pass 2 reads only `c`, and reads `s[p]` just before replacing it.
- **Memory:** `s` and `c` are `double` arrays in RAM, 2.77 GB each. `offsets`, `sources` and `out_degree` are
  memory-mapped and read in order; under a memory cap, the OS can drop their pages and re-read them.
- **Cost:** `O(n + m)` per iteration. Pass 2's random reads of `c` will probably take most of the time.

**Threads.** Both passes are split into a fixed number of chunks (for example 4,096), whatever the thread count.
Threads take the next chunk until none are left.
- **Pass 1** chunks are equal ranges of papers. Each thread writes only its own part of `c`.
- **Pass 2** chunks are ranges of cited papers with roughly equal *edges + papers*, found once from `offsets`. A few
  papers have huge numbers of citations, so equal paper counts would leave some threads far behind. Each thread
  writes only its own part of `s`, so no atomics are needed.
- **Partial sums** (`δ`, `Δ`, the total score) are kept per chunk and added in chunk order, so results are
  bit-for-bit the same for any number of threads. No `-ffast-math`, no `-march=native`.

**Checks during the run.** Any failure stops the run with an error and writes no scores:
- **Total score:** `Σs + n·α` stays within `1e-9` of 1.
- **Contraction:** each `Δ` is at most `d` times the previous one, apart from rounding. A larger ratio, while the
  previous `Δ` is above `1e-12`, means a bug.
- **Values:** every score is finite and not negative.
- **Iteration cap:** reached before `Δ ≤ tolerance`.

**Logging.** Each iteration appends a row to `pagerank/iterations.csv`, written immediately, so a failed run still
leaves a record. It also goes to the normal log:

| Column | Meaning |
|---|---|
| `iteration`, `l1_change`, `ratio` | Convergence: `Δ`, and `Δ` divided by the previous `Δ` |
| `alpha`, `dangling_mass`, `mass_error` | α, `δ`, and the total score minus 1 |
| `max_score` | The largest `n·x` |
| `pass1_seconds`, `pass2_seconds`, `edges_per_second` | Speed |

Each run also logs its settings, n, m, dangling and uncited counts, thread count, total time and peak memory.

### 1.3 Score file

**Files** in `<index_root>/pagerank/`:

| File | Contents | full-en size |
|---|---|---|
| `pagerank.bin` | 16-byte header, then `float32[n]`: each paper's authority `a = n·s` | 1.38 GB |
| `pagerank_meta.bin`, `pagerank_meta.txt` | Written last, only if the run converged (see below) | small |
| `iterations.csv` | The per-iteration log (§1.2) | small |

**Why `n·s`:** uncited papers get exactly 0, and the average paper's full score `n·x` is 1, so the values are easy to
read. The ranking is the same as `x`'s, apart from float32 rounding. A paper's full score is `(a + n·α) / n`.

**`pagerank_meta.bin`** holds: format version, n, m, the lookup's first and last raw ids, `follow_prob`,
tolerance, iteration cap, iterations run, the final `Δ`, `n·α`, `κ` (the median of the non-zero `a` values, used by
the reranker), how many papers have `a > 0`, and the largest `a`.

**Computing** runs in `double` and saves `float32`. Rerunning `compute-pagerank` first removes `pagerank_meta.bin`,
writes the scores under a temporary name and renames them, and writes the metadata last. Rebuilding the graph does
not touch the scores; rerun `compute-pagerank` afterwards.

**Lookup at search time** memory-maps `pagerank.bin`: constant time per paper, but up to one disk read per candidate
when cold. Candidates are read in id order. `MADV_RANDOM` is tested on the OptiPlex together with the index
(`lexical_opt.md` §8.1). If cold reads are too slow, one-byte scores (346 MB) could stay in RAM.

### 1.4 Parameters

Set in a new `[pagerank]` table in `project-config.toml`, which a profile can override, as with the build
parameters:

| Parameter | Value | Why |
|---|---|---|
| `follow-prob` | 0.5 | [Chen et al.](https://arxiv.org/abs/physics/0604130): researchers follow citation paths of about two papers. Not CiteRank, whose values were fitted together with its preference for recent papers. Chen et al.'s `d` and CiteRank's `α` are both 1 − our `follow_prob` |
| `tolerance` | `1e-10` | The average paper's score is 1/n ≈ 2.9e-9, so `1e-8` would be too loose. At 0.5, the remaining error is at most the last `Δ` |
| `max-iterations` | 50 | At 0.5, reaching `1e-10` takes at most 35 iterations, so needing 50 suggests a bug. At 0.85 it can take up to 146: raise the cap if comparing |
| `threads` | Configurable | Decided after timing |

### 1.5 Reranking (stage 2: starting points only)

Agreed starting points, designed in detail after stage 1:

$$S = \frac{R}{R_{max}} + w \cdot \frac{a}{a + \kappa}$$

- **`R`** is the BM25 score, and **`R_max`** the query's top BM25 score.
- **`a`** is the authority from `pagerank.bin`.
- **`κ`** is where the authority part reaches 0.5. It starts as the median of the non-zero `a` values, saved in
  `pagerank_meta.bin`.
- **`w`** is the largest possible boost, as a fraction of the top BM25 score. It starts at 0.2: authority can then
  make up a BM25 gap of at most 20% of the top score.
- **Both can be changed in the config.** RRF and BM25 alone are kept for comparison.

**Behavior:**
- **Candidates:** rerank BMW's top 1,000, or `k` if larger. BMW's speed at `k = 1000` on full-en is measured first.
- **Where it runs:** in C++, after BMW and separate from it, with the GIL released.
- **Ties:** broken by BM25 score, then id.
- **API:** a `rerank` switch, off by default until reranking is evaluated. The response gives the final, BM25 and
  authority scores.
- **No score file:** BM25-only searches work. A search with `rerank=true` returns an error.
- **A score file that does not match the lookup, or is damaged:** loading fails, so the server reports not ready
  (503), BM25 searches included.

**Evaluation** is deferred. Without it, `w` and `κ` stay untuned and reranking stays off by default.

### 1.6 Later

- **Age bias:** rescaled PageRank (compare each paper with papers of a similar age, using `publication_year`), or a
  CiteRank-style `v` that favors recent papers. A non-uniform `v` replaces the single α with `γ·v[p]`.
- **xpac:** add `is_xpac` to the ingest pipeline at the next snapshot. The current upstream snapshot has it,
  along with `is_retracted` and `is_paratext` (checked 2026-12-05). It would show whether xpac records inflate the
  papers they cite.
- **Duplicate records** of one paper (such as preprint and published versions) split its citations. Not handled.
- **Topic-sensitive PageRank, graph compression, a faster PageRank:** `algorithm_design.md` §3.7 and §3.9.

---

## 2. Files and commands

**Config** (`project-config.toml`): `[folders]` gains `graph = "graph"`, `graph-partial = "graph/partial"` and
`pagerank = "pagerank"`, and `Profile` gains `graph_dir`, `graph_partial_dir` and `pagerank_dir`. The `[pagerank]`
table is in §1.4.

**Commands**, each taking `--profile`:

| Command | What it does |
|---|---|
| `build-graph` | Extract and clean references (Python), build the CSC (C++), then run the graph verifier. Exits 1 if verification fails. Deletes `graph/partial/` on success |
| `verify-graph` | The graph checks (§3.1). Never raises for a broken graph; exits 1 on failure |
| `compute-pagerank` | Run PageRank on the finished graph, write the scores, then run the score verifier. Exits 1 on any failure |
| `verify-pagerank` | The score checks (§3.1), without the graph, so it also works on the server |

**Run the whole pipeline in one go** whenever the corpus or a profile's filter changes: `build-posting`, then
`build-graph`, then `compute-pagerank`. Each step verifies its own output, so a mismatch between them should be
rare; the quick id check at load (decision 3) is a last guard.

**Code:**
- **Python:** `python/src/startorch/graph/`, with `extract.py` (reading and cleaning), `build_graph.py` and
  `pagerank.py` (drivers), and `verify.py`.
- **C++:** `cpp/{include/startorch,src,tests}/graph/`, with `graph_types.h` (`node_t = uint32_t`,
  `degree_t = uint32_t`, `edge_t = uint64_t`), `graph_format.h` (magics, the metadata structs), `csc_builder`, `graph_reader`,
  `graph_verifier`, `pagerank` and `score_file`.
- **Raw ids stay in Python.** Python maps raw ids to mapped ids before anything reaches C++, and maps results back,
  as the tokenizer and `Searcher` already do. C++ never opens `doc_ids.bin`: it stores the lookup's first and last
  raw ids in the metadata only as numbers that Python passes in. The checks against the lookup (check 2 of each
  verifier, §3.1, and the quick check at load) run in Python, the same split as `verify-index`.
- **The 16-byte `FileHeader`** moves from `lexical/index_format.h` to a shared `utils/file_header.h`. The lexical
  code includes it from there. This is a move only; the index format does not change.
- **Threads:** C++ gains its first threaded code, so CMake links `Threads::Threads`.

---

## 3. Verification

### 3.1 The verifiers

Both report every check and never raise for broken files, like `verify-index`.

**`verify-graph`:**
1. All files are present, with valid headers, and sizes that match n and m in `graph_meta.bin`.
2. n and the first and last raw ids match `doc_ids.bin`.
3. `offsets[0] = 0`, offsets never decrease, and `offsets[n] = m`.
4. Every source id is below n, and is not the cited paper itself. Sources are strictly increasing within each
   paper's group, which also rules out duplicates.
5. Out-degrees recounted from `sources` match `out_degree.bin`, and add up to m.
6. The dangling, uncited and largest-degree counts in the metadata match a recount.

**`verify-pagerank`:**
1. The metadata is present, says the run converged, and has the right version. The score file's header and size
   match n.
2. n and the first and last raw ids match `doc_ids.bin`.
3. Every `a` is finite and not negative.
4. The total score is 1: `|Σa / n + n·α − 1|` is within float32 rounding (for example `1e-6`).

### 3.2 Tests

**C++, on small graphs built in the tests:**
- **Exact answers:** PageRank matches an exact dense solution, and an independent version (dangling mass left out,
  scores normalized at the end), on random graphs. The total score is 1 at every iteration.
- **Edge cases:** all papers dangling, no dangling papers, a cycle, a star, isolated papers, a graph with no edges,
  n = 1.
- **Determinism:** bit-for-bit identical scores with 1, 2 and 7 threads.
- **Failures:** reaching the iteration cap writes no scores; a broken contraction check is reported.
- **CSC builder:** matches a simple in-memory build on random pairs, including uneven and empty temporary files,
  and one paper cited by every other paper. A repeated pair fails. An n above 2³², passed in without building such
  a graph, is rejected before anything is written.
- **Verifiers:** a valid graph and score file pass. One copy per check is broken on disk, and only that check
  fails, by the expected count.

**Python, on an OpenAlex fixture:** a small corpus written as Parquet in a temporary folder, with references
covering every case in §1.1: outside the subset, missing from the corpus, duplicates, self-citations, null and empty
lists. Its lookup is written by the real tokenizer code.
- **Cleaning:** every report count is exact. A malformed id, a row count other than n, or an id not in the lookup
  fails.
- **End to end:** `build-graph` then `compute-pagerank` on the fixture match a pure numpy PageRank, and both
  verifiers pass.
- **Rebuilds:** an interrupted build leaves no `graph_meta.bin`; a rebuild leaves no leftover files.
- **Commands:** exit codes and output.

### 3.3 Real data

1. **math-en** (4.7M papers): built into `python/.tmp/`, reading `/data` without writing to it, under the memory
   caps and with the user's OK. It tests the whole pipeline and measures memory and speed. It does not test ranking
   quality, because about 43% of its references point outside the subset.
2. **full-en memory check:** peak memory on 24, then 100 corpus files, before any full run. Peak memory must not
   grow with the number of files.
3. **full-en:** run by the user into `/data`, each command in its own capped scope (decision 12), following a
   runbook written in phase 7.
4. **Sanity check:** the top papers by `a`, compared with in-degree and OpenAlex's `cited_by_count`. They will not
   match exactly, because `cited_by_count` also counts papers outside full-en.

---

## 4. Implementation plan

Claude implements each phase; the user reviews and commits it before the next one starts. **Every phase ends with**
`ctest` and `uv run pytest` green, the `.so` rebuilt, and a short summary.

| Phase | What | Main files | Tests |
|---|---|---|---|
| **1. Shared pieces and an OpenAlex fixture** | New folders and `[pagerank]` parameters in the config and `Profile`; move `FileHeader` to `utils/`; `graph_types.h`; the lookup variant that returns a mask; an OpenAlex fixture corpus with references | `project-config.toml`, `paths.py`, `doc_id_lookup.py`, `utils/file_header.h`, `index_format.h`, `python/tests/conftest.py` | Paths; the masked lookup; the lexical tests still pass unchanged |
| **2. Extraction (Python)** | Read `id` and `referenced_works` in batches of rows; map, clean and count; write the temporary files | `graph/extract.py` | Every cleaning case and failure on the fixture; memory stays flat on a larger synthetic input |
| **3. CSC build (C++)** | Sort each temporary file; write `offsets`, `sources`, `out_degree` and the metadata last; remove stale files first | `graph_format.h`, `csc_builder.h/.cpp`, `bindings.cpp`, `startorch_cpp.pyi` | Against an in-memory build; uneven and empty files; a repeated pair fails |
| **4. Graph reader, verifier, commands** | `graph_reader`; `verify_graph`; `build-graph` and `verify-graph` | `graph_reader.*`, `graph_verifier.*`, `graph/build_graph.py`, `graph/verify.py`, `cli.py` | One broken copy per check; end to end on the fixture; exit codes |
| **5. PageRank (C++)** | The power method with threads, the run checks and the CSV log | `pagerank.h/.cpp`, `bindings.cpp` | Exact answers, edge cases, determinism, failures (§3.2) |
| **6. Score file and commands** | Write `pagerank.bin` and its metadata, including `κ`; `verify_pagerank`; `compute-pagerank` and `verify-pagerank` | `score_file.*`, `graph/pagerank.py`, `graph/verify.py`, `cli.py` | Against numpy on the fixture; one broken copy per check; exit codes |
| **7. Real data and hand-over** | math-en run and measurements (§3.3); the full-en memory check; the runbook; docs (`algorithm_design.md`, README, `CLAUDE.md`). The user runs full-en; then the sanity check | this document | Results recorded here |

**Then stage 2,** reranking: its own design pass (§1.5), then a plan.

**Baseline before phase 1:** `ctest` 261/261, `uv run pytest` 179 passed (2026-12-05, branch `pagerank`).

**Progress.**
- **Phase 1: implemented 2026-12-05, awaiting review.** `ctest` 266/266 (5 new), `uv run pytest` 201 passed (22 new).
  - **Config:** `[folders]` gains `graph`, `graph-partial` and `pagerank`; a new `[pagerank]` table holds
    `follow-prob` 0.5, `tolerance` 1e-10, `max-iterations` 50 and `threads` 8 (a placeholder until timed). `Profile`
    gains `graph_dir`, `graph_partial_dir`, `pagerank_dir` and `pagerank_params`, where a profile's own keys
    override the defaults.
  - **Lookup:** `find_raw_ids` and `DocIdLookup.find_mapped_ids` return `(mapped, found)`, with -1 where an id is
    not in the lookup. `map_raw_ids` now uses it and still raises `KeyError`, so there is one search.
  - **C++:** `FileHeader` moved to `utils/file_header.h` (namespace `file_format`); `index_format::FileHeader` is now
    an alias for it, so the lexical code and its files are unchanged. `graph/graph_types.h` defines `node_t`,
    `degree_t`, `edge_t` and `MAX_NODE_COUNT` (2³²). `graph_types_tests` pins the header's layout and the types.
  - **OpenAlex fixture** (`conftest.py`): 30 works in three Parquet files in nested folders, materialized like a
    real subset, with one raw id above 2³². Every reference case in §1.1 is named in `cases`. Its index and lookup
    are built by `PostingBuilder`, so OpenAlex text extraction now has a test too. `write_openalex` lets later tests
    write their own corpora, for example with malformed ids. `test_openalex_fixture.py` checks that each case has
    the shape its name promises.
  - Committed as `2bb1092`.
- **Phase 2: implemented 2026-12-05, awaiting review.** `uv run pytest` 245 passed (44 new), `ctest` 266/266 (no
  C++ change).
  - **`graph/extract.py`:** `extract_references(profile)` reads `id` and `referenced_works` file by file through
    DuckDB (4 threads, 2 GB limit), in batches of `batch_rows` works (100,000 by default), with the profile's filter
    for an unmaterialized profile such as full-en. `profile_parquet_files` picks the same works as the tokenizer's
    `profile_source`.
  - **Order of the counts:** each reference is counted once, as the first that applies: outside, duplicate,
    self-citation, kept. So a self-citation listed twice counts once as a duplicate and once as a self-citation.
  - **Failures:** a malformed or null id (in `id` or inside `referenced_works`), a work not in the lookup, a work
    read twice (in one file or across files), or a lookup paper never read. The lookup size is checked against
    `MAX_NODE_COUNT` (2³²) before anything is written.
  - **Bucket files** `bucket_NNNN.bin` in `graph/partial/`: `(cited, citing)` `uint32` pairs, every file created even
    if empty. Stale bucket files are removed first, other files are left alone, and a failed run removes the files
    it wrote. The result (`Extraction`) holds n, the lookup's end raw ids, the bucket width, files and pair counts,
    and the `ReferenceCounts` for the report.
  - **Memory:** one batch's arrays at a time, plus one byte per paper to catch a work read twice (346 MB on
    full-en). The test measures growth with `tracemalloc` from 6,000 to 24,000 works, both as many files and as one
    large file; a ratio of peaks could not catch a leak, because one batch's working arrays are about 20 times its
    edges.
  - **Tests** (`test_graph_extract.py`) compare edges and every count with a plain-Python cleaner written from
    §1.1, and check that the batch size (1, 7 or 100,000 rows) does not change the result. Eight deliberate bugs,
    one at a time (no deduplication, self-citations kept, outside not counted, every file's edges kept, no repeat
    check, wrong bucket, no clean-up, a whole file read at once), each made at least one test fail.
  - `CorpusPaths.works_dir` added, so extraction and `works_glob` name the corpus folder once.
  - **math-en smoke run** (2026-12-05, in a 4 GB capped scope, output in `python/.tmp/pagerank/math-en/`, nothing
    written under `/data`): 11.9 s; peak RSS 0.75 GiB, cgroup peak 1.24 GiB.

    | Count | math-en |
    |---|---|
    | Papers (n) | 3,794,495 |
    | With references | 1,893,279 (49.9%) |
    | With kept edges | 1,705,012 |
    | Dangling | 2,089,483 (55.1%), of which 188,267 only after cleaning |
    | References | 37,298,596 |
    | Outside math-en | 17,656,662 (47.3%) |
    | Duplicates | 0 |
    | Self-citations | 16,682 (0.04%) |
    | Kept edges | 19,625,252 |

    256 buckets of 14,823 ids: largest 233,135 pairs (1.8 MiB), 11 empty, 150 MiB in all. The empty buckets all
    cover raw ids W6931… to W7100…, the W6…/W7… range that is mostly xpac: no paper there is cited from math-en.
    That range is 870,095 papers (23% of math-en). No malformed or null id.
    Largest in-degree 13,111; 2,396,519 papers never cited. A separate check (`python/.tmp/pagerank/check_extract.py`)
    read the bucket files back (ranges, no repeated pair, no self-citation) and recomputed every count with plain
    DuckDB SQL, sharing no code with the extractor: all eight counts match.

---

## 5. Risks and unknowns

- **Speed is unmeasured:** extraction (the tokenizer took 34 minutes to read the same corpus), the CSC build, and
  each PageRank iteration. Phase 7 measures them on math-en and then full-en.
- **Uneven temporary files:** the largest one sets the CSC build's memory. Measured in phase 7; the fix is more
  files.
- **The 16 GB cap during PageRank:** after the 5.5 GB of score arrays, about 10 GB remain for the 15.4 GB graph, so
  some of it may be re-read from disk every iteration. Measured in phase 7. If it is too slow, the cap can be raised
  (the workstation has 30 GB).
- **Disk during the build:** about 22.5 GB of temporary files plus the 15.4 GB graph. `/data` had 415 GB free on
  2026-12-05.
- **Lost citations:** citations from papers outside full-en, about 5% of citations within the corpus (estimate),
  do not count. This is the price of decision 1.
- **xpac records citing other papers** may inflate them, and are not checked (decision 13).
- **The id check is not complete:** it misses a change that keeps n and the first and last raw ids the same. Running
  the whole pipeline in one go (§2) avoids this; a full checksum is noted for later (`algorithm_design.md` §3.10).
