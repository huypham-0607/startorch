"""Verifies a profile's citation graph and PageRank scores: the C++ checks, plus the doc-id lookup.

startorch_cpp.verify_graph and verify_pagerank check the files (docs/pagerank.md
§3.1). C++ never opens the lookup, so its check runs here: the lookup must
open, hold n papers, and start and end with the raw ids the metadata recorded,
or the mapped ids belong to another build (decision 3). build-graph and
compute-pagerank run these; run verify-graph and verify-pagerank again after
every copy to another machine. verify-pagerank needs no graph, so it also runs
on a server.

Typical usage example:

    result = verify_graph_profile(profile("math-en"))
    print(result.summary())
"""

from dataclasses import dataclass
from pathlib import Path
from typing import Protocol

from startorch._native import startorch_cpp
from startorch.lexical.doc_id_lookup import DocIdLookup
from startorch.utils.checks import Check, check_lines
from startorch.utils.paths import Profile


@dataclass(frozen=True)
class GraphVerification:
    """Everything verify_graph_profile found.

    Attributes:
        graph_dir: The graph folder.
        report: The C++ report on the graph files.
        checks: Every check that ran, in §3.1's order: files, lookup, then the
            other C++ checks.
    """
    graph_dir: Path
    report: startorch_cpp.GraphVerifyReport
    checks: list[Check]

    @property
    def ok(self) -> bool:
        return self.report.loaded and all(check.ok for check in self.checks)

    def summary(self) -> str:
        """Returns the result as text, one line per check, failures with examples."""
        r = self.report
        lines = [f"Graph {self.graph_dir}"]
        if r.loaded:
            m = r.metadata
            lines.append(
                f"  {m.n:,} papers, {m.m:,} edges, {m.dangling:,} dangling, {m.uncited:,} uncited; "
                f"checked in {r.seconds:.1f} s"
            )
        lines += check_lines(self.checks)
        names = [check.name for check in self.checks]
        if not r.loaded:
            lines.append("  The graph did not load, so nothing else was checked.")
        elif "sources" not in names:
            lines.append("  The offsets are broken, so the checks that read each paper's range did not run.")
        failed = sum(not check.ok for check in self.checks)
        lines.append("The graph is valid." if self.ok else f"The graph has problems: {failed} of {len(self.checks)} checks failed.")
        return "\n".join(lines)


class LookupIds(Protocol):
    """The fields a graph's or the scores' metadata records about its lookup."""
    @property
    def n(self) -> int: ...
    @property
    def first_raw_id(self) -> int: ...
    @property
    def last_raw_id(self) -> int: ...


@dataclass(frozen=True)
class _Owner:
    """How the lookup check's messages name what the metadata belongs to."""
    possessive: str   # "the graph's"
    has: str          # "the graph has"
    built: str        # "the graph was built"
    fix: str          # what to run when the lookup differs


_GRAPH = _Owner("the graph's", "the graph has", "the graph was built", "Run build-graph.")
_SCORES = _Owner("the scores'", "the scores have", "the scores were computed",
                 "Run build-graph, then compute-pagerank.")


def check_lookup_ids(lookup_file: Path, meta: LookupIds, owner: _Owner = _GRAPH) -> Check:
    """Checks that the lookup is the one the files were built from: n and its first and last raw ids.

    Args:
        lookup_file: The profile's doc-id lookup.
        meta: The graph's or the scores' metadata.
        owner: What meta belongs to, for the messages.

    Returns:
        The lookup check, failed once per mismatch, or once if the lookup does not open.
    """
    name, description = "lookup", f"The doc-id lookup has {owner.possessive} n and first and last raw ids"
    try:
        lookup = DocIdLookup(lookup_file)
    except (OSError, ValueError) as e:
        return Check(name, description, 1, [f"{lookup_file}: {e}"])
    if len(lookup) != meta.n:
        return Check(name, description, 1, [
            f"{lookup_file} holds {len(lookup):,} papers, but {owner.has} {meta.n:,}: "
            f"they are from different builds. {owner.fix}"
        ])
    first, last = (int(x) for x in lookup.raw_ids([0, meta.n - 1]))
    problems = [
        f"the lookup's {which} raw id is {got}, but {owner.built} with {want}"
        for which, got, want in (("first", first, meta.first_raw_id), ("last", last, meta.last_raw_id))
        if got != want
    ]
    if problems:
        problems[-1] += f": they are from different builds. {owner.fix}"
    return Check(name, description, len(problems), problems)


def verify_graph_profile(p: Profile) -> GraphVerification:
    """Verifies a profile's graph files and checks them against its doc-id lookup.

    Args:
        p: The profile whose graph to check.

    Returns:
        Every check's outcome. A broken graph is reported, never raised.
    """
    report = startorch_cpp.verify_graph(p.graph_dir)
    checks = [Check.from_cpp(c) for c in report.checks]
    if report.loaded:
        checks.insert(1, check_lookup_ids(p.lookup_file, report.metadata))
    return GraphVerification(p.graph_dir, report, checks)


@dataclass(frozen=True)
class PageRankVerification:
    """Everything verify_pagerank_profile found.

    Attributes:
        pagerank_dir: The PageRank folder.
        report: The C++ report on the score files.
        checks: Every check that ran, in §3.1's order: files, lookup, then the
            other C++ checks.
    """
    pagerank_dir: Path
    report: startorch_cpp.ScoreVerifyReport
    checks: list[Check]

    @property
    def ok(self) -> bool:
        return self.report.loaded and all(check.ok for check in self.checks)

    def summary(self) -> str:
        """Returns the result as text, one line per check, failures with examples."""
        r = self.report
        lines = [f"PageRank scores {self.pagerank_dir}"]
        if r.loaded:
            m = r.metadata
            lines.append(
                f"  {m.n:,} papers, {m.nonzero:,} with a > 0; {m.iterations} iterations to a change of "
                f"{m.final_change:.3g}; n*alpha {m.n_alpha:.6f}, kappa {m.kappa:.6g}, largest a {m.max_score:,.6g}; "
                f"checked in {r.seconds:.1f} s"
            )
        lines += check_lines(self.checks)
        if not r.loaded:
            lines.append("  The scores did not load, so nothing else was checked.")
        failed = sum(not check.ok for check in self.checks)
        lines.append("The scores are valid." if self.ok
                     else f"The scores have problems: {failed} of {len(self.checks)} checks failed.")
        return "\n".join(lines)


def verify_pagerank_profile(p: Profile) -> PageRankVerification:
    """Verifies a profile's PageRank score files and checks them against its doc-id lookup.

    Needs no graph, so it also runs on a server that has only the index and
    the scores.

    Args:
        p: The profile whose scores to check.

    Returns:
        Every check's outcome. Broken scores are reported, never raised.
    """
    report = startorch_cpp.verify_pagerank(p.pagerank_dir)
    checks = [Check.from_cpp(c) for c in report.checks]
    if report.loaded:
        checks.insert(1, check_lookup_ids(p.lookup_file, report.metadata, _SCORES))
    return PageRankVerification(p.pagerank_dir, report, checks)
