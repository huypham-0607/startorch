"""Verifies a profile's citation graph: the C++ checks, plus the doc-id lookup.

startorch_cpp.verify_graph checks the graph files (docs/pagerank.md §3.1). C++
never opens the lookup, so its check runs here: the lookup must open, hold n
papers, and start and end with the raw ids graph_meta.bin recorded, or the
graph's mapped ids belong to another build (decision 3). build-graph runs it;
run verify-graph again after every copy to another machine.

Typical usage example:

    result = verify_graph_profile(profile("math-en"))
    print(result.summary())
"""

from dataclasses import dataclass
from pathlib import Path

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


def check_lookup_ids(lookup_file: Path, meta: startorch_cpp.GraphMetadata) -> Check:
    """Checks that the lookup is the one the graph was built from: n and its first and last raw ids.

    Args:
        lookup_file: The profile's doc-id lookup.
        meta: The graph's metadata.

    Returns:
        The lookup check, failed once per mismatch, or once if the lookup does not open.
    """
    name, description = "lookup", "The doc-id lookup has the graph's n and first and last raw ids"
    try:
        lookup = DocIdLookup(lookup_file)
    except (OSError, ValueError) as e:
        return Check(name, description, 1, [f"{lookup_file}: {e}"])
    if len(lookup) != meta.n:
        return Check(name, description, 1, [
            f"{lookup_file} holds {len(lookup):,} papers, but the graph has {meta.n:,}: "
            f"they are from different builds. Run build-graph."
        ])
    first, last = (int(x) for x in lookup.raw_ids([0, meta.n - 1]))
    problems = [
        f"the lookup's {which} raw id is {got}, but the graph was built with {want}"
        for which, got, want in (("first", first, meta.first_raw_id), ("last", last, meta.last_raw_id))
        if got != want
    ]
    if problems:
        problems[-1] += ": they are from different builds. Run build-graph."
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
