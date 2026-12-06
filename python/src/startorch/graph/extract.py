"""Reads a profile's references and cleans them into the citation graph's temporary files.

The first step of the graph build (docs/pagerank.md §1.1). For each Parquet file
of the profile's works, in batches of whole rows:

1. Read each work's id and referenced_works.
2. Map both to mapped ids with the profile's doc-id lookup. Every work must be
   in the lookup; references to works that are not are dropped.
3. Drop duplicate references and self-citations.
4. Append each kept edge, as a (cited, citing) pair of uint32 mapped ids, to
   one of the bucket files, chosen by the cited paper's id range.

Memory does not grow with the size or number of files: one batch's references
at a time, plus one byte per paper to catch a work that appears twice. A
materialized subset can be one large file (math-en: 955 MB, 3.8M works), so
batches are rows, not files. The C++ step
sorts each bucket file into the graph's final arrays.

Every reference read is counted exactly once, as the first of these that
applies: outside (the cited work is not in the profile), duplicate (the same
work already lists it), self-citation, or kept as an edge.

Raw ids stay in Python: the bucket files hold mapped ids only (§2).

Typical usage example:

    extraction = extract_references(profile("math-en"))
    print(extraction.counts.summary())

Attributes:
    MAX_NODE_COUNT: The most papers a graph can hold: mapped ids are stored as
        uint32. Read from the C++ build (graph/graph_types.h), so both sides agree.
    PAIR: The numpy dtype of one bucket record: the cited paper's mapped id,
        then the citing paper's, little-endian uint32.
    BUCKET_PREFIX: The start of every bucket file's name.
    DEFAULT_BUCKET_COUNT: Buckets for a large profile (docs/pagerank.md §1.1).
    DEFAULT_BATCH_ROWS: Works read and cleaned at a time.
"""

import math
import time

import duckdb as db
import numpy as np
import pyarrow as pa
import pyarrow.compute

from dataclasses import dataclass
from pathlib import Path
from typing import Any

from startorch._native import startorch_cpp
from startorch.lexical.doc_id_lookup import DocIdLookup
from startorch.utils.logger import get_logger
from startorch.utils.paths import Profile, corpus_paths

logger = get_logger(__name__)

# pyarrow.compute creates its functions at import time, so type checkers can't
# see them; treat the module as untyped rather than silencing each call.
pc: Any = pyarrow.compute

MAX_NODE_COUNT = startorch_cpp.graph_format.MAX_NODE_COUNT
PAIR = np.dtype([("cited", "<u4"), ("citing", "<u4")])
BUCKET_PREFIX = "bucket_"
DEFAULT_BUCKET_COUNT = 256
DEFAULT_BATCH_ROWS = 100_000

# "W" and the digits of a positive int64. Ids in the corpus are like "W48275782".
_OPENALEX_ID = r"^W[0-9]{1,18}$"
_LOW_32_BITS = np.uint64(0xFFFF_FFFF)


@dataclass(frozen=True)
class ReferenceCounts:
    """What extraction read, kept and dropped.

    Each reference read is counted in exactly one of outside, duplicates,
    self_citations and edges, so they add up to references.

    Attributes:
        files: Parquet files read.
        papers: Works read; always the lookup's size.
        papers_with_references: Works whose referenced_works lists at least one id.
        papers_with_edges: Works that keep at least one reference. The rest are
            dangling in the graph.
        references: Reference ids read.
        outside: References to works that are not in the profile: outside its
            subset, or missing from the corpus.
        duplicates: Extra copies of a reference that the same work already lists.
        self_citations: References from a work to itself.
        edges: References kept as graph edges.
    """
    files: int
    papers: int
    papers_with_references: int
    papers_with_edges: int
    references: int
    outside: int
    duplicates: int
    self_citations: int
    edges: int

    @property
    def dangling(self) -> int:
        """Works with no edges: no references, or none left after cleaning."""
        return self.papers - self.papers_with_edges

    @property
    def became_dangling(self) -> int:
        """Works that listed references, but kept none of them."""
        return self.papers_with_references - self.papers_with_edges

    def summary(self) -> str:
        """Returns the counts as text, one per line."""
        pct = lambda part, whole: f" ({100 * part / whole:.2f}%)" if whole else ""
        return "\n".join([
            f"files read: {self.files:,}",
            f"papers: {self.papers:,}",
            f"  with references: {self.papers_with_references:,}{pct(self.papers_with_references, self.papers)}",
            f"  with edges: {self.papers_with_edges:,}{pct(self.papers_with_edges, self.papers)}",
            f"  dangling: {self.dangling:,}{pct(self.dangling, self.papers)}, "
            f"of which {self.became_dangling:,} through cleaning",
            f"references read: {self.references:,}",
            f"  outside the profile: {self.outside:,}{pct(self.outside, self.references)}",
            f"  duplicates: {self.duplicates:,}{pct(self.duplicates, self.references)}",
            f"  self-citations: {self.self_citations:,}{pct(self.self_citations, self.references)}",
            f"  kept as edges: {self.edges:,}{pct(self.edges, self.references)}",
        ])


