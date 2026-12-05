"""Reference extraction: mapping, cleaning, counting and bucketing (docs/pagerank.md §1.1).

Results are checked against a plain-Python cleaner written from the design's
rules, which shares no code with the extractor.
"""

import dataclasses
import random
import tracemalloc
from collections import Counter
from pathlib import Path

import numpy as np
import pytest

from startorch.graph import extract
from startorch.graph.extract import (
    PAIR, bucket_layout, bucket_file_name, extract_references, parse_openalex_ids,
)
from startorch.lexical.doc_id_lookup import LookupWriter
from startorch.utils.paths import CorpusPaths


# --- The reference cleaner ----------------------------------------------------

def clean(titles: dict, references: dict) -> tuple[set[tuple[int, int]], Counter]:
    """Applies the design's rules one reference at a time.

    Returns the kept edges as (cited, citing) mapped ids, and the counts under
    ReferenceCounts' names. A reference counts as the first that applies:
    outside, duplicate (an earlier copy in the same list), self-citation, kept.
    """
    mapped = {raw_id: i for i, raw_id in enumerate(sorted(titles))}
    edges: set[tuple[int, int]] = set()
    counts: Counter = Counter(papers=len(titles))
    for raw_id in titles:
        listed = [int(r.removeprefix("W")) for r in references[raw_id] or []]
        counts["papers_with_references"] += bool(listed)
        earlier: set[int] = set()
        kept = 0
        for cited in listed:
            counts["references"] += 1
            if cited not in mapped:
                counts["outside"] += 1
            elif cited in earlier:
                counts["duplicates"] += 1
            elif cited == raw_id:
                earlier.add(cited)
                counts["self_citations"] += 1
            else:
                earlier.add(cited)
                edges.add((mapped[cited], mapped[raw_id]))
                kept += 1
        counts["edges"] += kept
        counts["papers_with_edges"] += kept > 0
    return edges, counts


def read_pairs(path: Path) -> list[tuple[int, int]]:
    records = np.fromfile(path, dtype=PAIR)
    return list(zip(records["cited"].tolist(), records["citing"].tolist()))


def all_pairs(result) -> list[tuple[int, int]]:
    return [pair for path in result.bucket_files for pair in read_pairs(path)]


def counts_dict(counts) -> dict:
    return {f.name: getattr(counts, f.name) for f in dataclasses.fields(counts) if f.name != "files"}


# --- Small corpora -------------------------------------------------------------

@pytest.fixture
def small_corpus(tmp_path, make_openalex_profile, write_openalex):
    """Writes Parquet files of (id, title, references) rows and a lookup, and returns the profile.

    The lookup holds every int id in the files, unless lookup_ids is given.
    Files are written in the order given, which is also their path order.
    """
    def make(files: list[list[tuple]], lookup_ids: list[int] | None = None):
        p = make_openalex_profile(tmp_path)
        for i, rows in enumerate(files):
            write_openalex(p.subset_dir / f"updated_date=2026-06-{i:02d}" / "part_0000.parquet", rows)
        ids = sorted(lookup_ids if lookup_ids is not None else
                     [raw_id for rows in files for raw_id, _, _ in rows if isinstance(raw_id, int)])
        with LookupWriter(p.lookup_file, len(ids)) as writer:
            writer.write(np.array(ids, dtype=np.int64))
        return p
    return make


@pytest.fixture(scope="module")
def fixture_extraction(openalex_fixture, tmp_path_factory):
    """Extraction of the OpenAlex fixture into its own folder, in 4 buckets."""
    p = dataclasses.replace(openalex_fixture.profile, graph_partial_dir=tmp_path_factory.mktemp("partial"))
    return extract_references(p, bucket_count=4)


# --- The fixture corpus --------------------------------------------------------

def test_edges_match_the_reference_cleaner(openalex_fixture, fixture_extraction):
    expected, _ = clean(openalex_fixture.titles, openalex_fixture.references)
    pairs = all_pairs(fixture_extraction)
    assert len(pairs) == len(set(pairs)), "an edge was written twice"
    assert set(pairs) == expected


def test_counts_match_the_reference_cleaner(openalex_fixture, fixture_extraction):
    _, expected = clean(openalex_fixture.titles, openalex_fixture.references)
    counts = fixture_extraction.counts
    assert counts_dict(counts) == {name: expected[name] for name in counts_dict(counts)}
    assert counts.references == counts.outside + counts.duplicates + counts.self_citations + counts.edges
    assert counts.files == 3


