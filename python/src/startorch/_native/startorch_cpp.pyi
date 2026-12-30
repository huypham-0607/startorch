"""Type stub for the pybind11 module built from cpp/python/bindings.cpp.

The compiled module carries no type information, so editors and type checkers
read this file instead. Hand-maintained: update it whenever bindings.cpp changes.
"""

from datetime import timedelta
from os import PathLike
from pathlib import Path

import numpy as np
from numpy.typing import NDArray

_Path = str | PathLike[str]

class file_names:
    """The on-disk file names shared with the C++ build. A submodule at runtime.

    Attributes:
        METADATA_TXT: Human-readable index metadata file name.
        METADATA_BIN: Binary index metadata file name, the file QueryEngine opens.
        TERM_STRINGS: Every term's bytes, concatenated in sorted order.
        TERM_INDEX: One 40-byte record per term, plus a sentinel.
        BLOCK_DOC_IDS: Each block's first doc id.
        BLOCK_ADDRS: Each block's start address in its posting file.
        BLOCK_UBS: Each block's BM25 upper bound.
        DOC_LEN: One 16-bit length per document id.
    """
    METADATA_TXT: str
    METADATA_BIN: str
    TERM_STRINGS: str
    TERM_INDEX: str
    BLOCK_DOC_IDS: str
    BLOCK_ADDRS: str
    BLOCK_UBS: str
    DOC_LEN: str
    @staticmethod
    def posting_file_name(file_index: int) -> str:
        """Returns the name of the file_index-th posting file."""
        ...
    @staticmethod
    def partial_block_file_name(block_index: int) -> str:
        """Returns the name of the block_index-th SPIMI partial block."""
        ...

def build_index(
    token_dir: _Path,
    partial_dir: _Path,
    out_dir: _Path,
    k1: float = ...,
    b: float = ...,
    block_size: int = ...,
    split_size: int = ...,
    mem_limit: int = ...,
) -> None:
    """Builds a complete index from a folder of token files, reading them once.

    Keyword defaults and valid ranges live in BuildParams on the C++ side.

    Args:
        token_dir: Folder of token_*.bin files, from the tokenizer.
        partial_dir: Folder for SPIMI partial blocks. Leftover blocks are removed first.
        out_dir: Folder for the finished index.
        k1: BM25 term-frequency saturation.
        b: BM25 document-length normalization.
        block_size: Postings per Block-Max WAND block.
        split_size: Maximum bytes per posting file.
        mem_limit: SPIMI memory budget per partial block, in bytes.

    Raises:
        ValueError: If a parameter is out of range.
        RuntimeError: If a file cannot be read or written.
    """
    ...

class QueryEngine:
    """An opened index: loaded once, then queried repeatedly.

    Thread-safe: any number of threads may call query() and query_exhaustive()
    on one engine at once. The constructor and both queries release the GIL
    while they run, so other Python threads keep running meanwhile.
    """
    def __init__(self, meta_path: _Path) -> None:
        """Loads the index whose metadata.bin is at meta_path.

        Args:
            meta_path: Path to the index's metadata.bin.

        Raises:
            RuntimeError: If an index file is missing, or the metadata format is outdated.
        """
        ...
    def query(self, terms: list[str], k: int) -> tuple[list[tuple[float, int]], timedelta]:
        """Runs a Block-Max WAND top-k BM25 search.

        Args:
            terms: Query tokens.
            k: Number of results to return.

        Returns:
            (score, mapped doc id) pairs best first, and the search time.
        """
        ...
    def query_exhaustive(self, terms: list[str], k: int) -> tuple[list[tuple[float, int]], timedelta]:
        """Scores every candidate with no pruning. The ground truth for query().

        Args:
            terms: Query tokens.
            k: Number of results to return.

        Returns:
            The same shape as query(); the results must match it exactly.
        """
        ...

def read_term_df_mapping(meta_path: _Path) -> list[tuple[str, int]]:
    """Lists every indexed term with its document frequency.

    Args:
        meta_path: Path to the index's metadata.bin.

    Returns:
        (term, document frequency) pairs, highest frequency first.

    Raises:
        RuntimeError: If an index file is missing, or the metadata format is outdated.
    """
    ...

class VerifyCheck:
    """One property verify_index checks, and how often it fails."""
    @property
    def name(self) -> str:
        """Short id, e.g. "term order"."""
        ...
    @property
    def description(self) -> str:
        """The property, in a sentence."""
        ...
    @property
    def failures(self) -> int:
        """Terms that break it (files, for the files check and uncovered posting bytes)."""
        ...
    @property
    def examples(self) -> list[str]:
        """The first few failures, described."""
        ...
    @property
    def ok(self) -> bool:
        """True if nothing failed."""
        ...

