"""Clears a profile's graph and PageRank files before a build (docs/pagerank.md decision 14).

Each command starts by clearing everything it and the later steps produce:

- reset_graph, the first step of build-graph: the graph, its bucket files, and
  the PageRank scores, which are computed from the graph.
- reset_pagerank, the first step of compute-pagerank: the scores.

Metadata goes first (graph_meta.bin, then pagerank_meta.bin), so a reset or a
build that stops at any point never leaves a graph or scores that look
finished.

Files are removed by name, never as a whole folder, so a wrong path in the
config cannot delete anything else. Other files in the folders are left alone
and logged. The names come from the C++ build (graph_format, score_format),
the module that writes the files.

Typical usage example:

    removed = reset_graph(profile("math-en"))
"""

from pathlib import Path

from startorch._native import startorch_cpp
from startorch.graph.extract import BUCKET_PREFIX
from startorch.utils.logger import get_logger
from startorch.utils.paths import Profile

logger = get_logger(__name__)

GF = startorch_cpp.graph_format
SF = startorch_cpp.score_format


def _with_tmp(folder: Path, names: list[str]) -> list[Path]:
    """Each name in folder, followed by its temporary name (name + TMP_SUFFIX)."""
    return [path for name in names for path in (folder / name, folder / (name + SF.TMP_SUFFIX))]


def graph_files(p: Profile) -> list[Path]:
    """Every file build_csc writes, graph_meta.bin first."""
    return _with_tmp(p.graph_dir, [GF.META_BIN, GF.META_TXT, GF.OFFSETS, GF.SOURCES, GF.OUT_DEGREE])


def pagerank_files(p: Profile) -> list[Path]:
    """Every file compute-pagerank writes, pagerank_meta.bin first."""
    return _with_tmp(p.pagerank_dir, [SF.META_BIN, SF.META_TXT, SF.SCORES, SF.ITERATIONS])


def bucket_files(p: Profile) -> list[Path]:
    """The bucket files extraction left in the partial folder."""
    folder = p.graph_partial_dir
    return sorted(folder.glob(f"{BUCKET_PREFIX}*.bin")) if folder.is_dir() else []


def _remove(paths: list[Path]) -> list[Path]:
    removed = []
    for path in paths:
        if path.is_file() or path.is_symlink():
            path.unlink()
            removed.append(path)
    return removed


def _log_others(folder: Path, ours: set[Path]) -> None:
    """Logs files in folder that no reset removes, so they are visible, not deleted."""
    if not folder.is_dir():
        return
    others = sorted(path.name for path in folder.iterdir() if path not in ours and path.is_file())
    if others:
        logger.info(f"Left {len(others)} other files in {folder}: {', '.join(others[:10])}"
                    f"{', ...' if len(others) > 10 else ''}")


def remove_bucket_files(p: Profile) -> list[Path]:
    """Removes the bucket files, then the partial folder if that leaves it empty.

    Returns:
        The files removed.
    """
    removed = _remove(bucket_files(p))
    folder = p.graph_partial_dir
    if folder.is_dir() and not any(folder.iterdir()):
        folder.rmdir()
    return removed


def reset_pagerank(p: Profile) -> list[Path]:
    """Removes every PageRank file of the profile, pagerank_meta.bin first.

    Returns:
        The files removed, in the order they were removed.
    """
    removed = _remove(pagerank_files(p))
    _log_others(p.pagerank_dir, set(pagerank_files(p)))
    if removed:
        logger.info(f"Removed {len(removed)} PageRank files in {p.pagerank_dir}.")
    return removed


def reset_graph(p: Profile) -> list[Path]:
    """Removes the profile's graph, its bucket files and its PageRank scores.

    Order: graph_meta.bin, pagerank_meta.bin, the other graph files, the other
    PageRank files, then the bucket files.

    Returns:
        The files removed, in the order they were removed.
    """
    graph, scores = graph_files(p), pagerank_files(p)
    removed = _remove(graph[:1] + scores[:1] + graph[1:] + scores[1:])
    removed += remove_bucket_files(p)
    _log_others(p.graph_dir, set(graph))
    _log_others(p.pagerank_dir, set(scores))
    if removed:
        logger.info(f"Removed {len(removed)} graph, bucket and PageRank files of {p.name}.")
    return removed