@dataclass(frozen=True)
class Extraction:
    """Everything the graph build needs from extraction.

    Attributes:
        n: Papers in the graph: the lookup's size.
        first_raw_id: The lookup's first raw id, or None if it is empty. Saved
            in the graph's metadata for the quick id check (§1.1, decision 3).
        last_raw_id: The lookup's last raw id, or None if it is empty.
        bucket_width: Mapped ids per bucket: bucket i holds the pairs whose
            cited id is in [i * bucket_width, (i + 1) * bucket_width).
        bucket_files: Every bucket file, in id order. Each exists, possibly empty.
        bucket_pairs: The pairs in each bucket file, aligned with bucket_files.
        counts: What was read, kept and dropped.
        seconds: How long extraction took.
    """
    n: int
    first_raw_id: int | None
    last_raw_id: int | None
    bucket_width: int
    bucket_files: list[Path]
    bucket_pairs: list[int]
    counts: ReferenceCounts
    seconds: float


def check_node_count(n: int, lookup_file: Path) -> None:
    """Checks that every mapped id fits the graph's 32-bit paper ids.

    Args:
        n: The lookup's size.
        lookup_file: The lookup, named in the error.

    Raises:
        ValueError: If n is above MAX_NODE_COUNT.
    """
    if n > MAX_NODE_COUNT:
        raise ValueError(
            f"{lookup_file} holds {n:,} papers, but the citation graph stores paper ids as uint32, "
            f"which holds {MAX_NODE_COUNT:,} (docs/pagerank.md §1.1)."
        )


def bucket_layout(n: int, bucket_count: int) -> tuple[int, int]:
    """Splits the mapped ids [0, n) into equal ranges, one per bucket file.

    Args:
        n: The number of papers.
        bucket_count: The most buckets to use. Fewer are used when n is
            smaller, so no bucket is empty by construction.

    Returns:
        (width, buckets): ids per bucket, and the number of buckets (0 if n is 0).

    Raises:
        ValueError: If bucket_count is below 1.
    """
    if bucket_count < 1:
        raise ValueError(f"bucket_count must be at least 1, got {bucket_count}.")
    width = max(1, math.ceil(n / bucket_count))
    return width, math.ceil(n / width)


def bucket_file_name(index: int) -> str:
    """Returns the name of the index-th bucket file, like "bucket_0007.bin"."""
    return f"{BUCKET_PREFIX}{index:04d}.bin"


def remove_bucket_files(folder: Path) -> int:
    """Removes every bucket file in folder, and nothing else.

    Returns:
        How many files were removed.
    """
    stale = list(folder.glob(f"{BUCKET_PREFIX}*.bin")) if folder.is_dir() else []
    for path in stale:
        path.unlink()
    return len(stale)


def profile_parquet_files(p: Profile) -> tuple[list[Path], str | None]:
    """Returns the profile's Parquet files, and the condition selecting its works in them.

    The same works the tokenizer reads (profile_source): a materialized subset's
    files whole, or the full corpus's files through the profile's filter.

    Args:
        p: An OpenAlex profile.

    Returns:
        The files in path order, and the SQL condition, or None for a
        materialized subset.

    Raises:
        FileNotFoundError: If there are no Parquet files.
    """
    if p.materialize:
        assert p.subset_dir is not None, f"OpenAlex profile {p.name} has no subset folder"
        root, condition = p.subset_dir, None
    else:
        root, condition = corpus_paths().works_dir, p.filter
    files = sorted(root.rglob("*.parquet"))
    if not files:
        raise FileNotFoundError(f"No Parquet files under {root} for profile {p.name}.")
    return files, condition


def parse_openalex_ids(ids: pa.Array, where: str) -> np.ndarray:
    """Parses OpenAlex id strings ("W123") into raw ids.

    Args:
        ids: A string array.
        where: Where the ids came from, for the error message.

    Returns:
        The raw ids, as int64, aligned with ids.

    Raises:
        ValueError: If an id is null, or not "W" followed by 1 to 18 digits.
    """
    if ids.null_count:
        raise ValueError(f"{where}: {ids.null_count:,} null ids. Every id must be 'W' followed by digits.")
    valid = pc.match_substring_regex(ids, _OPENALEX_ID).to_numpy(zero_copy_only=False)
    if not valid.all():
        bad = ids.filter(pa.array(~valid))
        raise ValueError(
            f"{where}: {len(bad):,} malformed OpenAlex ids, e.g. {bad[:3].to_pylist()}. "
            f"Every id must be 'W' followed by digits."
        )
    return pc.cast(pc.utf8_slice_codeunits(ids, 1), pa.int64()).to_numpy(zero_copy_only=False)