def test_each_reference_case_is_cleaned_as_designed(openalex_fixture, fixture_extraction):
    cases = openalex_fixture.cases
    mapped = {raw_id: i for i, raw_id in enumerate(sorted(openalex_fixture.titles))}
    cites = lambda raw_id: {cited for cited, citing in all_pairs(fixture_extraction) if citing == mapped[raw_id]}
    as_mapped = lambda refs: {mapped[int(r[1:])] for r in refs if int(r[1:]) in mapped}

    duplicate = openalex_fixture.references[cases["duplicate"]]
    assert cites(cases["duplicate"]) == as_mapped(duplicate) and len(as_mapped(duplicate)) < len(duplicate)
    own = mapped[cases["self_citation"]]
    assert own not in cites(cases["self_citation"]) and len(cites(cases["self_citation"])) == 1
    assert cites(cases["null_references"]) == cites(cases["empty_references"]) == set()
    assert cites(cases["all_outside"]) == set()
    assert cites(cases["mixed"]) == as_mapped(openalex_fixture.references[cases["mixed"]])
    cited = {cited for cited, _ in all_pairs(fixture_extraction)}
    assert mapped[cases["uncited"]] not in cited
    # The raw id above 2**32 is the last mapped id, and maps both ways.
    assert mapped[cases["large_id"]] == fixture_extraction.n - 1
    assert mapped[cases["large_id"]] in cited and cites(cases["large_id"])


def test_dangling_counts(openalex_fixture, fixture_extraction):
    counts, cases = fixture_extraction.counts, openalex_fixture.cases
    mapped = {raw_id: i for i, raw_id in enumerate(sorted(openalex_fixture.titles))}
    citing = {citing for _, citing in all_pairs(fixture_extraction)}
    no_edges = {raw_id for raw_id in openalex_fixture.titles if mapped[raw_id] not in citing}
    assert counts.dangling == len(no_edges)
    assert {cases["null_references"], cases["empty_references"], cases["all_outside"]} <= no_edges
    # Only the all-outside work listed references and kept none.
    assert counts.became_dangling == 1


def test_result_describes_the_lookup_and_buckets(openalex_fixture, fixture_extraction):
    r = fixture_extraction
    assert r.n == len(openalex_fixture.titles)
    assert (r.first_raw_id, r.last_raw_id) == (min(openalex_fixture.titles), max(openalex_fixture.titles))
    assert r.bucket_width == 8 and len(r.bucket_files) == 4
    assert [p.name for p in r.bucket_files] == [bucket_file_name(i) for i in range(4)]


def test_each_bucket_holds_its_id_range_and_its_counted_pairs(fixture_extraction):
    r = fixture_extraction
    for i, (path, pairs) in enumerate(zip(r.bucket_files, r.bucket_pairs)):
        assert path.stat().st_size == pairs * PAIR.itemsize
        assert all(i * r.bucket_width <= cited < (i + 1) * r.bucket_width for cited, _ in read_pairs(path))
    assert sum(r.bucket_pairs) == r.counts.edges


def test_default_layout_writes_every_bucket_file_even_empty_ones(openalex_fixture, tmp_path):
    # 30 papers and up to 256 buckets: one id per bucket, and uncited papers' buckets are empty.
    p = dataclasses.replace(openalex_fixture.profile, graph_partial_dir=tmp_path)
    r = extract_references(p)
    assert r.bucket_width == 1 and len(r.bucket_files) == r.n
    assert all(path.is_file() for path in r.bucket_files)
    assert 0 in r.bucket_pairs
    expected, _ = clean(openalex_fixture.titles, openalex_fixture.references)
    assert set(all_pairs(r)) == expected


# --- Layout and parsing --------------------------------------------------------

@pytest.mark.parametrize(("n", "bucket_count", "expected"), [
    (0, 256, (1, 0)),
    (1, 256, (1, 1)),
    (30, 256, (1, 30)),
    (30, 4, (8, 4)),
    (32, 4, (8, 4)),
    (33, 4, (9, 4)),
    (345_897_793, 256, (1_351_164, 256)),   # full-en
    (2**32, 1, (2**32, 1)),
])
def test_bucket_layout(n, bucket_count, expected):
    width, buckets = bucket_layout(n, bucket_count)
    assert (width, buckets) == expected
    assert (buckets - 1) * width < n <= buckets * width or n == 0


def test_bucket_layout_rejects_zero_buckets():
    with pytest.raises(ValueError, match="at least 1"):
        bucket_layout(10, 0)


