"""The CSC build called from Python (docs/pagerank.md §1.1).

The C++ tests check the build against an in-memory one on random graphs. These
check the seam: the bucket layout both sides share, the bindings, and the
OpenAlex fixture end to end, extraction then build. The expected CSC is built
with numpy from the bucket files, which test_graph_extract checks against a
plain-Python cleaner.
"""

import dataclasses
import shutil
from pathlib import Path

import numpy as np
import pytest

from startorch import DocIdLookup, startorch_cpp
from startorch.graph import extract
from startorch.graph.extract import PAIR, Extraction, extract_references

GF = startorch_cpp.graph_format
HEADER = np.dtype([("magic", "S4"), ("version", "<u4"), ("element_size", "<u4"), ("reserved", "<u4")])


def build(extraction: Extraction, out_dir: Path, **kwargs) -> startorch_cpp.GraphMetadata:
    return startorch_cpp.build_csc(
        out_dir, extraction.bucket_files, extraction.bucket_width, extraction.n,
        extraction.first_raw_id, extraction.last_raw_id, **dataclasses.asdict(extraction.counts), **kwargs,
    )


def read_array(path: Path, magic: bytes, dtype: str) -> np.ndarray:
    """A graph file's elements, after checking its header."""
    header = np.fromfile(path, dtype=HEADER, count=1)[0]
    assert (header["magic"], header["version"], header["reserved"]) == (magic, GF.VERSION, 0)
    assert header["element_size"] == np.dtype(dtype).itemsize
    return np.fromfile(path, dtype=dtype, offset=HEADER.itemsize)


def graph_files(folder: Path) -> list[str]:
    names = {GF.OFFSETS, GF.SOURCES, GF.OUT_DEGREE, GF.META_BIN, GF.META_TXT}
    return sorted(path.name for path in folder.iterdir() if path.name in names)


@pytest.fixture(scope="module")
def fixture_graph(openalex_fixture, tmp_path_factory):
    """The OpenAlex fixture's references extracted into 4 buckets, then built into a graph."""
    root = tmp_path_factory.mktemp("graph")
    p = dataclasses.replace(openalex_fixture.profile, graph_dir=root, graph_partial_dir=root / "partial")
    extraction = extract_references(p, bucket_count=4)
    return extraction, build(extraction, root), root


@pytest.fixture
def expected_csc(fixture_graph):
    """offsets, sources and out-degrees built with numpy from the bucket files."""
    extraction, _, _ = fixture_graph
    pairs = np.concatenate([np.fromfile(path, dtype=PAIR) for path in extraction.bucket_files])
    pairs = pairs[np.lexsort((pairs["citing"], pairs["cited"]))]
    offsets = np.zeros(extraction.n + 1, dtype=np.uint64)
    offsets[1:] = np.cumsum(np.bincount(pairs["cited"], minlength=extraction.n))
    out_degree = np.bincount(pairs["citing"], minlength=extraction.n).astype(np.uint32)
    return offsets, pairs["citing"], out_degree


def test_node_limit_comes_from_cpp():
    assert extract.MAX_NODE_COUNT == GF.MAX_NODE_COUNT == 2**32


def test_files_match_numpy(fixture_graph, expected_csc):
    _, _, root = fixture_graph
    offsets, sources, out_degree = expected_csc
    np.testing.assert_array_equal(read_array(root / GF.OFFSETS, b"STGO", "<u8"), offsets)
    np.testing.assert_array_equal(read_array(root / GF.SOURCES, b"STGS", "<u4"), sources)
    np.testing.assert_array_equal(read_array(root / GF.OUT_DEGREE, b"STGD", "<u4"), out_degree)
    assert len(sources) > 0


def test_metadata_holds_the_lookup_ids_and_the_report(openalex_fixture, fixture_graph, expected_csc):
    extraction, meta, root = fixture_graph
    offsets, sources, out_degree = expected_csc
    counts = extraction.counts
    lookup = DocIdLookup(openalex_fixture.profile.lookup_file)
    in_degree = np.diff(offsets)

    assert (meta.n, meta.m) == (len(lookup), len(sources))
    assert (meta.first_raw_id, meta.last_raw_id) == tuple(lookup.raw_ids([0, len(lookup) - 1]).tolist())
    assert meta.last_raw_id > 2**32, "the fixture's largest raw id must survive as int64"
    for name in ("files", "references", "outside", "duplicates", "self_citations", "papers_with_references",
                 "papers_with_edges", "dangling", "became_dangling"):
        assert getattr(meta, name) == getattr(counts, name), name
    assert meta.m == counts.edges
    assert meta.dangling == int((out_degree == 0).sum())
    assert meta.uncited == int((in_degree == 0).sum())
    assert meta.max_in_degree == int(in_degree.max())
    assert meta.max_out_degree == int(out_degree.max())

    read = startorch_cpp.read_graph_metadata(root / GF.META_BIN)
    names = [name for name in dir(startorch_cpp.GraphMetadata) if not name.startswith("_")]
    assert {name: getattr(read, name) for name in names} == {name: getattr(meta, name) for name in names}
    assert f"m={meta.m}\n" in (root / GF.META_TXT).read_text()


def test_fixture_cases_have_the_expected_degrees(openalex_fixture, expected_csc):
    offsets, _, out_degree = expected_csc
    in_degree = np.diff(offsets)
    mapped = {raw_id: i for i, raw_id in enumerate(sorted(openalex_fixture.titles))}
    case = {name: mapped[raw_id] for name, raw_id in openalex_fixture.cases.items()}

    assert in_degree[case["hub"]] == in_degree.max()
    assert in_degree[case["uncited"]] == 0
    for name in ("null_references", "empty_references", "all_outside"):
        assert out_degree[case[name]] == 0, name
    assert in_degree[case["large_id"]] > 0 and out_degree[case["large_id"]] > 0


def test_bad_input_raises_value_error_and_keeps_the_graph(fixture_graph, tmp_path):
    extraction, _, _ = fixture_graph
    out = tmp_path / "graph"
    build(extraction, out)
    before = (out / GF.META_BIN).read_bytes()
    bad_counts = dataclasses.replace(extraction.counts, outside=extraction.counts.outside + 1)
    with pytest.raises(ValueError, match="do not add up"):
        build(dataclasses.replace(extraction, counts=bad_counts), out)
    with pytest.raises(ValueError, match="Extract with more buckets"):
        build(extraction, out, max_bucket_bytes=PAIR.itemsize)
    assert (out / GF.META_BIN).read_bytes() == before


def test_bad_bucket_raises_runtime_error_and_removes_the_graph(fixture_graph, tmp_path):
    extraction, _, _ = fixture_graph
    partial = tmp_path / "partial"
    shutil.copytree(extraction.bucket_files[0].parent, partial)
    files = [partial / path.name for path in extraction.bucket_files]
    pairs = np.fromfile(files[0], dtype=PAIR)
    pairs["citing"][0] = pairs["cited"][0]     # a self-citation
    pairs.tofile(files[0])
    out = tmp_path / "graph"
    with pytest.raises(RuntimeError, match="self-citation"):
        build(dataclasses.replace(extraction, bucket_files=files), out)
    assert graph_files(out) == []


def test_default_bucket_limit_is_2_gib():
    assert GF.DEFAULT_MAX_BUCKET_BYTES == 2 * 2**30


def test_missing_metadata_raises(tmp_path):
    with pytest.raises(RuntimeError, match="Run build-graph"):
        startorch_cpp.read_graph_metadata(tmp_path / GF.META_BIN)
