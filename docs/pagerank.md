# PageRank Design

Global PageRank over the full-en citation graph: a one-time offline computation that gives every full-en paper an
authority score, later combined with BM25 when reranking search results.

**Status:** design complete; implementation in progress (§4). Drafted by the user, reviewed and completed together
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
| 14 | **Each command first resets everything it and later steps produce** (decided 2026-12-05): `build-graph` clears the graph, its temporary files and the scores; `compute-pagerank` clears the scores. Metadata goes first. The reset is the first step of each command, not a command of its own (§1.1, "Rebuilding"). The lexical build gets the same later, separately. |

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

**Rebuilding (decision 14).** Each command starts with a reset, before it reads anything, that clears every file
it and the later steps produce:

| Reset | Clears, in this order |
|---|---|
| `reset_graph` (the first step of `build-graph`) | `graph_meta.bin`, then `pagerank_meta.bin`, then every other graph and score file, then the bucket files in `graph/partial/` |
| `reset_pagerank` (the first step of `compute-pagerank`) | `pagerank_meta.bin`, then every other score file |

- **Metadata first,** so a reset or build that stops at any point never leaves a graph or scores that look
  finished.
- **The scores go with the graph:** they are computed from it, and the quick id check (decision 3) cannot tell
  when the graph changed but the lookup did not, for example after a change to the cleaning rules. After
  `build-graph`, there are no scores until `compute-pagerank` runs. The server runs on copies, so this costs
  nothing there.
- **Files are removed by name, never as a whole folder,** so a wrong path in the config cannot delete anything
  else. Other files in the folders are left alone, and the reset logs them.
- **No resume within a build:** an interrupted build starts again.
- **`build_csc` (C++) still removes the graph files itself** before it writes, so it is safe when called alone,
  as the tests do.
- After the graph passes verification, the bucket files are deleted.

The resets live in `graph/reset.py`. They are not commands of their own; one can be added in a few lines if
needed.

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
the reranker), how many papers have `a > 0`, and the largest `a`. Magics `STPR` (scores) and `STPM` (metadata),
score format version 1; the record is 13 eight-byte fields (104 bytes). **`κ` is the lower median,** the value of
rank ⌊(c − 1)/2⌋ among the c non-zero values, so it is always one of the scores; it is 0 when no paper is cited.

**Computing** runs in `double` and saves `float32`. `compute-pagerank` first runs `reset_pagerank` (§1.1,
"Rebuilding"), writes the scores under a temporary name and renames them, and writes the metadata last.
`iterations.csv` is cleared by the next run's reset, so a failed run's log stays until then. Rebuilding the graph
clears the scores; run `compute-pagerank` afterwards.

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
| `build-graph` | Reset the graph and the scores (§1.1), extract and clean references (Python), build the CSC (C++), then run the graph verifier. Exits 1 if verification fails. Deletes the bucket files on success |
| `verify-graph` | The graph checks (§3.1). Never raises for a broken graph; exits 1 on failure |
| `compute-pagerank` | Reset the scores, run PageRank on the finished graph, write the scores, then run the score verifier. Exits 1 on any failure |
| `verify-pagerank` | The score checks (§3.1), without the graph, so it also works on the server |

**Run the whole pipeline in one go** whenever the corpus or a profile's filter changes: `build-posting`, then
`build-graph`, then `compute-pagerank`. Each step verifies its own output, so a mismatch between them should be
rare; the quick id check at load (decision 3) is a last guard.

**Code:**
- **Python:** `python/src/startorch/graph/`, with `extract.py` (reading and cleaning), `reset.py` (the resets),
  `build_graph.py` and `pagerank.py` (drivers), and `verify.py`.
- **C++:** `cpp/{include/startorch,src,tests}/graph/`, with `graph_types.h` (`node_t = uint32_t`,
  `degree_t = uint32_t`, `edge_t = uint64_t`), `graph_format.h` (magics, the metadata structs), `csc_builder`, `graph_reader`,
  `graph_verifier`, `pagerank`, `score_format`, `score_file` and `score_verifier`.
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
5. The metadata's count of `a > 0`, largest `a` and `κ` match a recount (added in phase 6, like the graph's
   check 6).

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
- **Rebuilds:** an interrupted build leaves no `graph_meta.bin`; a rebuild leaves no leftover files; `build-graph`
  leaves no scores behind; each reset removes only its own files, by name.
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