def test_parse_openalex_ids():
    import pyarrow as pa
    ids = pa.array(["W1", "W7166003519", "W999999999999999999"])
    assert parse_openalex_ids(ids, "test").tolist() == [1, 7_166_003_519, 999_999_999_999_999_999]
    assert parse_openalex_ids(pa.array([], pa.string()), "test").tolist() == []


# --- Failures ------------------------------------------------------------------

@pytest.mark.parametrize("bad", ["X12", "W", "W12a", "w12", "https://openalex.org/W1", " W1", "W1234567890123456789"])
def test_malformed_reference_fails_naming_the_file(small_corpus, bad):
    p = small_corpus([[(10, "a", ["W11", bad]), (11, "b", None)]])
    with pytest.raises(ValueError, match=r"(?s)part_0000\.parquet: referenced_works.*malformed"):
        extract_references(p)


def test_null_inside_a_reference_list_fails(small_corpus):
    p = small_corpus([[(10, "a", ["W11", None]), (11, "b", [])]])
    with pytest.raises(ValueError, match="null ids inside referenced_works"):
        extract_references(p)


def test_malformed_work_id_fails(small_corpus):
    p = small_corpus([[("X10", "a", []), (11, "b", [])]], lookup_ids=[10, 11])
    with pytest.raises(ValueError, match=r"id: 1 malformed"):
        extract_references(p)


def test_work_not_in_the_lookup_fails(small_corpus):
    p = small_corpus([[(10, "a", []), (11, "b", [])]], lookup_ids=[10])
    with pytest.raises(ValueError, match=r"not in the lookup.*\[11\].*rebuild"):
        extract_references(p)


def test_paper_in_the_lookup_but_not_in_the_files_fails(small_corpus):
    p = small_corpus([[(10, "a", []), (11, "b", [])]], lookup_ids=[10, 11, 12])
    with pytest.raises(ValueError, match=r"1 papers .* not found .*\[12\]"):
        extract_references(p)


def test_work_in_two_files_fails(small_corpus):
    p = small_corpus([[(10, "a", [])], [(10, "a", []), (11, "b", [])]], lookup_ids=[10, 11])
    with pytest.raises(ValueError, match=r"already read.*\[10\]"):
        extract_references(p)


def test_work_twice_in_one_batch_fails(small_corpus):
    p = small_corpus([[(10, "a", []), (10, "a", [])]], lookup_ids=[10])
    with pytest.raises(ValueError, match="more than once"):
        extract_references(p)


def test_work_twice_in_one_file_across_batches_fails(small_corpus):
    rows = [(10 + i, "a", []) for i in range(5000)] + [(10, "a", [])]
    p = small_corpus([rows], lookup_ids=[10 + i for i in range(5000)])
    with pytest.raises(ValueError, match=r"already read.*\[10\]"):
        extract_references(p, batch_rows=2048)


@pytest.mark.parametrize("batch_rows", [1, 7, 100_000])
def test_batch_size_does_not_change_the_result(openalex_fixture, tmp_path, batch_rows):
    p = dataclasses.replace(openalex_fixture.profile, graph_partial_dir=tmp_path)
    r = extract_references(p, bucket_count=4, batch_rows=batch_rows)
    expected_edges, expected_counts = clean(openalex_fixture.titles, openalex_fixture.references)
    assert set(all_pairs(r)) == expected_edges
    assert counts_dict(r.counts) == {name: expected_counts[name] for name in counts_dict(r.counts)}


def test_too_many_papers_fails_before_writing_anything(openalex_fixture, tmp_path, monkeypatch):
    monkeypatch.setattr(extract, "MAX_NODE_COUNT", len(openalex_fixture.titles) - 1)
    partial = tmp_path / "partial"
    p = dataclasses.replace(openalex_fixture.profile, graph_partial_dir=partial)
    with pytest.raises(ValueError, match="uint32"):
        extract_references(p)
    assert not partial.exists()


def test_msmarco_profile_is_rejected(fixture_index):
    with pytest.raises(ValueError, match="only OpenAlex"):
        extract_references(fixture_index)


def test_failure_removes_the_bucket_files_it_wrote(small_corpus):
    # The first file is fine and writes edges; the second is malformed.
    p = small_corpus([[(10, "a", ["W11"]), (11, "b", ["W10"])], [(12, "c", ["bad"])]])
    with pytest.raises(ValueError, match="malformed"):
        extract_references(p)
    assert list(p.graph_partial_dir.glob("bucket_*")) == []


