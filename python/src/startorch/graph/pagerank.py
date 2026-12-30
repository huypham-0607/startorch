"""Computes a profile's PageRank scores, end to end (docs/pagerank.md §1.2, §1.3, §2).

1. reset_pagerank: clear the old scores, pagerank_meta.bin first.
2. Check that a finished graph exists, and that it was built from the
   profile's current doc-id lookup (decision 3); either failure raises
   before any work.
3. startorch_cpp.compute_scores (C++): the power method, logged to
   iterations.csv, then pagerank.bin and its metadata last. A run that fails a
   check or reaches the iteration cap raises, leaving only iterations.csv.
4. verify_pagerank_profile: every score check, and the lookup check. Scores
   that fail are kept for inspection and reported, not raised.

The settings come from the profile's pagerank_params ([pagerank] in
project-config.toml). Run a large profile in its own capped scope (decision
12: 16 GB for full-en).

Typical usage example:

    result = compute_pagerank_profile(profile("math-en"))
    print(result.verification.summary())
"""

import time
from dataclasses import dataclass

from startorch._native import startorch_cpp
from startorch.graph.reset import reset_pagerank
from startorch.graph.verify import PageRankVerification, check_lookup_ids, verify_pagerank_profile
from startorch.utils.logger import get_logger
from startorch.utils.paths import Profile

logger = get_logger(__name__)


@dataclass(frozen=True)
class PageRankRun:
    """What compute_pagerank_profile did.

    Attributes:
        metadata: The score metadata, as compute_scores wrote it.
        verification: Every check on the saved scores.
        compute_seconds: How long the C++ run took, saving included.
        seconds: How long the whole command took, verification included.
    """
    metadata: startorch_cpp.PageRankMetadata
    verification: PageRankVerification
    compute_seconds: float
    seconds: float

    @property
    def ok(self) -> bool:
        return self.verification.ok


def compute_pagerank_profile(p: Profile, chunks: int | None = None) -> PageRankRun:
    """Resets, computes, saves and verifies a profile's PageRank scores.

    Args:
        p: An OpenAlex profile whose graph is built (build-graph).
        chunks: Work chunks per pass; None for the C++ default. Changes only
            the summation order, so only the last bits.

    Returns:
        The metadata and the verification. Scores that fail verification are
        returned, not raised: check result.ok.

    Raises:
        ValueError: If the profile is not OpenAlex (nothing is removed), or a
            PageRank parameter is out of range.
        RuntimeError: If the graph is missing or unfinished, was built from
            another lookup, is corrupt, or the run fails a check or does not
            converge within max_iterations.
    """
    if p.kind != "openalex":
        raise ValueError(f"Profile {p.name} is {p.kind}; only OpenAlex profiles have a citation graph.")
    start = time.perf_counter()
    reset_pagerank(p)

    graph_meta = startorch_cpp.read_graph_metadata(p.graph_dir / startorch_cpp.graph_format.META_BIN)
    lookup = check_lookup_ids(p.lookup_file, graph_meta)
    if not lookup.ok:
        raise RuntimeError(f"The graph in {p.graph_dir} does not match the lookup {p.lookup_file}: "
                           + "; ".join(lookup.examples))

    params = dict(p.pagerank_params)
    if chunks is not None:
        params["chunks"] = chunks
    logger.info(f"Computing PageRank for {p.name}: {graph_meta.n:,} papers, {graph_meta.m:,} edges, "
                + ", ".join(f"{key} {value}" for key, value in params.items()) + ".")
    compute_start = time.perf_counter()
    metadata = startorch_cpp.compute_scores(p.graph_dir, p.pagerank_dir, **params)
    compute_seconds = time.perf_counter() - compute_start

    verification = verify_pagerank_profile(p)
    if not verification.ok:
        logger.error(f"The scores in {p.pagerank_dir} failed verification.")
    result = PageRankRun(metadata, verification, compute_seconds, time.perf_counter() - start)
    logger.info(
        f"Computed PageRank for {p.name} in {result.seconds:,.1f} s (run and save {compute_seconds:,.1f} s, "
        f"verification {verification.report.seconds:,.1f} s): {metadata.iterations} iterations, "
        f"{metadata.nonzero:,} papers with a > 0."
    )
    return result
