"""compute-pagerank and verify-pagerank on the OpenAlex fixture (docs/pagerank.md §1.3, §2, §3.1).

The C++ tests break each score check one at a time; these cover the Python
side: the driver's reset and guards, the saved scores against an exact numpy
solve, the lookup check, the summary and the commands' exit codes. The graph
is built once per module and only read; each test writes its own scores.
"""

import argparse
import dataclasses
import shutil

import numpy as np
import pytest

from startorch import build_graph, compute_pagerank_profile, startorch_cpp, verify_pagerank_profile
from startorch.cli import cmd_compute_pagerank, cmd_verify_pagerank
from startorch.graph import pagerank as pagerank_module
from startorch.lexical.doc_id_lookup import DocIdLookup, LookupWriter

SF = startorch_cpp.score_format
CHECK_NAMES = ["files", "lookup", "values", "total", "report"]


@pytest.fixture(scope="module")
def module_graph(openalex_fixture, tmp_path_factory):
    """The fixture's profile, with its graph built once into a folder of its own."""
    root = tmp_path_factory.mktemp("scores_graph")
    p = dataclasses.replace(openalex_fixture.profile, graph_dir=root / "graph",
                            graph_partial_dir=root / "graph" / "partial", pagerank_dir=root / "unused")
    assert build_graph(p, bucket_count=4).ok
    return p


@pytest.fixture
def scores_profile(module_graph, tmp_path):
    """module_graph, writing its scores into tmp_path."""
    return dataclasses.replace(module_graph, pagerank_dir=tmp_path / "pagerank")


@pytest.fixture
def scored(scores_profile):
    """scores_profile with its scores computed, and the run."""
    result = compute_pagerank_profile(scores_profile)
    assert result.ok, result.verification.summary()
    return scores_profile, result


def read_scores(p) -> np.ndarray:
    return np.fromfile(p.pagerank_dir / SF.SCORES, dtype="<f4", offset=16)


# --- The scores ----------------------------------------------------------------