class _Extractor:
    """One extraction run: the open bucket files and the running counts."""

    def __init__(self, lookup: DocIdLookup, width: int, bucket_files: list):
        self.lookup = lookup
        self.width = width
        self.bucket_files = bucket_files
        self.pairs = np.zeros(len(bucket_files), dtype=np.int64)
        self.seen = np.zeros(len(lookup), dtype=bool)
        self.files = self.papers_with_references = self.papers_with_edges = 0
        self.references = self.outside = self.duplicates = self.self_citations = self.edges = 0

    def counts(self) -> ReferenceCounts:
        return ReferenceCounts(
            files=self.files, papers=int(self.seen.sum()), papers_with_references=self.papers_with_references,
            papers_with_edges=self.papers_with_edges, references=self.references, outside=self.outside,
            duplicates=self.duplicates, self_citations=self.self_citations, edges=self.edges,
        )

    def citing_ids(self, ids: pa.Array, path: Path) -> np.ndarray:
        """Maps one batch's work ids, checking each is in the lookup and read only once."""
        raw = parse_openalex_ids(ids, f"{path}: id")
        unique, inverse = np.unique(raw, return_inverse=True)
        if len(unique) < len(raw):
            raise ValueError(f"{path}: {len(raw) - len(unique):,} works appear more than once.")
        mapped, found = self.lookup.find_mapped_ids(unique)
        if not found.all():
            missing = unique[~found]
            raise ValueError(
                f"{path}: {len(missing):,} works are not in the lookup {self.lookup.path}, e.g. raw ids "
                f"{missing[:5].tolist()}. The lookup is from another build: rebuild with build-posting."
            )
        citing = mapped[inverse]
        repeated = citing[self.seen[citing]]
        if len(repeated):
            raise ValueError(
                f"{path}: {len(repeated):,} works were already read, earlier in this file or in another, "
                f"e.g. raw ids {self.lookup.raw_ids(repeated[:5]).tolist()}."
            )
        self.seen[citing] = True
        return citing

    def edges_of(self, citing: np.ndarray, refs: pa.Array, path: Path) -> tuple[np.ndarray, np.ndarray]:
        """Maps and cleans one file's references; returns the kept edges as (cited, citing)."""
        parent = pc.list_parent_indices(refs).to_numpy(zero_copy_only=False)
        flat = pc.list_flatten(refs)
        if flat.null_count:
            raise ValueError(f"{path}: {flat.null_count:,} null ids inside referenced_works.")
        if len(flat) == 0:
            return np.empty(0, np.uint32), np.empty(0, np.uint32)
        cited_raw = parse_openalex_ids(flat, f"{path}: referenced_works")
        self.references += len(cited_raw)
        self.papers_with_references += len(np.unique(parent))

        # Sorted unique ids make the lookup's binary searches read it in order.
        unique, inverse = np.unique(cited_raw, return_inverse=True)
        mapped, found = self.lookup.find_mapped_ids(unique)
        inside = found[inverse]
        self.outside += len(cited_raw) - int(inside.sum())

        src = citing[parent[inside]].astype(np.uint64)
        dst = mapped[inverse][inside].astype(np.uint64)
        keys = np.unique((src << np.uint64(32)) | dst)    # sorted by citing, then cited
        self.duplicates += len(src) - len(keys)

        src = (keys >> np.uint64(32)).astype(np.uint32)
        dst = (keys & _LOW_32_BITS).astype(np.uint32)
        own = src != dst
        self.self_citations += len(keys) - int(own.sum())
        src, dst = src[own], dst[own]
        self.edges += len(src)
        if len(src):
            self.papers_with_edges += 1 + int(np.count_nonzero(src[1:] != src[:-1]))
        return dst, src

    def write(self, cited: np.ndarray, citing: np.ndarray) -> None:
        """Appends edges to their bucket files, by the cited paper's id range."""
        if not len(cited):
            return
        bucket = cited.astype(np.int64) // self.width
        counts = np.bincount(bucket, minlength=len(self.bucket_files))
        order = np.argsort(bucket, kind="stable")
        records = np.empty(len(order), dtype=PAIR)
        records["cited"], records["citing"] = cited[order], citing[order]
        ends = np.cumsum(counts)
        for i in np.flatnonzero(counts):
            self.bucket_files[i].write(records[ends[i] - counts[i]:ends[i]].tobytes())
        self.pairs += counts

    def run_file(self, con: db.DuckDBPyConnection, path: Path, condition: str | None, batch_rows: int) -> None:
        """Extracts one file, batch_rows works at a time. A work's row is never split across batches."""
        where = f"WHERE {condition}" if condition else ""
        quoted = str(path).replace("'", "''")
        reader = con.sql(f"SELECT id, referenced_works FROM read_parquet('{quoted}') {where}").to_arrow_reader(batch_rows)
        for batch in reader:
            citing = self.citing_ids(batch.column("id"), path)
            cited, citing = self.edges_of(citing, batch.column("referenced_works"), path)
            self.write(cited, citing)
        self.files += 1