def test_stale_bucket_files_are_removed_and_other_files_kept(small_corpus):
    p = small_corpus([[(10, "a", ["W11"]), (11, "b", [])]])
    p.graph_partial_dir.mkdir(parents=True)
    (p.graph_partial_dir / bucket_file_name(99)).write_bytes(b"from an earlier run")
    (p.graph_partial_dir / "notes.txt").write_text("not ours")
    r = extract_references(p)
    assert sorted(path.name for path in p.graph_partial_dir.iterdir()) == sorted(
        [path.name for path in r.bucket_files] + ["notes.txt"])


def test_corpus_without_references(small_corpus):
    p = small_corpus([[(10, "a", None), (11, "b", []), (12, "c", None)]])
    r = extract_references(p)
    assert r.counts.references == r.counts.edges == r.counts.papers_with_references == 0
    assert r.counts.dangling == 3
    assert all(path.stat().st_size == 0 for path in r.bucket_files)


# --- A filtered, unmaterialized profile ----------------------------------------

def test_unmaterialized_profile_reads_the_corpus_through_its_filter(
        tmp_path, make_openalex_profile, write_openalex, monkeypatch):
    """Like full-en: the corpus has other languages, and only the filter's works are papers."""
    corpus = tmp_path / "corpus"
    monkeypatch.setattr(extract, "corpus_paths", lambda: CorpusPaths(upstream=Path("unused"), raw=tmp_path, compact=corpus))
    # English works cite each other and a French work; French works cite English ones.
    write_openalex(corpus / "works" / "updated_date=2026-06-01" / "part_0000.parquet",
                   [(10, "a", ["W11", "W20"]), (11, "b", ["W10"])], language="en")
    write_openalex(corpus / "works" / "updated_date=2026-06-02" / "part_0000.parquet",
                   [(20, "c", ["W10", "W11"]), (21, "d", ["W10"])], language="fr")
    p = dataclasses.replace(make_openalex_profile(tmp_path), materialize=False, filter="language = 'en'")
    with LookupWriter(p.lookup_file, 2) as writer:
        writer.write(np.array([10, 11]))

    r = extract_references(p)
    assert set(all_pairs(r)) == {(1, 0), (0, 1)}
    assert (r.counts.files, r.counts.papers, r.counts.references, r.counts.outside) == (2, 2, 3, 1)


# --- Memory --------------------------------------------------------------------

@pytest.mark.parametrize("layout", ["many files", "one large file"])
def test_memory_does_not_grow_with_the_corpus(tmp_path, make_openalex_profile, write_openalex, layout):
    """Going from 6,000 works to 24,000, peak traced memory grows only by the one byte per
    paper of the seen-check, not by the extra works' edges.

    "many files" puts 2,000 works in each file; "one large file" puts them all
    in one file, read 2,048 works at a time, like math-en's single subset file.

    A ratio of peaks is not enough: one batch's working arrays are about 20
    times its edges, so even keeping every edge until the end moves the peak
    only 1.45 times (measured 2026-12-05 with many files: growth of 0.17 MB,
    against 1.93 MB with edges kept). numpy reports its arrays to tracemalloc;
    DuckDB's and Arrow's own memory is not traced.
    """
    def peak(works: int) -> tuple[int, int, int]:
        rng = random.Random(works)
        per_file = 2_000 if layout == "many files" else works
        ids = list(range(1, works + 1))
        p = make_openalex_profile(tmp_path / f"corpus_{works}")
        for f in range(works // per_file):
            rows = [(raw_id, "t", [f"W{rng.choice(ids)}" for _ in range(10)])
                    for raw_id in ids[f * per_file:(f + 1) * per_file]]
            write_openalex(p.subset_dir / f"part={f:03d}" / "data.parquet", rows)
        with LookupWriter(p.lookup_file, len(ids)) as writer:
            writer.write(np.array(ids))
        tracemalloc.start()
        try:
            r = extract_references(p, bucket_count=16, batch_rows=2_048)
            return tracemalloc.get_traced_memory()[1], r.n, r.counts.edges
        finally:
            tracemalloc.stop()

    (small, n_small, edges_small), (large, n_large, edges_large) = peak(6_000), peak(24_000)
    seen_growth = n_large - n_small                                   # one bool per paper
    extra_edge_bytes = (edges_large - edges_small) * PAIR.itemsize
    growth = large - small
    assert growth < seen_growth + extra_edge_bytes // 4, (
        f"peak grew {growth:,} bytes from 3 files to 12; the extra files' edges are {extra_edge_bytes:,} bytes"
    )
