# Algorithm Design

*Last updated: 2026-11-28*

How Startorch finds and ranks papers. Section 2 covers the current design, including the parts we plan to build
next. Section 3 covers ideas we are considering, and the problem each one addresses.

## 1. Overview

Startorch searches scholarly works from [OpenAlex](https://openalex.org/). The full corpus has 510M works. The main
search index, **full-en**, covers the 346M in English. A good result needs two things:

- **Relevance:** the paper matches the query.
- **Authority:** the paper is important, based on how other papers cite it.

Today, ranking uses relevance only. Authority from the citation graph is next.

| Part | Status |
|---|---|
| Text processing, BM25, index and Block-Max WAND | Built. full-en, math-en and MS MARCO use the new index format |
| Global PageRank | Built and tested on math-en; the full-en run is next ([design and results](pagerank.md)) |
| Combining relevance and authority | Planned. A first formula is chosen (2.7) |
| Everything in Section 3 | Under consideration |

## 2. Current design

### 2.1 Pipeline

```text
Offline   works ──► tokenize ──► build index ───────┐
          citations ──► graph ──► PageRank   ─────┐ │
                                                  ▼ ▼
Online    query ──► tokenize ──► Block-Max WAND ──► add authority* ──► results

* not built yet
```

A workstation (20 cores, 30 GB of RAM) does the heavy offline work. The planned server is a small shared machine
with 16 GB of RAM and a 256 GB SSD. Its limits shape the design: we precompute what we can, and memory-map large
files instead of loading them.

### 2.2 Documents and tokens

A document's text is its title, topics (with their subfields, fields and domains) and keywords. We lowercase it,
remove stopwords, split it into words and numbers, and stem them. Queries get the same treatment. Every word counts
the same, whether it comes from the title or a topic. Authors, affiliations, venues and abstracts are not indexed.
48% of works have no abstract.

OpenAlex ids are too spread out to use as array positions. We sort the ids in each index, and a document's position
in that list becomes its **search id**. Per-document data, such as lengths, can then be stored in plain arrays.

### 2.3 BM25 relevance

[BM25](retrieval_engine.md) scores a document `D` for a query by adding up a score for each query term `t`:

$$R(D, Q) = \sum_{t \in Q} \ln\left(1 + \frac{N - n_t + 0.5}{n_t + 0.5}\right) \cdot
\frac{f_t\,(k_1 + 1)}{f_t + k_1\left(1 - b + b\,\frac{|D|}{avgdl}\right)}$$

`N` is the number of documents, `n_t` is how many contain the term, and `f_t` is how often it appears in `D`. Rare
terms count more, repeated terms add less each time, and documents longer than average are penalized. A document
only needs to match one query term. OpenAlex uses `k1 = 1.2` and `b = 0.75`. MS MARCO uses `0.82` and `0.68`, the
settings used by Anserini, a well-known search toolkit.

### 2.4 Index

The build uses **SPIMI** (single-pass in-memory indexing). It writes sorted partial indexes within a memory limit,
then merges them one term at a time. Each term's list of documents (its *postings*) is split into blocks of 128. The
index stores the highest BM25 score any document can get for each term and each block. These maximums depend on `k1`
and `b`, so changing either one requires a rebuild.

| Files | Contents |
|---|---|
| Term dictionary | Sorted terms, found by binary search |
| Block data | The first document, location and maximum score of each block, in three separate arrays |
| Document lengths | One 16-bit length for each search id |
| Postings | Compressed gaps between document ids, plus term counts |
| Metadata | Build settings and file sizes, written last to mark a finished build |

All files except the metadata are [memory-mapped](lexical_opt.md): the OS loads pages as searches need them, and can
drop them when memory is low. full-en has 44.4 GiB of postings and 3.5 GiB of other index data. Including its id lookup,
it opens in 17–32 ms and the whole process uses about 0.1 GiB of heap. The old format took 14–15 s and 6.65 GiB. The
main cost is slower first searches, because more data has to be read from disk
([measurements](lexical_opt.md)). The `verify-index` command checks a finished index and its id lookup file.

### 2.5 Block-Max WAND

Block-Max WAND (BMW) finds the top *k* documents without scoring every match. It moves through the query terms'
postings together, in document order, and tracks the score needed to enter the top *k* (the *threshold*). At each
step:

1. It adds up the terms' maximum scores to find the next document that could beat the threshold (the *pivot*).
2. It checks the tighter maximums of the blocks containing that document. If they cannot beat the threshold, it
   skips ahead without reading the postings.
3. Otherwise, it calculates the document's real score. As better results are found, the threshold rises and BMW can
   skip more.

BMW is designed to be **exact**: it should return the same results as scoring every match, apart from near-ties
affected by floating-point rounding. On 200 MS MARCO queries, every top-10 set matched a full search, and 14 differed
only in order. This is not yet confirmed on full-en. Queries made of very common words are the slowest, because they
leave little to skip. On full-en, they take 0.53 s at the median and up to 2.6 s once the data is in memory.

### 2.6 Global PageRank (built; full-en run next)

PageRank gives a paper a higher score when important papers cite it. The graph covers **full-en only** and uses its
search ids, so it has the same papers as the search index. In the random-surfer model, at each step the surfer follows
a random reference with probability `d` (called `follow_prob` in the code). Otherwise, the surfer *teleports* to a
paper chosen from a distribution `v`. At least 67% of full-en papers have no references in the graph (*dangling
nodes*), so the surfer cannot follow a reference from them. We total their scores (`δ`) and redistribute them using
`v`. We repeat this update until the total change in the scores is small enough, up to a fixed number of iterations:

$$x'(p) = d \sum_{q \text{ cites } p} \frac{x(q)}{out(q)} + \big(d\,\delta + 1 - d\big)\,v(p)$$

Each update takes `O(n + m)` time, so the total is `O(iterations × (n + m))`. full-en has 346M papers (`n`) and about
2.5 to 2.7B citations (`m`, projected from 100 of its 2,446 corpus files). References to papers outside full-en are dropped before
we calculate `out(q)`, so each non-dangling paper's link shares add up to 1. Because `δ` uses the same `v` as
teleportation, it only scales the final scores and **does not change the ranking**. `v` does affect the ranking (3.8).

The citations are grouped by cited paper, a layout called CSC. Each thread can then update its own papers without
locks or atomic updates to the scores. With 32-bit paper ids, this takes about 13 to 13.5 GB: 10.2 to 10.7 GB of
edges and 2.8 GB of offsets. The two `double` arrays need 5.5 GB of RAM. The graph and the 1.4 GB of out-degrees are
memory-mapped, so the OS can drop their pages when memory is low. The server only needs the final scores: about 1.4 GB as 32-bit floats.

### 2.7 Combining relevance and authority (planned)

We will start with this formula, and may change it after testing:

$$S(D,Q) = \frac{R(D,Q)}{R_{max}(Q)} + w \cdot \frac{a(D)}{a(D) + \kappa}, \qquad a(D) = n \cdot s(D)$$

`R` is the BM25 score, and `R_max` is the highest BM25 score for the query. `s` is the part of a paper's PageRank
score that comes from citations, so uncited papers get no authority boost. The authority part stays between 0 and 1,
and grows more slowly as `a` increases. It reaches 0.5 when `a = κ`. The weight `w` limits how much authority can
help: at `w = 0.2`, it cannot make up for a BM25 gap larger than 20% of the top score. We start with `w = 0.2` and
`κ` set to the median of the non-zero `a` values, untuned until we have a test set (3.2). Reranking stays off by
default until then. Query-specific authority (3.7) is not included.

We suggest first reranking BMW's top 1,000 results. We have not yet measured how long finding them takes on full-en.
Reranking cannot add papers that BMW did not return (3.4). **Reciprocal rank fusion** (RRF, 3.6) is a comparison
method, not our first choice. It uses ranks and ignores score gaps, and PageRank does not depend on the query. With
equal weights, RRF can put a paper with a poor BM25 rank but high authority above one with a very good BM25 rank.

### 2.8 Evaluation

| MS MARCO passages | Startorch | Anserini BM25 |
|---|---|---|
| **MRR@10:** how high the first relevant result ranks in the top 10 | 0.1925 | 0.1892 |
| **Recall@1000:** how many relevant passages are in the top 1,000 | 0.8778 | 0.8573 |

These results show that our BM25 is on par with Anserini's. The missing 12% is not unusual for BM25. But MS MARCO
passages have no paper fields or citations, so these results cannot tell us how well we search scholarly works. For
that, we need our own test set (3.2).

## 3. Under consideration

None of these options is decided. Sizes are estimates unless stated otherwise.

### 3.1 Find out why papers are missed

**Problem:** relevant papers can be missing from the top results. For example, "attention google" does not return
the expected paper. Affiliations such as "Google" are not indexed, and "attention" matches many papers. These may
explain the miss, but we have not confirmed it. There are three possible causes, and each needs a different fix:

| Cause | Options |
|---|---|
| **Missing information:** the clue is not in the indexed text | Add more fields (3.3) |
| **Low rank:** the paper matches, but falls below the cutoff | Use field weights (3.3), or a quality prior during retrieval (3.4) |
| **Different words:** "heart attack" and "myocardial infarction" | Use expansion or semantic search (3.5, 3.6) |

**Next step:** measure how common each cause is before choosing a fix. On MS MARCO, separate missed passages that
share no terms with the query from those that match but rank below 1,000. On full-en, choose 20–50 queries with known
target papers. For each target, check its indexed text, matching terms and rank in a full BM25 search.

### 3.2 An OpenAlex test set

**Problem:** we cannot tell whether a change improves scholarly search. We could create two kinds of test from our
own data, and add some handwritten queries such as "attention google":

- **Known paper:** search for a shortened title, and check whether its paper is found.
- **Citations:** search for a paper's title, and check whether the papers it cites are found. SciDocs, a scientific
  search benchmark, also uses citations to judge relevance.

Citations are useful but incomplete evidence. A paper does not cite everything relevant, and not every paper it cites
is a good search result. Citations can also **leak the answers**: PageRank must not use the same citations we are
testing. For each test, we must leave those citations out of the graph, for example by splitting the data by date.

### 3.3 More fields and field weights

**Problem:** missing information and low rank. Adding authors, affiliations, venues and available abstracts would
give searches more to match. Affiliations could directly help queries such as "attention google". The costs are a
larger index and a full rebuild. First, we need to check which fields our extracted data includes.

Today, a title match counts the same as a topic match. **BM25F** can give titles more weight, but needs separate
term counts and lengths for each field, so the index format would have to change. Repeating title words in the text
is a quick way to test the idea, but it also changes document lengths, so it is not equivalent to BM25F. This cannot
be tested on MS MARCO because its passages have no titles.

### 3.4 A quality prior during retrieval

**Problem:** low rank, and low-value results. Many are *xpac* records: a large set, mostly datasets, that OpenAlex
added in late 2025. About 42% of full-en's ids are in the two ranges where a small sample found most of these
records, although those ranges also include other works. A *quality prior* is a score that does not depend on the
query, such as PageRank.

**Reranking** BMW's top results with this score is simple, but cannot recover a paper that BMW did not return.
Retrieving more results before reranking helps, but takes longer.

**Using the prior inside BMW** can change which papers are found. To keep the search exact, BMW must include the
prior in its maximum scores. The formula in 2.7 cannot be used directly, because `R_max` is not known until the search
finishes. One option is to divide by a value known before the search, such as the sum of the query terms' maximum
scores. The authority part would then add at most `w × max(a / (a + κ))` for the documents being checked. That needs a
stored maximum authority for ranges of search ids. One very high score in a range makes its maximum less useful, so
BMW may skip less.

### 3.5 Expansion and learned sparse retrieval

**Problem:** different words. Expansion adds related words to the query or the documents. **RM3** adds terms from
the first results to the query. It needs no trained model, but poor first results can lead it off topic. **Document
expansion** (such as docT5query) uses a model to predict queries for each document, then indexes their words. Its
published Recall@1000 on MS MARCO is about 0.95, but we would need to run the model on all 346M documents.

**Learned sparse retrieval** (such as SPLADE) uses a model to give each document a set of weighted terms. These can
include words that are not in its text. For example, a paper about heart attacks might also get a weight for
"infarction". The result still fits an inverted index. If only documents are expanded, the server does not need to
run a large model. Strong published models find about 96–98% of relevant MS MARCO passages in the top 1,000. They
start from large pretrained models and train on MS MARCO, so we should not expect the same gain on OpenAlex.

This would be more than a small change to our index. It needs a new tokenizer, learned weights and new maximum
scores, and BMW may skip less. Size is another problem: at an assumed 100 terms per document, full-en would need at
least 173 GB of postings in today's format, compared with 48 GB (44.4 GiB) now. Smaller weights or fewer terms would reduce
this. Block-Max Pruning and Seismic are faster search methods designed for learned sparse indexes.

### 3.6 Dense and hybrid search

**Problem:** different words. **Dense search** uses a model to turn each query and document into a vector, and finds
the documents with the closest vectors. **Hybrid search** combines these results with BMW's. BMW is better at exact
names, acronyms and rare terms, while dense search is better at differently worded text. Reciprocal rank fusion (RRF)
can combine the lists by adding `1 / (60 + rank)` for each list that contains a document. It uses ranks, so the two
types of score do not need to be comparable.

**Dense reranking is not hybrid search.** It reorders BMW's results but adds no papers, so it cannot improve
Recall@1000 over the same 1,000 results. It can still improve their order, and is easier to run: the server only
reads vectors for those results. At 256 one-byte values per document, full-en's vectors take about 88.5 GB on disk.
Searching all of them is harder. Even compressed to 16–32 bytes each, they need 5.5–11 GB of RAM, too much for the
shared server. DiskANN reduces RAM use by keeping most data on an SSD, but still needs compressed vectors in RAM and
is a large project. Searching a smaller set of papers is another option.

Both learned sparse and dense search need a model to process every document. The server also needs to turn each
query into a vector for dense search. Our text is short, and topic labels shared by many papers could dominate the
vectors, so we should also test titles and keywords alone. We can adapt our CS 336 model, but a small model trained
from scratch will probably be weaker than a pretrained one. First, we should time 100,000 documents, then compare
learned sparse and hybrid search on MS MARCO before processing full-en.

### 3.7 Query-specific graph ranking

**Problem:** global PageRank gives each paper the same score for every query.

| Option | How it works | On the planned server |
|---|---|---|
| **Topic-sensitive PageRank** | Precompute scores for 26 research fields, then mix them to suit each query | Good fit. One byte per score takes about 9 GB on disk, and a search reads only its results' scores |
| **HITS / SALSA** | Build a small graph from the top results and their citation neighbors, then find hubs (papers that cite good sources) and authorities (papers they cite) | Needs the graph in both directions: about 28 GB on disk, with many random reads. HITS can drift toward a closely linked but off-topic group; SALSA is often less prone to this |
| **Personalized PageRank** | Start a random walk from the top results | Probably too slow. Local push avoids scanning the full graph, but still needs many random reads |

**Topic-sensitive PageRank** fits best because it does not read the graph during a search. Each field has its own
`v`, which favors papers in that field. If every field uses the same graph and `d`, mixing the scores gives the same
result as running PageRank with the mixed `v`. Storing scores in one byte makes this approximate. We still need a way
to choose the fields for each query, such as using the topics of BMW's top results.

**Citation expansion** could also help find missed papers. It adds papers that cite, or are cited by, the top
results, so it can find papers that share no words with the query. It needs good starting results, a limit for
highly cited papers, and a way to score the added papers.

### 3.8 PageRank choices

**Problem:** PageRank favors older papers, because citations usually point to earlier work. A uniform `v` also gives
a dataset record the same base score as a research paper. We could choose a `v` that favors research papers, or
recent papers as [CiteRank](https://arxiv.org/abs/physics/0612122) does. To favor research papers, we need a reliable
way to identify them; our data does not label xpac records. We would compare each option with a uniform `v` using
the test set in 3.2.

The **damping factor** `d` also affects both the scores and the running time. We will start with `d = 0.5`, as used
for citation graphs by [Chen et al.](https://arxiv.org/abs/physics/0604130), who suggest that researchers follow
citation paths about two papers long. CiteRank's published values are not direct evidence for this choice, because
they were fitted together with its preference for recent papers. **Both papers define the parameter the other way
around:** Chen et al.'s `d` is the probability of teleporting, and CiteRank's `α` is the probability of stopping. Each
equals 1 minus our `d`, so the values only match at 0.5.

The error shrinks by at least a factor of `d` at each iteration. Starting from a uniform score, the total error is at
most `2 × d^k` after `k` iterations. Ignoring rounding, reaching `1e-10` takes at most 35 iterations at `d = 0.5`,
or 146 at the usual `d = 0.85`.

Using **full-en only** keeps the graph and search index consistent, and needs less memory. But citations from papers
outside full-en do not count, including those from non-English papers. In a sample of 24 of the 2,446 corpus files,
about 95% of citations between papers in the corpus were also within full-en. The graph build will give exact counts
of the references it keeps and drops.

### 3.9 Graph size and speed

**Problem:** disk space and random reads, mainly when using the graph during a search (3.7). PageRank does not need
compression because it can read the citations in order. Options are WebGraph, Zuckerli, Ligra+, or our existing
variable-byte encoding of the gaps between sorted ids. Compression works better when the ids of papers cited together
are close, so results depend on how we number the papers. We need to measure this on our own graph.

**Paper numbering** involves a trade-off. The graph will use full-en's search ids, so scores and search results need
no extra id mapping. Reordering papers, for example by field and year, could improve compression and memory access,
but would need that mapping. We would reorder only if tests show a clear benefit.

**A faster PageRank** may also be possible. Papers usually cite older work, so the graph should have few cycles. We
could group papers that form cycles, then process the groups from citing papers to cited papers. Only groups with
cycles would need repeated updates. This works with the approach in 2.6: if dangling scores use `v`, we can leave
them out and scale the final scores. But finding the groups adds complexity and needs extra memory, so we would try
this only if standard PageRank is too slow.

### 3.10 A checksum for the id lookup

**Problem:** the index, the citation graph and the PageRank scores all use the search ids from one lookup file. If
it is rebuilt from a different set of papers, older files built from it would match results to the wrong papers.
Today the index has no check, and the PageRank files only compare the paper count and the first and last ids. Running
the whole pipeline in one go avoids this in practice.

**Option:** the lookup stores a CRC32 of its ids in its header, computed while it is written, and every file built
from it records that value. Loading then compares two stored numbers, which takes no time, and the verify commands
recompute the checksum from the ids. Hashing full-en's 2.77 GB lookup took about 1.8 s on the workstation. The
index's metadata has no free field, so this needs index format 4, lookup format 3 and a rebuild of every index. It
would be done on its own branch.

## 4. Suggested order

1. **Find out why papers are missed** (3.1). This can start now.
2. **Build a simple PageRank baseline** (2.6, 3.8). Built; the full-en run is next.
3. **Build the OpenAlex test set** (3.2), and use it to evaluate all later changes.
4. **Try the fixes that match the causes found:** fields, field weights or a prior (3.3, 3.4).
5. **Try topic-sensitive PageRank** (3.7).
6. **Compare expansion and semantic search** (3.5, 3.6) if different wording is a major cause.

**PageRank starting points** (details in the [design](pagerank.md)):

| Choice | Starting point | Alternative |
|---|---|---|
| Graph (decided) | full-en only, using its search ids | All 510M papers, with scores exported for full-en |
| `d` (decided) | 0.5 | Compare with 0.85 once we have a test set |
| `v` (decided) | Uniform | Favor research papers or recent papers |
| Combining scores (first version) | The weighted sum in 2.7 | BM25 alone and weighted RRF, for comparison |
| Using the scores (decided) | Rerank BMW's top 1,000 | Use them inside BMW |
