"""Builds a profile's citation graph, end to end (docs/pagerank.md §1.1, §2).

1. reset_graph: clear the graph, the bucket files and the PageRank scores.
2. extract_references (Python): read, map and clean every reference into
   bucket files.
3. startorch_cpp.build_csc (C++): sort the buckets into the CSC files, with
   graph_meta.bin last.
4. verify_graph_profile: every graph check, and the lookup check.
5. If the graph is valid, delete the bucket files. If not, keep them for
   debugging; the next build clears them.

Run a large profile in its own capped scope (decision 12: 8 GB for full-en).
After a build, run compute-pagerank: the reset removed the old scores.

Typical usage example:

    result = build_graph(profile("math-en"))
    print(result.verification.summary())
"""

import dataclasses
import time
from dataclasses import dataclass

from startorch._native import startorch_cpp
from startorch.graph.extract import (
    DEFAULT_BATCH_ROWS, DEFAULT_BUCKET_COUNT, PAIR, Extraction, extract_references,
)
from startorch.graph.reset import remove_bucket_files, reset_graph
from startorch.graph.verify import GraphVerification, verify_graph_profile
from startorch.utils.logger import get_logger
from startorch.utils.paths import Profile

logger = get_logger(__name__)


@dataclass(frozen=True)
class GraphBuild:
    """What build_graph did.

    Attributes:
        extraction: The bucket files and what was read, kept and dropped.
        metadata: The graph's metadata, as build_csc wrote it.
        verification: Every check on the finished graph.
        csc_seconds: How long the C++ build took.
        seconds: How long the whole build took, verification included.
    """
    extraction: Extraction
    metadata: startorch_cpp.GraphMetadata
    verification: GraphVerification
    csc_seconds: float
    seconds: float

    @property
    def ok(self) -> bool:
        return self.verification.ok


def bucket_report(extraction: Extraction) -> str:
    """Summarizes the bucket files' sizes: the largest sets the C++ build's memory."""
    pairs = extraction.bucket_pairs
    mib = lambda count: count * PAIR.itemsize / 2**20
    largest = max(range(len(pairs)), key=pairs.__getitem__)
    return (
        f"{len(pairs)} bucket files of {extraction.bucket_width:,} ids, {mib(sum(pairs)):,.1f} MiB in all: "
        f"largest #{largest} {pairs[largest]:,} pairs ({mib(pairs[largest]):,.1f} MiB), "
        f"smallest {min(pairs):,}, mean {sum(pairs) / len(pairs):,.0f}, {pairs.count(0)} empty."
    )


def build_graph(
    p: Profile,
    bucket_count: int = DEFAULT_BUCKET_COUNT,
    batch_rows: int = DEFAULT_BATCH_ROWS,
    max_bucket_bytes: int = startorch_cpp.graph_format.DEFAULT_MAX_BUCKET_BYTES,
) -> GraphBuild:
    """Resets, extracts, builds and verifies a profile's citation graph.

    Args:
        p: An OpenAlex profile whose doc-id lookup is built (build-posting).
        bucket_count: The most bucket files extraction writes.
        batch_rows: Works extraction reads and cleans at a time.
        max_bucket_bytes: The largest bucket file the C++ build accepts.

    Returns:
        What was extracted, the metadata, and the verification. A graph that
        fails verification is returned, not raised: check result.ok.

    Raises:
        ValueError: If the profile is not OpenAlex (nothing is removed), or
            extraction or the C++ build rejects its input.
        RuntimeError: If a bucket file holds a pair only an extraction bug
            could produce, or a file cannot be read or written.
    """
    if p.kind != "openalex":
        raise ValueError(f"Profile {p.name} is {p.kind}; only OpenAlex profiles have a citation graph.")
    start = time.perf_counter()
    reset_graph(p)

    extraction = extract_references(p, bucket_count=bucket_count, batch_rows=batch_rows)
    logger.info(bucket_report(extraction))

    csc_start = time.perf_counter()
    metadata = startorch_cpp.build_csc(
        p.graph_dir, extraction.bucket_files, extraction.bucket_width, extraction.n,
        extraction.first_raw_id, extraction.last_raw_id,
        **dataclasses.asdict(extraction.counts), max_bucket_bytes=max_bucket_bytes,
    )
    csc_seconds = time.perf_counter() - csc_start

    verification = verify_graph_profile(p)
    if verification.ok:
        removed = remove_bucket_files(p)
        logger.info(f"The graph is valid; removed its {len(removed)} bucket files.")
    else:
        logger.error(f"The graph failed verification; its bucket files stay in {p.graph_partial_dir}.")

    result = GraphBuild(extraction, metadata, verification, csc_seconds, time.perf_counter() - start)
    logger.info(
        f"Built the graph of {p.name} in {result.seconds:,.1f} s (extraction {extraction.seconds:,.1f} s, "
        f"CSC {csc_seconds:,.1f} s, verification {verification.report.seconds:,.1f} s): "
        f"{metadata.n:,} papers, {metadata.m:,} edges."
    )
    return result
