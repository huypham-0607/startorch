"""build-graph and verify-graph on the OpenAlex fixture (docs/pagerank.md §1.1, §2, §3.1).

The C++ tests break each graph check one at a time; these cover the Python
side: the resets (decision 14), the lookup check, the driver, the summary and
the commands' exit codes. Each test builds into its own folders; the session
fixture's index and lookup are only read.
"""

import argparse
import dataclasses
import shutil

import numpy as np
import pytest

from startorch import build_graph, startorch_cpp, verify_graph_profile
from startorch.cli import cmd_build_graph, cmd_verify_graph
from startorch.graph import build_graph as build_graph_module
from startorch.graph.reset import graph_files, pagerank_files, reset_graph, reset_pagerank
from startorch.lexical.doc_id_lookup import DocIdLookup, LookupWriter

GF = startorch_cpp.graph_format
SF = startorch_cpp.score_format
CHECK_NAMES = ["files", "lookup", "offsets", "sources", "out-degrees", "report"]


@pytest.fixture
def graph_profile(openalex_fixture, tmp_path):
    """The fixture's profile, with its graph, bucket and PageRank folders in tmp_path."""
    return dataclasses.replace(
        openalex_fixture.profile,
        graph_dir=tmp_path / "graph",
        graph_partial_dir=tmp_path / "graph" / "partial",
        pagerank_dir=tmp_path / "pagerank",
    )


@pytest.fixture
def built(graph_profile):
    """graph_profile with its graph built."""
    result = build_graph(graph_profile, bucket_count=4)
    assert result.ok, result.verification.summary()
    return graph_profile


def touch(path, text="x"):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)
    return path


def fill_every_file(p):
    """Writes a stand-in for every graph, bucket and PageRank file, temporary names included."""
    for path in graph_files(p) + pagerank_files(p):
        touch(path)
    return [touch(p.graph_partial_dir / f"bucket_{i:04d}.bin") for i in range(3)]


# --- Resets --------------------------------------------------------------------

def test_reset_graph_removes_everything_downstream_metadata_first(graph_profile):
    p = graph_profile
    buckets = fill_every_file(p)
    removed = reset_graph(p)
    assert removed[:2] == [p.graph_dir / GF.META_BIN, p.pagerank_dir / SF.META_BIN]
    assert set(removed) == set(graph_files(p) + pagerank_files(p) + buckets)
    assert not p.graph_partial_dir.exists(), "an empty partial folder is removed"
    assert p.graph_dir.is_dir() and p.pagerank_dir.is_dir(), "folders themselves stay"


def test_resets_leave_other_files(graph_profile):
    p = graph_profile
    fill_every_file(p)
    others = [touch(p.graph_dir / "notes.txt"), touch(p.graph_partial_dir / "keep.bin"),
              touch(p.pagerank_dir / "old_run.csv")]
    reset_graph(p)
    assert all(path.exists() for path in others)
    assert p.graph_partial_dir.is_dir(), "a partial folder with other files stays"


def test_reset_pagerank_leaves_the_graph(graph_profile):
    p = graph_profile
    buckets = fill_every_file(p)
    removed = reset_pagerank(p)
    assert removed[0] == p.pagerank_dir / SF.META_BIN
    assert set(removed) == set(pagerank_files(p))
    assert all(path.exists() for path in graph_files(p) + buckets)


def test_reset_of_nothing_is_fine(graph_profile):
    assert reset_graph(graph_profile) == [] and reset_pagerank(graph_profile) == []


# --- build_graph ---------------------------------------------------------------

def test_build_writes_a_valid_graph_and_removes_the_buckets(graph_profile):
    p = graph_profile
    result = build_graph(p, bucket_count=4)
    assert result.ok
    assert [check.name for check in result.verification.checks] == CHECK_NAMES
    for name in (GF.META_BIN, GF.META_TXT, GF.OFFSETS, GF.SOURCES, GF.OUT_DEGREE):
        assert (p.graph_dir / name).is_file(), name
    assert not p.graph_partial_dir.exists(), "bucket files are removed once the graph is valid"
    assert result.metadata.m == result.extraction.counts.edges > 0
    assert result.verification.summary().endswith("The graph is valid.")


def test_build_clears_the_scores(graph_profile):
    p = graph_profile
    scores = [touch(path) for path in pagerank_files(p)]
    build_graph(p, bucket_count=4)
    assert not any(path.exists() for path in scores)


def test_rebuild_leaves_no_leftovers(built):
    p = built
    touch(p.graph_dir / (GF.META_BIN + SF.TMP_SUFFIX))
    touch(p.graph_partial_dir / "bucket_0099.bin")
    before = (p.graph_dir / GF.SOURCES).read_bytes()
    assert build_graph(p, bucket_count=2).ok
    assert (p.graph_dir / GF.SOURCES).read_bytes() == before, "the bucket count does not change the graph"
    assert not (p.graph_dir / (GF.META_BIN + SF.TMP_SUFFIX)).exists()
    assert not p.graph_partial_dir.exists()


def test_interrupted_build_leaves_no_metadata(built, monkeypatch):
    def interrupted(*args, **kwargs):
        raise KeyboardInterrupt
    monkeypatch.setattr(build_graph_module, "extract_references", interrupted)
    with pytest.raises(KeyboardInterrupt):
        build_graph(built, bucket_count=4)
    assert not (built.graph_dir / GF.META_BIN).exists()


