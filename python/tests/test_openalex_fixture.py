"""The OpenAlex fixture: its corpus covers every reference case, and the real pipeline builds it.

The citation graph's tests rely on these facts, so they are checked here once,
instead of being assumed.
"""

from collections import Counter

import pyarrow as pa
import pyarrow.parquet as pq

from startorch import DocIdLookup, Searcher, verify_profile


def as_raw(openalex_id: str) -> int:
    return int(openalex_id.removeprefix("W"))


def test_every_reference_case_is_present(openalex_fixture):
    """Each named case has the shape its name promises, so graph tests cannot pass vacuously."""
    refs, cases = openalex_fixture.references, openalex_fixture.cases
    subset, outside = set(refs), set(openalex_fixture.outside_ids)
    cited = Counter(as_raw(r) for raw_id in subset for r in set(refs[raw_id] or []) if as_raw(r) != raw_id)

    assert cited[cases["hub"]] >= len(subset) // 2
    a = cases["cycle"]
    b = as_raw(refs[a][0]); c = as_raw(refs[b][0])
    assert refs[c] == [f"W{a}"] and len({a, b, c}) == 3

    duplicate = refs[cases["duplicate"]]
    assert duplicate is not None and len(duplicate) > len(set(duplicate))
    assert f"W{cases['self_citation']}" in (refs[cases["self_citation"]] or [])
    assert refs[cases["null_references"]] is None
    assert refs[cases["empty_references"]] == []

    all_outside = refs[cases["all_outside"]]
    assert all_outside and {as_raw(r) for r in all_outside} <= outside

    mixed = [as_raw(r) for r in refs[cases["mixed"]] or []]
    assert set(mixed) & subset and set(mixed) & outside and len(mixed) > len(set(mixed))

    assert cited[cases["uncited"]] == 0 and refs[cases["uncited"]]
    large = cases["large_id"]
    assert large > 2**32 and cited[large] > 0 and refs[large]


def test_outside_ids_are_not_in_the_subset(openalex_fixture):
    assert not set(openalex_fixture.outside_ids) & set(openalex_fixture.titles)


def test_parquet_files_have_the_corpus_layout(openalex_fixture):
    """Several files in nested folders, with ids and references stored as OpenAlex id strings."""
    files = sorted(openalex_fixture.profile.subset_dir.rglob("*.parquet"))
    assert len(files) == 3 and all(f.parent.name.startswith("updated_date=") for f in files)
    schema = pq.read_schema(files[0])
    assert schema.field("id").type == pa.string()
    assert schema.field("referenced_works").type == pa.list_(pa.string())
    rows = sum(pq.read_metadata(f).num_rows for f in files)
    assert rows == len(openalex_fixture.titles)


def test_lookup_lists_every_work_in_raw_id_order(openalex_fixture):
    lookup = DocIdLookup(openalex_fixture.profile.lookup_file)
    ordered = sorted(openalex_fixture.titles)
    assert len(lookup) == len(ordered)
    assert lookup.raw_ids(range(len(ordered))).tolist() == ordered


def test_index_builds_and_verifies(openalex_fixture):
    result = verify_profile(openalex_fixture.profile)
    assert result.ok, result.summary()


def test_search_finds_a_work_by_a_title_term(openalex_fixture):
    searcher = Searcher(openalex_fixture.profile)
    try:
        hits = searcher.search(openalex_fixture.rare_term, k=5).hits
    finally:
        searcher.close()
    assert [raw_id for raw_id, _ in hits] == [openalex_fixture.rare_id]