class VerifyReport:
    """What verify_index found."""
    @property
    def meta_path(self) -> Path: ...
    @property
    def loaded(self) -> bool:
        """False if the index did not load; then only the files check ran."""
        ...
    @property
    def checks(self) -> list[VerifyCheck]:
        """The checks that ran, in order."""
        ...
    @property
    def seconds(self) -> float: ...
    @property
    def term_count(self) -> int: ...
    @property
    def block_count(self) -> int: ...
    @property
    def n_docs(self) -> int: ...
    @property
    def posting_file_count(self) -> int: ...
    @property
    def ok(self) -> bool:
        """True if the index loaded and every check passed."""
        ...

def verify_index(meta_path: _Path) -> VerifyReport:
    """Checks a finished index against every invariant the engine relies on.

    Reads the term, block and length files in one pass, not the postings
    themselves. Releases the GIL while it runs.

    Args:
        meta_path: Path to the index's metadata.bin.

    Returns:
        The report. A broken index is reported, never raised.
    """
    ...

class graph_format:
    """The citation graph's file names, format version and limits. A submodule at runtime.

    Attributes:
        VERSION: The graph format version every graph file carries.
        OFFSETS: uint64[n + 1]: each cited paper's range in SOURCES.
        SOURCES: uint32[m]: citing paper ids, ascending within each cited paper.
        OUT_DEGREE: uint32[n]: each paper's references after cleaning.
        META_BIN: The metadata, written last; read with read_graph_metadata.
        META_TXT: A human-readable copy of the metadata, never read back.
        MAX_NODE_COUNT: The most papers a graph can hold: 2**32, since ids are uint32.
        DEFAULT_MAX_BUCKET_BYTES: build_csc's default limit on one bucket file.
    """
    VERSION: int
    OFFSETS: str
    SOURCES: str
    OUT_DEGREE: str
    META_BIN: str
    META_TXT: str
    MAX_NODE_COUNT: int
    DEFAULT_MAX_BUCKET_BYTES: int

class GraphMetadata:
    """A citation graph's size, lookup ids and report (graph_meta.bin)."""
    @property
    def n(self) -> int:
        """Papers: the lookup's size."""
        ...
    @property
    def m(self) -> int:
        """Edges."""
        ...
    @property
    def first_raw_id(self) -> int:
        """The lookup's first raw id."""
        ...
    @property
    def last_raw_id(self) -> int:
        """The lookup's last raw id."""
        ...
    @property
    def files(self) -> int:
        """Corpus files extraction read."""
        ...
    @property
    def references(self) -> int:
        """Reference ids read."""
        ...
    @property
    def outside(self) -> int:
        """References dropped: the cited paper is not in the profile."""
        ...
    @property
    def duplicates(self) -> int:
        """References dropped: listed again by the same paper."""
        ...
    @property
    def self_citations(self) -> int:
        """References dropped: a paper citing itself."""
        ...
    @property
    def papers_with_references(self) -> int: ...
    @property
    def dangling(self) -> int:
        """Papers with out-degree 0."""
        ...
    @property
    def uncited(self) -> int:
        """Papers with in-degree 0."""
        ...
    @property
    def max_in_degree(self) -> int: ...
    @property
    def max_out_degree(self) -> int: ...
    @property
    def papers_with_edges(self) -> int: ...
    @property
    def became_dangling(self) -> int:
        """Papers that listed references but kept none."""
        ...