def test_invalid_graph_keeps_the_buckets(graph_profile, monkeypatch):
    real_verify = build_graph_module.verify_graph_profile

    def verify_after_breaking(p):
        out_degree = p.graph_dir / GF.OUT_DEGREE
        values = np.fromfile(out_degree, dtype="<u4", offset=16)
        values[0] += 1
        out_degree.write_bytes(out_degree.read_bytes()[:16] + values.tobytes())
        return real_verify(p)

    monkeypatch.setattr(build_graph_module, "verify_graph_profile", verify_after_breaking)
    result = build_graph(graph_profile, bucket_count=4)
    assert not result.ok
    assert [check.name for check in result.verification.checks if not check.ok] == ["out-degrees"]
    assert len(list(graph_profile.graph_partial_dir.glob("bucket_*.bin"))) == 4


def test_msmarco_profile_is_rejected_before_any_reset(fixture_index, tmp_path):
    p = dataclasses.replace(fixture_index, graph_dir=tmp_path / "graph", pagerank_dir=tmp_path / "pagerank")
    meta = touch(p.graph_dir / GF.META_BIN)
    with pytest.raises(ValueError, match="only OpenAlex profiles"):
        build_graph(p)
    assert meta.exists()


# --- verify_graph_profile ------------------------------------------------------

@pytest.fixture
def own_lookup(built, tmp_path):
    """built, with a private copy of its lookup, safe to replace."""
    lookup = tmp_path / "lookup" / built.lookup_file.name
    lookup.parent.mkdir()
    shutil.copy(built.lookup_file, lookup)
    return dataclasses.replace(built, lookup_file=lookup)


def write_lookup(path, raw_ids):
    with LookupWriter(path, len(raw_ids)) as writer:
        writer.write(np.array(raw_ids, dtype=np.int64))


def lookup_check(p):
    return next(check for check in verify_graph_profile(p).checks if check.name == "lookup")


def test_lookup_of_another_size_fails(own_lookup):
    ids = DocIdLookup(own_lookup.lookup_file).raw_ids(np.arange(len(DocIdLookup(own_lookup.lookup_file))))
    write_lookup(own_lookup.lookup_file, ids[:-1].tolist())
    check = lookup_check(own_lookup)
    assert check.failures == 1 and "different builds" in check.examples[0]


def test_lookup_with_other_end_ids_fails(own_lookup):
    ids = DocIdLookup(own_lookup.lookup_file).raw_ids(np.arange(len(DocIdLookup(own_lookup.lookup_file)))).tolist()
    write_lookup(own_lookup.lookup_file, [ids[0] - 1] + ids[1:-1] + [ids[-1] + 1])
    check = lookup_check(own_lookup)
    assert check.failures == 2
    assert "first raw id" in check.examples[0] and "last raw id" in check.examples[1]


def test_lookup_that_does_not_open_fails(own_lookup):
    own_lookup.lookup_file.write_bytes(b"not a lookup")
    check = lookup_check(own_lookup)
    assert check.failures == 1 and str(own_lookup.lookup_file) in check.examples[0]


def test_graph_that_does_not_load_is_reported(built):
    (built.graph_dir / GF.SOURCES).unlink()
    result = verify_graph_profile(built)
    assert not result.ok and not result.report.loaded
    assert [check.name for check in result.checks] == ["files"]
    assert "nothing else was checked" in result.summary()


def test_broken_offsets_say_what_did_not_run(built):
    offsets = built.graph_dir / GF.OFFSETS
    data = bytearray(offsets.read_bytes())
    data[16:24] = np.uint64(1).tobytes()     # offsets[0] = 1
    offsets.write_bytes(bytes(data))
    result = verify_graph_profile(built)
    assert [check.name for check in result.checks] == ["files", "lookup", "offsets"]
    summary = result.summary()
    assert "FAILED  offsets" in summary and "did not run" in summary
    assert summary.endswith("The graph has problems: 1 of 3 checks failed.")


# --- Commands ------------------------------------------------------------------

def args_for(p):
    return argparse.Namespace(profile=p.name)


def test_commands_exit_codes(graph_profile, monkeypatch, capsys):
    monkeypatch.setattr("startorch.cli.profile", lambda name: graph_profile)
    cmd_build_graph(args_for(graph_profile))
    out = capsys.readouterr().out
    assert "kept as edges" in out and out.rstrip().endswith("The graph is valid.")

    cmd_verify_graph(args_for(graph_profile))
    assert capsys.readouterr().out.rstrip().endswith("The graph is valid.")

    (graph_profile.graph_dir / GF.META_BIN).unlink()
    with pytest.raises(SystemExit) as exit_info:
        cmd_verify_graph(args_for(graph_profile))
    assert exit_info.value.code == 1
    assert "FAILED  files" in capsys.readouterr().out


def test_build_graph_command_exits_1_when_invalid(graph_profile, monkeypatch):
    monkeypatch.setattr("startorch.cli.profile", lambda name: graph_profile)
    real = build_graph_module.build_graph

    def build_then_break(p):
        result = real(p, bucket_count=4)
        (p.graph_dir / GF.META_BIN).unlink()
        return dataclasses.replace(result, verification=verify_graph_profile(p))

    monkeypatch.setattr("startorch.cli.build_graph", build_then_break)
    with pytest.raises(SystemExit) as exit_info:
        cmd_build_graph(args_for(graph_profile))
    assert exit_info.value.code == 1