**Results so far (phase 7, 2026-12-30):**

- **math-en,** the whole pipeline in one go (`python/.tmp/pagerank/phase7_math_en.py`, each step in its own 4 GB
  scope, folders in `python/.tmp/pagerank/math-en/phase7/`): `build-graph` valid in 13.7 s (extraction 12.5, CSC
  1.1, verification 0.1), peak RSS 0.72 GiB, scope peak 1.16 GiB; `compute-pagerank` valid in 0.4 s, peak RSS
  0.30 GiB. Files byte-identical to phases 4 and 6.
- **math-en sanity check** (`python/.tmp/pagerank/sanity_check.py`): the top 15 by `a` are classic mathematics
  references (Kato's *Perturbation Theory for Linear Operators*, Stein's *Singular Integrals*, *Handbook of
  Mathematical Functions*, Billingsley's *Convergence of Probability Measures*, Tibshirani's lasso paper), all
  within the 42 most-cited in math-en; none is a W6…/W7… record. The top 1,000 by `a` and by in-degree share 677
  papers; log `a` and log in-degree correlate at 0.86.
- **full-en memory check** (`python/.tmp/pagerank/fullen_memory_check.py`, the real extractor with the full-en
  lookup over 24, then 100, files spread through the 2,446, each in an 8 GB scope; with the user's OK):

  | | 24 files | 100 files |
  |---|---|---|
  | Peak RSS (with the 2.8 GiB lookup mapped) | 3.97 GiB | 3.99 GiB |
  | Seconds per file | 0.81 | 0.66 |
  | References outside full-en | 6.1% | 6.2% |
  | Duplicates | 0 | 0 |
  | Projected: extraction | 33 min | 27 min |
  | Projected: m | 2.68B | 2.54B |
  | Projected: bucket files | 19.9 GiB | 18.9 GiB |
  | Projected: largest bucket | 0.41 GiB | 0.46 GiB |

  **Peak memory does not grow with the number of files:** it passes. The largest bucket is far under the 2 GiB
  limit, so the CSC build should need about 3 GB (one bucket and its sort keys, plus n out-degrees, 1.4 GB).
  Projected graph: `sources.bin` 10.2 to 10.7 GB, 14.3 to 14.8 GB in all.

### 3.4 Runbook: full-en

The user runs every step; each writes only under `/data/scholar_rank/posting/full-en/graph/` and `.../pagerank/`,
which do not exist yet, so nothing is overwritten. The lexical index is only read. Commands run from `python/`.
Times are estimates from §3.3.

**0. Before starting.**
- Branch `pagerank` with every phase committed, `cmake --build build` run from `cpp/`, and `ctest` and
  `uv run pytest` green.
- `uv run startorch verify-index --profile full-en` passes: the graph maps through that index's lookup.
- `df -h /data`: at least 40 GB free (416 GB on 2026-12-30). `free -g`: at least 18 GB available, for the 16 GB
  scope in step 2. Close other heavy jobs; VS Code can stay open.
- Logs go in `.tmp/pagerank/full-en/`. Each command runs through `.tmp/pagerank/capped.sh <limit> <log> <command>`,
  which runs it in its own memory-capped scope, saves its output to the log, and ends with its exit code and the
  scope's peak memory. The peak includes page cache, so one near the limit is normal. An OOM kill stops the
  whole scope: exit 137 or 143 ("Killed" or "Terminated"), with no peak line. (A wrapper script, because
  `systemd-run` substitutes `$` variables in an inline `bash -c` command.)

  ```bash
  L=.tmp/pagerank/full-en      # set it again in any new shell
  ```

**1. `build-graph`** (about 35 to 40 minutes: extraction 27 to 33, CSC a few, verification about a minute). Cap
8 GB (decision 12).

```bash
bash .tmp/pagerank/capped.sh 8G $L/build_graph.log uv run startorch build-graph --profile full-en
```

Expect "The graph is valid." and exit 0. In the output: m about 2.5 to 2.7 billion, about 6% of references
outside full-en, a bucket line whose largest file is about 0.4 to 0.5 GiB, and `graph/partial/` removed.
- **Exit 1** (verification failed): the bucket files stay in `graph/partial/` for debugging. Send the log.
- **An exception** (a malformed id, a work not in the lookup, a bucket over 2 GiB): nothing usable is left; the
  message says what to fix. Send the log.
- **Killed or Terminated (137 or 143):** rerun with `12G` and note it.

**2. `compute-pagerank`** (estimated a few minutes to about 15: at most 35 iterations, each logged with its time).
Cap 16 GB (decision 12).

```bash
bash .tmp/pagerank/capped.sh 16G $L/compute_pagerank.log uv run startorch compute-pagerank --profile full-en
```

Expect "PageRank converged in N iterations" with N at most 35, then "The scores are valid." and exit 0. The
run's "peak memory" line counts the graph's mapped pages too. Each iteration's row is in
`pagerank/iterations.csv`; a ratio near 0.5 throughout is right.
- **"did not converge"** or a failed run check: nothing but `iterations.csv` is written. Send the log and the CSV.
- **Slow iterations** (well over a minute each): the 16 GB cap leaves about 10 GB for the 14.5 GB graph, so part of
  `sources.bin` is re-read from disk every iteration. Rerunning with `24G` shows whether that is the cause.

**3. Thread timing** (optional, about 5 minutes; only speed differs, never the scores):

```bash
bash .tmp/pagerank/capped.sh 16G $L/threads.log uv run python .tmp/pagerank/thread_timing.py full-en 4 8 12 16
```

Sets `threads` in `[pagerank]` (now 8, a placeholder).

**4. Sanity check** (a few minutes, mostly a scan of the corpus for `cited_by_count`):

```bash
bash .tmp/pagerank/capped.sh 8G $L/sanity.log uv run python .tmp/pagerank/sanity_check.py full-en --top 50
```

The top papers should be heavily cited, well-known works, most of them high in the in-degree ranking, and few
W6…/W7… records. The table is saved as `.tmp/pagerank/full-en/top.csv`.

**5. Hand back** the logs in `$L`, plus `graph/graph_meta.txt`, `pagerank/pagerank_meta.txt` and
`pagerank/iterations.csv`. Claude records the numbers in §3.3 and §5, sets `threads` with the user, and updates
the README and `algorithm_design.md`. Then stage 2 (reranking, §1.5) gets its design pass.

**Later, after copying to a server:** `verify-graph` (if the graph was copied) and `verify-pagerank` there. The
server needs only `pagerank/` and the index; the graph stays on the workstation.

---

## 4. Implementation plan

Claude implements each phase; the user reviews and commits it before the next one starts. **Every phase ends with**
`ctest` and `uv run pytest` green, the `.so` rebuilt, and a short summary.

| Phase | What | Main files | Tests |
|---|---|---|---|
| **1. Shared pieces and an OpenAlex fixture** | New folders and `[pagerank]` parameters in the config and `Profile`; move `FileHeader` to `utils/`; `graph_types.h`; the lookup variant that returns a mask; an OpenAlex fixture corpus with references | `project-config.toml`, `paths.py`, `doc_id_lookup.py`, `utils/file_header.h`, `index_format.h`, `python/tests/conftest.py` | Paths; the masked lookup; the lexical tests still pass unchanged |
| **2. Extraction (Python)** | Read `id` and `referenced_works` in batches of rows; map, clean and count; write the temporary files | `graph/extract.py` | Every cleaning case and failure on the fixture; memory stays flat on a larger synthetic input |
| **3. CSC build (C++)** | Sort each temporary file; write `offsets`, `sources`, `out_degree` and the metadata last; remove stale files first | `graph_format.h`, `csc_builder.h/.cpp`, `bindings.cpp`, `startorch_cpp.pyi` | Against an in-memory build; uneven and empty files; a repeated pair fails |
| **4. Graph reader, verifier, commands** | `graph_reader`; `verify_graph`; both resets; `build-graph` and `verify-graph` | `graph_reader.*`, `graph_verifier.*`, `graph/reset.py`, `graph/build_graph.py`, `graph/verify.py`, `cli.py` | One broken copy per check; each reset clears exactly its files, metadata first; end to end on the fixture; exit codes |
| **5. PageRank (C++)** | The power method with threads, the run checks and the CSV log | `pagerank.h/.cpp`, `bindings.cpp` | Exact answers, edge cases, determinism, failures (§3.2) |
| **6. Score file and commands** | Write `pagerank.bin` and its metadata, including `κ`; `verify_pagerank`; `compute-pagerank` (starting with `reset_pagerank`) and `verify-pagerank` | `score_file.*`, `graph/pagerank.py`, `graph/verify.py`, `cli.py` | Against numpy on the fixture; one broken copy per check; exit codes |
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
  - Committed by the user.
- **Phase 3: implemented 2026-12-05, awaiting review.** `ctest` 289/289 (23 new), `uv run pytest` 253 passed (8 new);
  the new C++ tests are clean under ASan and UBSan.
  - **`graph/graph_format.h`** (with a small `graph_format.cpp` for the metadata's write and read): format version
    1, the file names, magics `STGO`/`STGS`/`STGD`/`STGM`, `ExtractionCounts` (the same fields as Python's
    `ReferenceCounts`) and `GraphMetadata`. `graph_meta.bin` is a `FileHeader` plus one 112-byte record, all 8-byte
    fields: n, m, the lookup's first and last raw ids, the extraction counts, and the build's own counts (dangling,
    uncited, largest in- and out-degree). It is written under a temporary name and renamed. `graph_meta.txt` adds
    papers with edges and the number that became dangling.
  - **`graph/csc_builder.h/.cpp`,** `build_csc(input, out_dir)`. Python passes the bucket files in id order, the
    bucket width, n, the two raw ids and the counts.
    1. `validate_csc_input` checks everything before anything is deleted: n is 1 to 2³² (the limit is
       inclusive); the files cover [0, n); every file exists, holds whole pairs and is at most `max_bucket_bytes`
       (2 GiB by default; the message says to use more buckets); the raw ids are in order; and the counts agree
       (papers = n, edges = pairs in the files, outside + duplicates + self-citations + edges = references).
       A bad input raises `std::invalid_argument` (`ValueError` in Python) and leaves the old graph as it was.
    2. Removes `graph_meta.bin` first, then the other graph files. Other files and the bucket files stay.
    3. For each bucket: read it, rotate each pair into a 64-bit `(cited << 32) | citing` key and sort. Fail on a
       pair outside the bucket's range, a citing id ≥ n, a self-citation or a repeated pair: each means a bug in
       extraction. Write offsets and sources. Out-degrees are counted in memory (n × 4 bytes) and written at the
       end. The out-degree overflow check cannot fire while repeats are rejected and n ≤ 2³²; it stays as a guard
       and has no test.
    4. Fails if extraction's `papers_with_edges` differs from the graph's non-dangling count. Then writes the
       metadata.

    A failed build removes the graph files it wrote and leaves the bucket files.
  - **Bindings:** `startorch_cpp.build_csc` takes the counts as keyword arguments named like `ReferenceCounts`'s
    fields, so the driver can pass `**asdict(counts)`, and releases the GIL. `read_graph_metadata`,
    `GraphMetadata`, and a `graph_format` submodule (file names, `VERSION`, `MAX_NODE_COUNT`,
    `DEFAULT_MAX_BUCKET_BYTES`). `extract.MAX_NODE_COUNT` now comes from C++, so there is one source.
  - **Tests.** In C++ (`csc_builder_tests`): against an in-memory build on 60 random graphs (n from 2 to 301,
    widths from 1 to above n, no edges to dense); one paper cited by all; no edges; n = 1; a cycle; each bad bucket
    and bad input; the inclusive node limit; a rebuild; the metadata round trip and its rejections. In Python
    (`test_graph_csc.py`): the OpenAlex fixture, extracted then built, matches numpy; the metadata matches the
    extraction and the lookup; each named case has the expected degrees; the exceptions map to `ValueError` and
    `RuntimeError`. Fourteen deliberate bugs, one at a time, were each caught (scratchpad only, not kept).
  - **math-en** (from phase 2's bucket files, 4 GB capped scope, written to `python/.tmp/pagerank/math-en/graph/`):
    the build took 1.1 s, with a peak RSS of 0.25 GiB. `python/.tmp/pagerank/smoke_csc.py` rebuilt the CSC with numpy:
    offsets, sources, out-degrees and the counts all match. Dangling 2,089,483, uncited 2,396,519, largest in-degree
    13,111 (both also match phase 2's SQL check), largest out-degree 1,036. Files: `sources.bin` 78.5 MB,
    `offsets.bin` 30.4 MB, `out_degree.bin` 15.2 MB. At full-en's estimated 2.8B edges (143 times math-en), the
    build should take a few minutes.
  - **Raised in review (2026-12-05), decision 14:** each command first resets everything it and later steps
    produce. `reset_graph` and `reset_pagerank` come in phase 4. `build_csc` keeps its own removal.
  - Committed by the user as `698e9a7`.
- **Phase 4: implemented 2026-12-29, awaiting review.** `ctest` 312/312 (23 new), `uv run pytest` 274 passed
  (21 new). **Correction (phase 5):** the ASan/UBSan run reported here was not instrumented; the scratch build had
  lost its sanitizer flags. A real run in phase 5 found a use-after-free in one test,
  `GraphVerifierTest.KeepsOnlyTheFirstExamples`, which held a reference into a temporary report. The test was
  fixed (the verifier itself was correct), and all graph tests are now clean under ASan and UBSan.
  - **`graph/graph_reader.h/.cpp`:** `GraphReader(dir)` reads `graph_meta.bin` (n must be 1 to 2³²) and maps the
    three arrays. It checks each file's magic, version, element size, reserved field and element count against n
    and m, and does not scan the data. PageRank will use it in phase 5.
  - **`graph/graph_verifier.h/.cpp`:** `verify_graph(dir)` runs the five C++ checks of §3.1: files, offsets,
    sources, out-degrees, and report (the metadata's counts against a recount, and extraction's counts adding up).
    The checks after offsets read each paper's range, so **they run only if the offsets pass.** Otherwise one bad
    offset would show up as failures in every later check.
  - **`graph/verify.py`:** `verify_graph_profile(p)` adds the lookup check as check 2: the lookup must open and
    have the graph's n and first and last raw ids. The summary prints like `verify-index`'s.
  - **`graph/reset.py`:** `reset_graph` and `reset_pagerank` (decision 14). Each removes its files by name, each
    with its `.tmp` name, metadata first; it removes the partial folder only if that leaves it empty, and logs
    other files without removing them. The PageRank file names are in a new C++ header,
    `graph/score_format.h` (names only; phase 6 adds the layout), bound as `startorch_cpp.score_format`.
  - **`graph/build_graph.py`:** `build_graph(p)` rejects a non-OpenAlex profile before any reset. Then it runs
    the reset, extraction (logging bucket sizes: count, total, largest, smallest, mean, empty), `build_csc`
    and verification. The bucket files are deleted only if the graph is valid. A failed verification is returned,
    not raised.
  - **CLI:** `build-graph --profile` prints the counts and the verification, and `verify-graph --profile` prints
    the verification. Both take only OpenAlex profiles and exit 1 if the graph is invalid.
  - **Two moves, neither changing behavior**, so graph code does not import lexical code. `VerifyCheck` moved
    from `lexical/index_verifier.h` to `utils/verify_check.h`, with a `record_failure` helper. Python's `Check`
    and the summary's per-check lines moved to `utils/checks.py`. The lexical verifier's tests pass unchanged.
  - **Tests.** In C++: `graph_reader_tests` (10: the arrays, no edges, each load failure) and `graph_verifier_tests`
    (13: one copy per check broken on disk, with only that check failing by the expected count). An
    out-of-range or self-cited source also changes out-degrees, so those two tests check only the sources count.
    The builder's helpers moved to `tests/graph/test_graph_builder.h`, which all three test files share. In
    Python, `test_build_graph.py` covers both resets (what they remove, metadata first, other files kept); the
    driver (valid graph, buckets removed, scores cleared, rebuild leaves nothing behind, interruption leaves no
    `graph_meta.bin`, an invalid graph keeps its buckets, MS MARCO rejected before any reset); the lookup check
    (size, end ids, unreadable); the summaries; and the exit codes. Seventeen deliberate bugs in the reader and
    verifier, one at a time: 16 caught at first, and a test for the metadata's `dangling` field closed the gap.
  - **math-en** (`python/.tmp/pagerank/smoke_build_graph.py`, 4 GB capped scope, folders redirected to
    `python/.tmp/pagerank/math-en/pipeline/`, nothing written under `/data`): valid in 13.1 s (extraction 11.9,
    CSC 1.1, verification 0.1), peak RSS 0.79 GiB, cgroup peak 1.27 GiB, bucket files removed. The files are
    byte-identical to phase 3's math-en graph.
  - Committed by the user.
- **Phase 5: implemented 2026-12-29, awaiting review.** `ctest` 330/330 (18 new), `uv run pytest` 280 passed
  (6 new); the PageRank tests are clean under ASan, UBSan and TSan (every C++ test target under ASan/UBSan).
  - **`graph/pagerank.h/.cpp`,** `compute_pagerank(graph, params, csv_path)` on a `GraphReader`, as in §1.2.
    `PageRankParams`: `follow_prob` 0.5, `tolerance` 1e-10, `max_iterations` 50, `threads` 8, `chunks` 4096
    (capped at n), checked by `validate()`. The result holds `s`, α, the iterations, the final Δ, one
    `IterationStats` per iteration (the CSV's columns) and the time.
  - **Threads:** a plain `std::thread` pool; threads take the next chunk from an atomic counter. Pass 2's chunk
    bounds are found once by binary search on `offsets[p] + p`. Partial sums are added in chunk order.
  - **Before iterating** it checks what it indexes with: offsets run from 0 to m without decreasing, and every
    source is below n. A corrupt graph fails with "Run verify-graph, then rebuild it" instead of reading out of
    bounds.
  - **Run checks** (§1.2): total score within `MASS_TOLERANCE` (1e-9), contraction (Δ at most
    `d·previous·(1 + 1e-9) + 1e-14` while the previous Δ is above `CONTRACTION_FLOOR`, 1e-12), finite and
    non-negative scores, and the cap. Each iteration's CSV row is written and flushed *before* its checks, so a
    failed run's log includes the failing iteration. The CSV prints shortest round-trip numbers; `ratio` is empty
    on iteration 1.
  - **Bindings:** `compute_pagerank(graph_dir, *, follow_prob, tolerance, max_iterations, threads, chunks,
    csv_path=None)` releases the GIL. `PageRankResult.s` is a read-only numpy view on the result, with no copy;
    it stays valid after the result object is gone. `IterationStats` and `ITERATIONS_CSV_HEADER` are bound too.
    Phase 6's score writer calls this.
  - **Tests.** In C++ (`pagerank_tests`): against an exact solution (Gaussian elimination in `long double`) and an
    independent method (dangling papers dropped, then normalized) at `d` = 0.5, 0.15 and 0.85; every iteration's
    Δ, α, δ and largest score against a plain power iteration on `x`; total 1 and contraction on every iteration;
    at most 35 iterations at the defaults; all papers dangling, a cycle, a star, one paper; the same bits for 1, 2
    and 7 threads (on a graph checked to round differently under other chunk counts) and the same answer for 1 to
    4,096 chunks; the cap (the CSV keeps its rows); corrupt sources and offsets; bad parameters; and both check
    functions. In Python (`test_pagerank.py`): against `np.linalg.solve` at 0.5 and 0.85 (to 1e-13); the OpenAlex
    fixture's named cases (the hub ranks first, an uncited work has `s` = 0, the id above 2³² is scored); the
    view outliving its result; thread counts; the history and CSV; errors.
  - **Deliberate bugs:** 15 in `pagerank.cpp`, one at a time. 12 were caught at first. Two new tests closed the
    gaps: the per-iteration comparison (a Δ that ignored α) and the order-sensitivity check (chunks that followed
    the thread count). The last one, wrong pass-2 bounds, cannot be caught by results: any bounds that tile the
    papers give the same answer, so only the balance between threads changes. The math-en scaling below shows
    the balance works.
  - **math-en** (`python/.tmp/pagerank/smoke_pagerank.py` on phase 4's graph, 4 GB capped scope, output in
    `python/.tmp/pagerank/math-en/pagerank/`): 23 iterations to Δ = 8.9e-11, peak RSS 0.40 GiB, total score
    1 + 2e-15, `n·α` = 0.739, 2,396,519 papers at `s` = 0 (the uncited count), largest `n·x` 737.5.

    | Threads | 1 | 2 | 4 | 6 | 8 | 12 |
    |---|---|---|---|---|---|---|
    | Seconds (23 iterations) | 1.34 | 0.81 | 0.48 | 0.38 | 0.34 | 0.29 |
    | Median edges per second | 3.5e8 | 5.8e8 | 9.8e8 | 1.2e9 | 1.4e9 | 1.6e9 |

    Identical bits at every thread count. Pass 2 is about 85% of the time. A separate numpy power iteration
    (`python/.tmp/pagerank/check_pagerank.py`, run to Δ ≤ 1e-13) differs by 8.5e-11 in L1, within the
    `Δ·d/(1−d)` = 8.9e-11 bound; the top 1,000 are identical. math-en's `s` and `c` are 30 MB each, about the
    size of the CPU's cache; full-en's are 2.77 GB, so its edges per second will be lower; phase 7 measures it. `threads` stays 8
    until then.
  - Committed by the user.
- **Phase 6: implemented 2026-12-30, awaiting review.** `ctest` 350/350 (20 new), `uv run pytest` 297 passed
  (17 new); the graph and score tests are clean under ASan and UBSan (instrumentation confirmed: the scratch build
  had been cleared again, and was rebuilt with its flags before this run).
  - **C++, `graph/score_format.h/.cpp`:** format version 1, magics `STPR`/`STPM`, the 104-byte `PageRankMetadata`,
    `write_pagerank_metadata` (text, then binary under a temporary name, renamed) and `read_pagerank_metadata`.
    `metadata_problem` says why a record is not a finished, converged run: n outside 1 to 2³², iterations not in
    1 to the cap, final change above the tolerance, or `n·α` outside `1 − follow_prob` to 1.
  - **`graph/score_file.h/.cpp`:**
    - `summarize_scores` counts `a > 0`, finds the largest `a`, the total and `κ` in two passes with constant
      memory. Positive floats sort like their bit patterns, so `κ` comes from two 65,536-bucket histograms (high
      then low 16 bits) instead of a sorted copy (about 1 GB on full-en). NaN, infinite and negative values are
      left out.
    - `write_scores` checks the result fits the graph and converged, removes `pagerank_meta.bin` first, writes
      `pagerank.bin` (`float32(n·s)`) under a temporary name, then the metadata last. Memory: n floats beyond `s`.
    - `compute_scores(graph_dir, out_dir, params)` runs PageRank with the log in `iterations.csv`, then saves. A
      failed run raises before anything but the log is written.
    - `ScoreReader` reads and checks the metadata (`metadata_problem`), then maps `pagerank.bin` and checks its
      header and exact size. Stage 2 will use it.
  - **`graph/score_verifier.h/.cpp`,** `verify_pagerank(dir)`: files, values, total (`TOTAL_TOLERANCE` 1e-6, over
    the finite values), and report (nonzero, largest `a`, `κ` against a recount; one more than §3.1 listed, now
    added there as check 5). Two passes; never raises.
  - **Bindings:** `compute_scores`, `read_pagerank_metadata`, `PageRankMetadata`, `verify_pagerank`,
    `ScoreVerifyReport`, `score_format.VERSION`; the stub matches.
  - **Python:** `graph/pagerank.py`, `compute_pagerank_profile(p, chunks=None)`: rejects a non-OpenAlex profile
    before the reset; runs `reset_pagerank`; reads `graph_meta.bin` (missing: "Run build-graph") and runs the
    lookup check on it, raising before any work if the graph is from another lookup; passes the profile's
    `pagerank_params`; verifies. Scores that fail verification are kept and reported, as `build-graph` keeps an
    invalid graph. `graph/verify.py` gains `verify_pagerank_profile` (the lookup check as check 2, with messages
    naming the scores and "Run build-graph, then compute-pagerank"). `compute-pagerank` and `verify-pagerank` in
    the CLI, both exiting 1 on failure; both drivers exported. The numpy PageRank solver moved into a `conftest`
    fixture, `numpy_pagerank`, shared by both PageRank test files.
  - **Tests.** C++ (`score_file_tests`, 20): `summarize_scores` against a sorted copy on spread, repeated and
    low-bit-only values, the lower median, no positive values, bad values; the metadata round trip, rejections and
    every `metadata_problem` edge; saved scores equal `float32(n·s)` and the metadata matches the run; every file
    written; no edges gives zeros and `κ` 0; a failed run writes no scores; mismatched or unconverged results are
    rejected; an interrupted write leaves no metadata; the reader rejects each broken file; and one broken copy per
    verifier check. Python (`test_compute_pagerank.py`, 16): the saved scores against an exact numpy solve, `n·α`,
    `κ`, nonzero and largest `a`; the metadata against the lookup and settings; the reset first; a run that does not
    converge leaves only its log; bad parameters; no graph; a graph from another lookup; MS MARCO rejected before
    the reset; `build-graph` clears computed scores; the lookup check; unloadable and broken scores; the settings
    and `chunks` reach C++; exit codes.
  - **Deliberate bugs:** 19 in the C++ score code and 8 in the Python driver, verifier and commands, one at a time.
    24 were caught at first. Three new test changes closed the gaps: a score file one value too long, a test that
    crashed instead of failing cleanly on a missing example, and the driver forwarding its settings.
  - **math-en** (`python/.tmp/pagerank/smoke_compute_pagerank.py` on phase 4's graph, 4 GB capped scope, scores in
    `python/.tmp/pagerank/math-en/pipeline/pagerank/`): valid in 0.5 s (run and save 0.49 s), peak RSS 0.29 GiB.
    23 iterations, `n·α` 0.738918, 1,397,976 papers with `a > 0` (n minus the uncited, exactly), `κ` 0.1707,
    largest `a` 736.8. Non-zero `a` quantiles: 10% 0.025, 90% 1.3, 99% 8.8, 99.9% 40.9. The top 15 by `a` are all
    within the 42 most-cited; 677 of the top 1,000 by `a` are in the top 1,000 by in-degree; log `a` and log
    in-degree correlate at 0.86 over cited papers.
  - Committed by the user.
- **Phase 7: in progress (2026-12-30).** No code change to the package; helpers in `python/.tmp/pagerank/`.
  - **Done:** math-en's whole pipeline in one go, the math-en sanity check, and the full-en memory check (24 and
    100 files: passes), all in §3.3; the full-en runbook (§3.4) with its helpers, each tested on math-en:
    `capped.sh` (capped scope, log, exit code, scope peak), `thread_timing.py` and `sanity_check.py`.
  - **Waiting on the user's full-en run** (§3.4). Then: its numbers in §3.3 and §5, `threads` in `[pagerank]`,
    the README and `algorithm_design.md`.

---

## 5. Risks and unknowns

- **Speed on full-en is projected, not measured:** extraction 27 to 33 minutes from the 24- and 100-file samples
  (§3.3); the CSC build and the PageRank iterations only from math-en, whose arrays fit in the CPU cache. The
  user's run (§3.4) measures them.
- **Uneven temporary files:** measured on samples: the largest bucket projects to about 0.45 GiB, far under the
  2 GiB limit.
- **The 16 GB cap during PageRank:** after the 5.5 GB of score arrays, about 10 GB remain for the 14.5 GB graph, so
  some of it may be re-read from disk every iteration. The runbook's step 2 says how to tell; the cap can be raised
  (the workstation has 30 GB).
- **Disk during the build:** about 19 to 20 GiB of temporary files (projected) plus the 14.5 GB graph. `/data` had
  416 GB free on 2026-12-30.
- **Lost citations:** citations to papers outside full-en, about 6% of full-en's references (measured on 100
  files), do not count; neither do citations from papers outside full-en. This is the price of decision 1.
- **xpac records citing other papers** may inflate them, and are not checked (decision 13).
- **The id check is not complete:** it misses a change that keeps n and the first and last raw ids the same. Running
  the whole pipeline in one go (§2) avoids this; a full checksum is noted for later (`algorithm_design.md` §3.10).