def build_csc(
    out_dir: _Path,
    bucket_files: list[_Path],
    bucket_width: int,
    n: int,
    first_raw_id: int,
    last_raw_id: int,
    *,
    files: int,
    papers: int,
    papers_with_references: int,
    papers_with_edges: int,
    references: int,
    outside: int,
    duplicates: int,
    self_citations: int,
    edges: int,
    max_bucket_bytes: int = ...,
) -> GraphMetadata:
    """Builds the citation graph's CSC files from extraction's bucket files.

    Checks the input first. Then removes the graph files in out_dir (metadata
    first), sorts one bucket at a time into offsets, sources and out-degrees,
    and writes the metadata last. Releases the GIL while it runs.

    Args:
        out_dir: Folder for the graph files.
        bucket_files: Extraction's bucket files, in id order.
        bucket_width: Mapped ids per bucket.
        n: Papers: the lookup's size.
        first_raw_id: The lookup's first raw id, stored for the quick id check.
        last_raw_id: The lookup's last raw id.
        files: The ReferenceCounts fields, stored in the metadata and checked
            against each other and the bucket files.
        papers: See files.
        papers_with_references: See files.
        papers_with_edges: See files.
        references: See files.
        outside: See files.
        duplicates: See files.
        self_citations: See files.
        edges: See files.
        max_bucket_bytes: The largest bucket file accepted.

    Returns:
        The metadata written.

    Raises:
        ValueError: If the input is invalid; out_dir is untouched.
        RuntimeError: If a bucket file holds a pair only an extraction bug
            could produce (wrong bucket, id out of range, self-citation,
            repeat), or a file cannot be read or written. The graph files
            written are removed.
    """
    ...

def read_graph_metadata(path: _Path) -> GraphMetadata:
    """Reads a graph's graph_meta.bin.

    Raises:
        RuntimeError: If the file is missing, or not this graph format.
    """
    ...

class GraphVerifyReport:
    """What verify_graph found."""
    @property
    def dir(self) -> Path: ...
    @property
    def loaded(self) -> bool:
        """False if the graph did not load; then only the files check ran."""
        ...
    @property
    def metadata(self) -> GraphMetadata:
        """graph_meta.bin's contents; valid only when loaded."""
        ...
    @property
    def checks(self) -> list[VerifyCheck]:
        """The checks that ran, in order: files, offsets, sources, out-degrees, report.

        Only files if the graph did not load; only files and offsets if the
        offsets are broken.
        """
        ...
    @property
    def seconds(self) -> float: ...
    @property
    def ok(self) -> bool:
        """True if the graph loaded and every check passed."""
        ...

def verify_graph(dir: _Path) -> GraphVerifyReport:
    """Checks a finished citation graph against every property PageRank relies on.

    One pass over each array. Releases the GIL while it runs. The lookup check
    runs in Python (startorch.graph.verify).

    Args:
        dir: The graph folder, holding graph_meta.bin.

    Returns:
        The report. A broken graph is reported, never raised.
    """
    ...

class score_format:
    """The PageRank score files' names and format version. A submodule at runtime.

    Attributes:
        VERSION: The score format version of pagerank.bin and pagerank_meta.bin.
        SCORES: float32 authority scores, one per paper.
        META_BIN: The score metadata, written last.
        META_TXT: A human-readable copy of the metadata.
        ITERATIONS: The per-iteration log.
        TMP_SUFFIX: Added to a name while the file is written, before the rename.
    """
    VERSION: int
    SCORES: str
    META_BIN: str
    META_TXT: str
    ITERATIONS: str
    TMP_SUFFIX: str

ITERATIONS_CSV_HEADER: str

class IterationStats:
    """One PageRank iteration, as logged to iterations.csv."""
    @property
    def iteration(self) -> int: ...
    @property
    def l1_change(self) -> float:
        """The L1 change of the full score s + alpha."""
        ...
    @property
    def ratio(self) -> float:
        """l1_change over the previous one; NaN on the first iteration."""
        ...
    @property
    def alpha(self) -> float: ...
    @property
    def dangling_mass(self) -> float: ...
    @property
    def mass_error(self) -> float:
        """The total score minus 1."""
        ...
    @property
    def max_score(self) -> float:
        """The largest n * x."""
        ...
    @property
    def pass1_seconds(self) -> float: ...
    @property
    def pass2_seconds(self) -> float: ...
    @property
    def edges_per_second(self) -> float: ...

class PageRankResult:
    """A converged PageRank run. A paper's full score is s[p] + alpha; the scores add up to 1."""
    @property
    def s(self) -> NDArray[np.float64]:
        """The part of each score from citations: a read-only view, no copy."""
        ...
    @property
    def alpha(self) -> float:
        """The part every paper gets, from teleporting and dangling papers."""
        ...
    @property
    def iterations(self) -> int: ...
    @property
    def final_change(self) -> float: ...
    @property
    def history(self) -> list[IterationStats]:
        """Every iteration, in order."""
        ...
    @property
    def seconds(self) -> float: ...