def extract_references(
    p: Profile,
    bucket_count: int = DEFAULT_BUCKET_COUNT,
    batch_rows: int = DEFAULT_BATCH_ROWS,
    duckdb_threads: int = 4,
    duckdb_memory: str = "2GB",
) -> Extraction:
    """Reads, maps and cleans a profile's references into bucket files in p.graph_partial_dir.

    Bucket files left by an earlier run are removed first. If extraction fails,
    the bucket files it wrote are removed too, so none of them reach the build.
    Nothing outside p.graph_partial_dir is written.

    Args:
        p: An OpenAlex profile whose doc-id lookup is built.
        bucket_count: The most bucket files to write.
        batch_rows: Works read and cleaned at a time. Memory grows with it,
            not with the size of a file or the corpus.
        duckdb_threads: Threads DuckDB uses to read each file.
        duckdb_memory: DuckDB's memory limit. It does not bound numpy or Arrow
            memory: run a large profile in a capped scope.

    Returns:
        The bucket files and their pair counts, the lookup's size and end ids,
        and what was read, kept and dropped.

    Raises:
        ValueError: If the profile is not OpenAlex; the lookup has more papers
            than the graph's ids hold; an id is malformed; a work is not in
            the lookup, or appears twice; or a paper in the lookup is never read.
        FileNotFoundError: If the lookup or the profile's Parquet files are missing.
    """
    if p.kind != "openalex":
        raise ValueError(f"Profile {p.name} is {p.kind}; only OpenAlex profiles have references.")
    start = time.perf_counter()
    lookup = DocIdLookup(p.lookup_file)
    n = len(lookup)
    check_node_count(n, p.lookup_file)
    files, condition = profile_parquet_files(p)
    width, buckets = bucket_layout(n, bucket_count)

    folder = p.graph_partial_dir
    folder.mkdir(parents=True, exist_ok=True)
    if stale := remove_bucket_files(folder):
        logger.info(f"Removed {stale} bucket files left in {folder} by an earlier run.")
    paths = [folder / bucket_file_name(i) for i in range(buckets)]

    logger.info(
        f"Extracting references for {p.name}: {n:,} papers in {len(files):,} files, "
        f"{buckets} buckets of {width:,} ids, into {folder}."
    )
    handles = []
    try:
        handles = [open(path, "wb") for path in paths]
        extractor = _Extractor(lookup, width, handles)
        con = db.connect(config={"threads": duckdb_threads, "memory_limit": duckdb_memory})
        try:
            for i, path in enumerate(files, 1):
                extractor.run_file(con, path, condition, batch_rows)
                if i % 100 == 0 or i == len(files):
                    elapsed = time.perf_counter() - start
                    logger.info(
                        f"{i:,}/{len(files):,} files, {extractor.edges:,} edges kept, {elapsed:,.0f} s "
                        f"({elapsed / i:.2f} s per file)."
                    )
        finally:
            con.close()
        if not extractor.seen.all():
            missing = np.flatnonzero(~extractor.seen)
            raise ValueError(
                f"{len(missing):,} papers in {p.lookup_file} were not found in {p.name}'s files, e.g. raw ids "
                f"{lookup.raw_ids(missing[:5]).tolist()}. The lookup is from another build: rebuild with build-posting."
            )
    except BaseException:
        for handle in handles:
            handle.close()
        remove_bucket_files(folder)
        raise
    finally:
        for handle in handles:
            handle.close()

    counts = extractor.counts()
    result = Extraction(
        n=n,
        first_raw_id=int(lookup.raw_ids([0])[0]) if n else None,
        last_raw_id=int(lookup.raw_ids([n - 1])[0]) if n else None,
        bucket_width=width,
        bucket_files=paths,
        bucket_pairs=[int(x) for x in extractor.pairs],
        counts=counts,
        seconds=time.perf_counter() - start,
    )
    largest = max(result.bucket_pairs, default=0)
    logger.info(
        f"Extracted references for {p.name} in {result.seconds:,.1f} s; largest bucket {largest:,} pairs "
        f"({largest * PAIR.itemsize / 2**20:,.1f} MiB).\n{counts.summary()}"
    )
    return result
