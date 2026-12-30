"""PageRank called from Python, on the OpenAlex fixture's graph (docs/pagerank.md §1.2).

The C++ tests check the power method against exact answers on random graphs.
These check the seam: the binding, the zero-copy scores, and the fixture's
graph end to end, against a dense numpy solve.
"""

import dataclasses
import math

import numpy as np
import pytest

from startorch import build_graph, startorch_cpp

GF = startorch_cpp.graph_format


@pytest.fixture(scope="module")
def fixture_graph(openalex_fixture, tmp_path_factory):
    """The OpenAlex fixture's graph, built into its own folder."""
    root = tmp_path_factory.mktemp("pagerank_graph")
    p = dataclasses.replace(openalex_fixture.profile, graph_dir=root / "graph",
                            graph_partial_dir=root / "graph" / "partial", pagerank_dir=root / "pagerank")
    assert build_graph(p, bucket_count=4).ok
    return p


def numpy_pagerank(graph_dir, d: float) -> np.ndarray:
    """Solves (I - d·S) x = (1 - d)/n with numpy, S following citations and spreading dangling papers' scores."""
    offsets = np.fromfile(graph_dir / GF.OFFSETS, dtype="<u8", offset=16)
    sources = np.fromfile(graph_dir / GF.SOURCES, dtype="<u4", offset=16)
    out = np.fromfile(graph_dir / GF.OUT_DEGREE, dtype="<u4", offset=16).astype(np.float64)
    n = len(out)
    S = np.zeros((n, n))
    cited = np.repeat(np.arange(n), np.diff(offsets).astype(np.int64))
    S[cited, sources] = 1.0 / out[sources]
    S[:, out == 0] = 1.0 / n
    return np.linalg.solve(np.eye(n) - d * S, np.full(n, (1 - d) / n))


def test_matches_numpy(fixture_graph):
    for d in (0.5, 0.85):
        r = startorch_cpp.compute_pagerank(fixture_graph.graph_dir, follow_prob=d, tolerance=1e-14,
                                           max_iterations=500, threads=2)
        np.testing.assert_allclose(r.s + r.alpha, numpy_pagerank(fixture_graph.graph_dir, d), rtol=0, atol=1e-13)
        assert math.isclose(r.s.sum() + len(r.s) * r.alpha, 1.0, abs_tol=1e-12)


def test_fixture_cases_rank_as_expected(openalex_fixture, fixture_graph):
    r = startorch_cpp.compute_pagerank(fixture_graph.graph_dir)
    mapped = {raw_id: i for i, raw_id in enumerate(sorted(openalex_fixture.titles))}
    case = {name: mapped[raw_id] for name, raw_id in openalex_fixture.cases.items()}
    assert r.s[case["hub"]] == r.s.max(), "the most-cited work has the highest score"
    assert r.s[case["uncited"]] == 0.0, "an uncited work gets only alpha"
    assert r.s[case["large_id"]] > 0.0


def test_scores_are_a_read_only_view_that_outlives_the_result(fixture_graph):
    r = startorch_cpp.compute_pagerank(fixture_graph.graph_dir)
    s = r.s
    assert s.dtype == np.float64 and not s.flags.owndata and not s.flags.writeable
    expected = s.copy()
    del r
    np.testing.assert_array_equal(s, expected)
    with pytest.raises(ValueError):
        s[0] = 1.0


def test_same_bits_for_any_thread_count(fixture_graph):
    one = startorch_cpp.compute_pagerank(fixture_graph.graph_dir, threads=1, chunks=7)
    many = startorch_cpp.compute_pagerank(fixture_graph.graph_dir, threads=5, chunks=7)
    assert one.s.tobytes() == many.s.tobytes() and one.alpha == many.alpha


def test_history_and_csv(fixture_graph, tmp_path):
    csv = tmp_path / "pagerank" / startorch_cpp.score_format.ITERATIONS
    r = startorch_cpp.compute_pagerank(fixture_graph.graph_dir, csv_path=csv)
    lines = csv.read_text().splitlines()
    assert lines[0] == startorch_cpp.ITERATIONS_CSV_HEADER
    assert len(lines) == r.iterations + 1 == len(r.history) + 1
    assert [it.iteration for it in r.history] == list(range(1, r.iterations + 1))
    assert math.isnan(r.history[0].ratio)
    # The run's contraction rule: at most follow_prob times the previous change,
    # apart from rounding, which shows in the ratio once the change is ~1e-10.
    for prev, it in zip(r.history, r.history[1:]):
        assert it.l1_change <= 0.5 * prev.l1_change * (1 + 1e-9) + 1e-14, it.iteration
    assert r.final_change == r.history[-1].l1_change <= 1e-10
    assert float(lines[-1].split(",")[1]) == r.final_change


def test_errors(fixture_graph, tmp_path):
    with pytest.raises(ValueError, match="follow_prob"):
        startorch_cpp.compute_pagerank(fixture_graph.graph_dir, follow_prob=1.0)
    with pytest.raises(RuntimeError, match="did not converge in 1 iterations"):
        startorch_cpp.compute_pagerank(fixture_graph.graph_dir, max_iterations=1)
    with pytest.raises(RuntimeError, match="Run build-graph"):
        startorch_cpp.compute_pagerank(tmp_path / "no_graph")