def compute_pagerank(
    graph_dir: _Path,
    *,
    follow_prob: float = ...,
    tolerance: float = ...,
    max_iterations: int = ...,
    threads: int = ...,
    chunks: int = ...,
    csv_path: _Path | None = None,
) -> PageRankResult:
    """Runs PageRank by the alpha power method on the graph in graph_dir.

    Defaults are PageRankParams' (docs/pagerank.md §1.4). Results are the
    same bit for bit for any thread count. Releases the GIL while it runs.

    Args:
        graph_dir: The graph folder, holding graph_meta.bin.
        follow_prob: The chance of following a citation, strictly between 0 and 1.
        tolerance: Stop once the L1 change is at most this.
        max_iterations: Fail if the tolerance is not reached by then.
        threads: Worker threads.
        chunks: Work chunks per pass; fixed, so threads do not change the answer.
        csv_path: Where to write iterations.csv, one flushed row per iteration.

    Raises:
        ValueError: If a parameter is out of range.
        RuntimeError: If the graph does not load or is corrupt, a run check
            fails, or the tolerance is not reached.
    """
    ...

class PageRankMetadata:
    """Saved PageRank scores' graph, settings and summary (pagerank_meta.bin).

    A paper's full score is (a + n_alpha) / n, where a is its value in
    pagerank.bin: n times the part of its score that comes from citations.
    """
    @property
    def n(self) -> int:
        """Papers: the lookup's size."""
        ...
    @property
    def m(self) -> int:
        """The graph's edges."""
        ...
    @property
    def first_raw_id(self) -> int:
        """The lookup's first raw id."""
        ...
    @property
    def last_raw_id(self) -> int:
        """The lookup's last raw id."""
        ...
    @property
    def follow_prob(self) -> float: ...
    @property
    def tolerance(self) -> float: ...
    @property
    def max_iterations(self) -> int: ...
    @property
    def iterations(self) -> int: ...
    @property
    def final_change(self) -> float:
        """The last L1 change, at most tolerance."""
        ...
    @property
    def n_alpha(self) -> float:
        """n times alpha, the score part every paper gets."""
        ...
    @property
    def kappa(self) -> float:
        """The lower median of the non-zero a values; 0 if there are none."""
        ...
    @property
    def nonzero(self) -> int:
        """Papers with a > 0: the cited ones."""
        ...
    @property
    def max_score(self) -> float:
        """The largest a."""
        ...

def compute_scores(
    graph_dir: _Path,
    out_dir: _Path,
    *,
    follow_prob: float = ...,
    tolerance: float = ...,
    max_iterations: int = ...,
    threads: int = ...,
    chunks: int = ...,
) -> PageRankMetadata:
    """Runs PageRank on the graph in graph_dir and saves the scores in out_dir.

    Writes iterations.csv during the run, then pagerank.bin (float32 n·s), then
    pagerank_meta.txt and pagerank_meta.bin last. Creates out_dir if needed.
    Releases the GIL while it runs.

    Args:
        graph_dir: The graph folder, holding graph_meta.bin.
        out_dir: The PageRank folder.
        follow_prob, tolerance, max_iterations, threads, chunks: As for compute_pagerank.

    Returns:
        The metadata written.

    Raises:
        ValueError: If a parameter is out of range.
        RuntimeError: If the graph does not load or is corrupt, a run check
            fails, or the tolerance is not reached. Nothing but iterations.csv
            is written then.
    """
    ...

def read_pagerank_metadata(path: _Path) -> PageRankMetadata:
    """Reads pagerank_meta.bin as stored.

    Raises:
        RuntimeError: If the file is missing, or not this score format.
    """
    ...

class ScoreVerifyReport:
    """What verify_pagerank found."""
    @property
    def dir(self) -> Path: ...
    @property
    def loaded(self) -> bool:
        """False if the scores did not load; then only the files check ran."""
        ...
    @property
    def metadata(self) -> PageRankMetadata:
        """pagerank_meta.bin's contents; valid only when loaded."""
        ...
    @property
    def checks(self) -> list[VerifyCheck]:
        """The checks that ran, in order: files, values, total, report. Only files if the scores did not load."""
        ...
    @property
    def seconds(self) -> float: ...
    @property
    def ok(self) -> bool:
        """True if the scores loaded and every check passed."""
        ...

def verify_pagerank(dir: _Path) -> ScoreVerifyReport:
    """Checks saved PageRank scores, without the graph, so it also runs on a server.

    Two passes over pagerank.bin. Releases the GIL while it runs. The lookup
    check runs in Python (startorch.graph.verify).

    Args:
        dir: The PageRank folder, holding pagerank_meta.bin.

    Returns:
        The report. Broken scores are reported, never raised.
    """
    ...