def test_saved_scores_match_numpy(scored, numpy_pagerank):
    p, result = scored
    meta = result.metadata
    d = p.pagerank_params["follow_prob"]
    x = numpy_pagerank(p.graph_dir, d)
    n = len(x)
    out = np.fromfile(p.graph_dir / "out_degree.bin", dtype="<u4", offset=16)

    a = read_scores(p)
    assert a.dtype == np.float32 and len(a) == n == meta.n
    # The run stopped at a change of at most 1e-10, so x is within that in L1.
    assert meta.n_alpha == pytest.approx(1 - d + d * x[out == 0].sum(), abs=1e-9)
    np.testing.assert_allclose(a, n * x - meta.n_alpha, rtol=1e-6, atol=n * 1e-10)
    assert a.sum() / n + meta.n_alpha == pytest.approx(1.0, abs=1e-6)

    positive = np.sort(a[a > 0])
    assert meta.nonzero == len(positive) == n - startorch_cpp.read_graph_metadata(p.graph_dir / "graph_meta.bin").uncited
    assert meta.kappa == positive[(len(positive) - 1) // 2], "the lower median of the non-zero scores"
    assert meta.max_score == a.max()


def test_metadata_records_the_run(scored, openalex_fixture):
    p, result = scored
    meta = result.metadata
    lookup = DocIdLookup(p.lookup_file)
    assert (meta.n, meta.first_raw_id, meta.last_raw_id) == (
        len(lookup), int(lookup.raw_ids([0])[0]), int(lookup.raw_ids([len(lookup) - 1])[0]))
    assert meta.follow_prob == p.pagerank_params["follow_prob"]
    assert meta.tolerance == p.pagerank_params["tolerance"]
    assert meta.max_iterations == p.pagerank_params["max_iterations"]
    assert 1 <= meta.iterations <= 35 and meta.final_change <= meta.tolerance
    stored = startorch_cpp.read_pagerank_metadata(p.pagerank_dir / SF.META_BIN)
    assert (stored.kappa, stored.nonzero, stored.iterations) == (meta.kappa, meta.nonzero, meta.iterations)
    rows = (p.pagerank_dir / SF.ITERATIONS).read_text().splitlines()
    assert rows[0] == startorch_cpp.ITERATIONS_CSV_HEADER and len(rows) == 1 + meta.iterations

    mapped = {raw_id: i for i, raw_id in enumerate(sorted(openalex_fixture.titles))}
    a = read_scores(p)
    assert a[mapped[openalex_fixture.cases["hub"]]] == a.max()
    assert a[mapped[openalex_fixture.cases["uncited"]]] == 0.0


def test_verification_runs_every_check(scored):
    _, result = scored
    assert [check.name for check in result.verification.checks] == CHECK_NAMES
    assert result.verification.summary().endswith("The scores are valid.")


def test_profile_settings_and_chunks_reach_the_run(scored, tmp_path, monkeypatch):
    p, _ = scored
    real, seen = startorch_cpp.compute_scores, {}

    def spy(graph_dir, out_dir, **kwargs):
        seen.update(kwargs)
        return real(graph_dir, out_dir, **kwargs)

    monkeypatch.setattr(startorch_cpp, "compute_scores", spy)
    other = dataclasses.replace(p, pagerank_dir=tmp_path / "other")
    assert compute_pagerank_profile(other, chunks=1).ok
    assert seen == {**p.pagerank_params, "chunks": 1}
    # The chunk count changes only the summation order.
    np.testing.assert_allclose(read_scores(other), read_scores(p), rtol=1e-6)


# --- The driver ----------------------------------------------------------------

def test_resets_the_old_scores_first(scores_profile, monkeypatch):
    p = scores_profile
    p.pagerank_dir.mkdir(parents=True)
    for name in (SF.META_BIN, SF.SCORES, SF.ITERATIONS):
        (p.pagerank_dir / name).write_text("old")
    other = p.pagerank_dir / "notes.txt"
    other.write_text("keep")

    def fails(*args, **kwargs):
        assert not (p.pagerank_dir / SF.META_BIN).exists(), "the metadata is gone before the run starts"
        raise RuntimeError("stopped")

    monkeypatch.setattr(startorch_cpp, "compute_scores", fails)
    with pytest.raises(RuntimeError, match="stopped"):
        compute_pagerank_profile(p)
    assert not any((p.pagerank_dir / name).exists() for name in (SF.META_BIN, SF.SCORES, SF.ITERATIONS))
    assert other.read_text() == "keep"


def test_a_run_that_does_not_converge_leaves_only_its_log(scores_profile):
    p = dataclasses.replace(scores_profile, pagerank_params={**scores_profile.pagerank_params, "max_iterations": 2})
    with pytest.raises(RuntimeError, match="did not converge in 2 iterations"):
        compute_pagerank_profile(p)
    assert sorted(path.name for path in p.pagerank_dir.iterdir()) == [SF.ITERATIONS]
    assert len((p.pagerank_dir / SF.ITERATIONS).read_text().splitlines()) == 3


def test_a_bad_parameter_fails(scores_profile):
    p = dataclasses.replace(scores_profile, pagerank_params={**scores_profile.pagerank_params, "follow_prob": 1.0})
    with pytest.raises(ValueError):
        compute_pagerank_profile(p)


def test_no_graph_fails_after_the_reset(scored, tmp_path):
    p, _ = scored
    p = dataclasses.replace(p, graph_dir=tmp_path / "no_graph")
    with pytest.raises(RuntimeError, match="build-graph"):
        compute_pagerank_profile(p)
    assert not (p.pagerank_dir / SF.META_BIN).exists() and not (p.pagerank_dir / SF.SCORES).exists()


@pytest.fixture
def own_lookup(scores_profile, tmp_path):
    """scores_profile, with a private copy of its lookup, safe to replace."""
    lookup = tmp_path / "lookup" / scores_profile.lookup_file.name
    lookup.parent.mkdir()
    shutil.copy(scores_profile.lookup_file, lookup)
    return dataclasses.replace(scores_profile, lookup_file=lookup)


def shift_lookup_ends(p):
    """Rewrites p's lookup with its first and last raw ids moved, keeping its size."""
    lookup = DocIdLookup(p.lookup_file)
    ids = lookup.raw_ids(np.arange(len(lookup))).tolist()
    del lookup
    shifted = [ids[0] - 1] + ids[1:-1] + [ids[-1] + 1]
    with LookupWriter(p.lookup_file, len(shifted)) as writer:
        writer.write(np.array(shifted, dtype=np.int64))


def test_a_graph_from_another_lookup_fails_before_the_run(own_lookup):
    shift_lookup_ends(own_lookup)
    with pytest.raises(RuntimeError, match="does not match the lookup"):
        compute_pagerank_profile(own_lookup)
    assert not (own_lookup.pagerank_dir / SF.ITERATIONS).exists(), "nothing ran"


def test_msmarco_profile_is_rejected_before_any_reset(fixture_index, tmp_path):
    p = dataclasses.replace(fixture_index, pagerank_dir=tmp_path / "pagerank")
    p.pagerank_dir.mkdir()
    (p.pagerank_dir / SF.META_BIN).write_text("old")
    with pytest.raises(ValueError, match="only OpenAlex"):
        compute_pagerank_profile(p)
    assert (p.pagerank_dir / SF.META_BIN).exists()


def test_build_graph_clears_computed_scores(scored, tmp_path):
    p, _ = scored
    rebuilt = dataclasses.replace(p, graph_dir=tmp_path / "graph", graph_partial_dir=tmp_path / "graph" / "partial")
    assert build_graph(rebuilt, bucket_count=4).ok
    assert not any(p.pagerank_dir.iterdir()), "every score file is gone, iterations.csv included"


# --- verify_pagerank_profile -----------------------------------------------------

def test_scores_from_another_lookup_fail_the_lookup_check(scored, tmp_path):
    p, _ = scored
    lookup = tmp_path / "lookup" / p.lookup_file.name
    lookup.parent.mkdir()
    shutil.copy(p.lookup_file, lookup)
    p = dataclasses.replace(p, lookup_file=lookup)
    shift_lookup_ends(p)
    result = verify_pagerank_profile(p)
    check = result.checks[1]
    assert not result.ok and check.name == "lookup" and check.failures == 2
    assert "the scores were computed with" in check.examples[0]
    assert check.examples[1].endswith("Run build-graph, then compute-pagerank.")


def test_scores_that_do_not_load_are_reported(scored):
    p, _ = scored
    (p.pagerank_dir / SF.SCORES).unlink()
    result = verify_pagerank_profile(p)
    assert not result.ok and not result.report.loaded
    assert [check.name for check in result.checks] == ["files"]
    assert "nothing else was checked" in result.summary()


def test_a_broken_score_is_named(scored):
    p, _ = scored
    a = read_scores(p)
    zero = int(np.flatnonzero(a == 0)[0])
    data = bytearray((p.pagerank_dir / SF.SCORES).read_bytes())
    data[16 + 4 * zero: 20 + 4 * zero] = np.float32(np.nan).tobytes()
    (p.pagerank_dir / SF.SCORES).write_bytes(bytes(data))
    result = verify_pagerank_profile(p)
    assert [check.failures for check in result.checks] == [0, 0, 1, 0, 0]
    summary = result.summary()
    assert f"paper {zero}: a = nan" in summary
    assert summary.endswith("The scores have problems: 1 of 5 checks failed.")


# --- Commands ------------------------------------------------------------------

def args_for(p):
    return argparse.Namespace(profile=p.name)


def test_commands_exit_codes(scores_profile, monkeypatch, capsys):
    monkeypatch.setattr("startorch.cli.profile", lambda name: scores_profile)
    cmd_compute_pagerank(args_for(scores_profile))
    out = capsys.readouterr().out
    assert "with a > 0" in out and out.rstrip().endswith("The scores are valid.")

    cmd_verify_pagerank(args_for(scores_profile))
    assert capsys.readouterr().out.rstrip().endswith("The scores are valid.")

    (scores_profile.pagerank_dir / SF.META_BIN).unlink()
    with pytest.raises(SystemExit) as exit_info:
        cmd_verify_pagerank(args_for(scores_profile))
    assert exit_info.value.code == 1
    assert "FAILED  files" in capsys.readouterr().out


def test_compute_pagerank_command_exits_1_when_invalid(scores_profile, monkeypatch):
    monkeypatch.setattr("startorch.cli.profile", lambda name: scores_profile)
    real = pagerank_module.compute_pagerank_profile

    def compute_then_break(p):
        result = real(p)
        (p.pagerank_dir / SF.SCORES).unlink()
        return dataclasses.replace(result, verification=verify_pagerank_profile(p))

    monkeypatch.setattr("startorch.cli.compute_pagerank_profile", compute_then_break)
    with pytest.raises(SystemExit) as exit_info:
        cmd_compute_pagerank(args_for(scores_profile))
    assert exit_info.value.code == 1
