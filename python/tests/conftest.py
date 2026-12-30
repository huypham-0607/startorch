"""Shared fixtures for the Python test suite.

Run from python/:

    uv run pytest

Tests marked `index` read the msmarco index under /data (never write to it) and
are skipped when it has not been built, so the rest of the suite runs anywhere.

The fixture index covers the same code paths without /data: a tiny corpus is
tokenized and built by the real pipeline into a temporary folder, once per test
session. The OpenAlex fixture does the same for a small OpenAlex-kind subset
with references, for the citation graph's tests. Index format changes leave the /data index unreadable until it is
rebuilt; the fixture index is always built by the current code.
"""

import math
import random
from collections import Counter
from dataclasses import dataclass
from pathlib import Path

import numpy as np
import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from startorch import PostingBuilder, Profile, Searcher, load_config, profile, read_query_file

MSMARCO = profile("msmarco")
HAS_MSMARCO_INDEX = MSMARCO.meta_path.is_file() and MSMARCO.lookup_file.is_file()


def pytest_collection_modifyitems(config, items):
    """Skips every `index` test when the msmarco index is not built."""
    if HAS_MSMARCO_INDEX:
        return
    skip = pytest.mark.skip(reason=(
        f"the msmarco index is missing or not built in the current format "
        f"(metadata {MSMARCO.meta_path}, lookup {MSMARCO.lookup_file}). Rebuild it with "
        f"`startorch build-posting --profile msmarco`. The fixture-index tests cover the same code paths."
    ))
    for item in items:
        if "index" in item.keywords:
            item.add_marker(skip)


@pytest.fixture(scope="session", autouse=True)
def serve_msmarco():
    """Pins the API to the msmarco profile, whatever STARTORCH_PROFILE says in the shell."""
    from startorch.api import api
    saved = api.PROFILE
    api.PROFILE = "msmarco"
    yield
    api.PROFILE = saved


@pytest.fixture(scope="session")
def searcher():
    """One loaded msmarco Searcher, shared by every test that needs it."""
    s = Searcher(MSMARCO)
    yield s
    s.close()


@pytest.fixture(scope="session")
def msmarco_queries():
    """The first 200 MS MARCO dev queries, as text."""
    return [text for _, text in read_query_file(MSMARCO.query_dir / "queries.dev.small.tsv", 200)]


@pytest.fixture
def anyio_backend():
    """Runs @pytest.mark.anyio tests on asyncio only (trio is not installed)."""
    return "asyncio"


# --- The fixture index -------------------------------------------------------

# Small blocks and posting files, so a term spans several blocks and the index
# spans several posting files, as on the real corpus.
FIXTURE_BUILD = {"k1": 1.2, "b": 0.75, "block_size": 2, "split_size": 64}

FIXTURE_WORDS = [
    "river", "delta", "ocean", "forest", "mountain", "valley", "desert", "island", "glacier", "canyon",
    "harbor", "meadow", "prairie", "volcano", "lagoon", "tundra", "swamp", "reef", "plateau", "basin",
]

# Ids of the documents with no tokens: stopwords only.
FIXTURE_EMPTY_IDS = (2001, 9999)
FIXTURE_RARE_ID = 5000


def fixture_corpus() -> dict[int, str]:
    """Returns the fixture corpus: raw id -> text, the same on every call.

    Raw ids are sparse (100, 107, 114, ...), so mapped ids differ from raw ids.
    Two documents contain only stopwords and get no tokens. One of them has the
    largest raw id, so N (the largest mapped id with tokens, plus 1) is smaller
    than the document count, as on full-en.
    """
    rng = random.Random(7)
    docs = {100 + 7 * i: " ".join(rng.choices(FIXTURE_WORDS, k=rng.randint(3, 12))) for i in range(60)}
    docs[FIXTURE_RARE_ID] = "zeppelin airship history"
    docs[FIXTURE_EMPTY_IDS[0]] = "the and of"
    docs[FIXTURE_EMPTY_IDS[1]] = "of the"
    return docs


def index_folders(root: Path) -> dict:
    """Returns every Profile path field under one index root, laid out like a real profile's.

    Query and result folders point at root itself, and DuckDB spills to root/spill.
    """
    config = load_config()
    folders = config["folders"]
    return dict(
        index_root=root,
        lookup_file=root / folders["lookup"] / config["files"]["lookup"],
        token_dir=root / folders["token-stream"],
        posting_dir=root / folders["posting"],
        partial_dir=root / folders["partial"],
        graph_dir=root / folders["graph"],
        graph_partial_dir=root / folders["graph-partial"],
        pagerank_dir=root / folders["pagerank"],
        query_dir=root,
        result_dir=root,
        spill_dir=root / "spill",
    )


def default_pagerank_params() -> dict:
    """Returns [pagerank]'s values from project-config.toml, keyed as Profile.pagerank_params is."""
    return {key.replace("-", "_"): value for key, value in load_config()["pagerank"].items()}


def fixture_profile(root: Path, collection: Path) -> Profile:
    """Returns an MS MARCO-kind profile whose index lives under root, laid out like a real one."""
    return Profile(
        name="fixture",
        kind="msmarco",
        filter=None,
        materialize=False,
        subset_dir=None,
        collection=collection,
        build_params=dict(FIXTURE_BUILD),
        pagerank_params=default_pagerank_params(),
        **index_folders(root),
    )


@dataclass(frozen=True)
class FixtureCorpus:
    """What the fixture tests need to know about the fixture corpus.

    Tests get it from the fixture_corpus_spec fixture: test modules cannot
    import conftest without the type checker flagging it.
    """
    docs: dict[int, str]
    words: list[str]
    build: dict
    empty_ids: tuple[int, ...]
    rare_id: int


@pytest.fixture(scope="session")
def fixture_corpus_spec() -> FixtureCorpus:
    """The fixture corpus and the facts tests check against."""
    return FixtureCorpus(
        docs=fixture_corpus(),
        words=list(FIXTURE_WORDS),
        build=dict(FIXTURE_BUILD),
        empty_ids=FIXTURE_EMPTY_IDS,
        rare_id=FIXTURE_RARE_ID,
    )


@pytest.fixture(scope="session")
def fixture_index(tmp_path_factory) -> Profile:
    """Builds the fixture corpus with the real pipeline, once per session, and returns its profile."""
    root = tmp_path_factory.mktemp("fixture_index")
    collection = root / "collection.tsv"
    docs = fixture_corpus()
    rows = list(docs.items())
    random.Random(11).shuffle(rows)   # file order must not matter
    collection.write_text("".join(f"{raw_id}\t{text}\n" for raw_id, text in rows))
    p = fixture_profile(root, collection)
    PostingBuilder(p).build()
    return p


@pytest.fixture(scope="session")
def fixture_searcher(fixture_index):
    """One loaded Searcher over the fixture index."""
    s = Searcher(fixture_index)
    yield s
    s.close()


@pytest.fixture(scope="session")
def fixture_bm25(fixture_searcher):
    """An independent BM25 over the fixture corpus, computed in Python from its tokens.

    Returns a function: query text -> {raw id: score} for every matching document.
    It follows the engine's definitions: N is the largest mapped id with tokens
    plus 1, avgdl is the mean length over documents with tokens, and a repeated
    query term counts once per repetition.
    """
    docs = fixture_corpus()
    tokenize = fixture_searcher.tokenizer.tokenize_query
    tokens = {raw_id: tokenize(text) for raw_id, text in docs.items()}
    mapped = {raw_id: i for i, raw_id in enumerate(sorted(docs))}
    with_tokens = [raw_id for raw_id in docs if tokens[raw_id]]
    n = max(mapped[raw_id] for raw_id in with_tokens) + 1
    avgdl = sum(len(tokens[raw_id]) for raw_id in with_tokens) / len(with_tokens)
    df = Counter(term for raw_id in with_tokens for term in set(tokens[raw_id]))
    tf = {raw_id: Counter(tokens[raw_id]) for raw_id in with_tokens}
    k1, b = FIXTURE_BUILD["k1"], FIXTURE_BUILD["b"]

    def score(query: str) -> dict[int, float]:
        scores: dict[int, float] = {}
        for term in tokenize(query):
            if term not in df:
                continue
            idf = math.log1p((n - df[term] + 0.5) / (df[term] + 0.5))
            for raw_id in with_tokens:
                f = tf[raw_id][term]
                if f:
                    dl = len(tokens[raw_id])
                    scores[raw_id] = scores.get(raw_id, 0.0) + idf * (k1 + 1) * f / (k1 * ((1 - b) + b * dl / avgdl) + f)
        return scores

    return score


# --- The OpenAlex fixture ----------------------------------------------------

# Raw ids of the subset's works: sparse, so mapped ids differ from raw ids, and
# the last one above 2**32, as OpenAlex ids are (the largest is 7,166,003,519).
OPENALEX_IDS = [1000 + 37 * i for i in range(29)] + [7_100_000_000]

# Works that exist nowhere in the fixture: references to them stand for papers
# outside the subset, or missing from the corpus. Both are dropped the same way.
OPENALEX_OUTSIDE_IDS = (999, 2_500_000, 5_000_000_001)

# A term that appears only in OPENALEX_RARE_ID's title.
OPENALEX_RARE_TERM = "zeppelin"
OPENALEX_RARE_ID = OPENALEX_IDS[11]


@dataclass(frozen=True)
class OpenAlexFixture:
    """The OpenAlex fixture: a small materialized subset with references, and its profile.

    Tests get it from the openalex_fixture fixture, which also builds its index
    and lookup with the real pipeline.

    Attributes:
        profile: The fixture's profile: OpenAlex kind, materialized into a
            temporary subset folder.
        titles: Raw id -> title.
        references: Raw id -> referenced_works exactly as written to Parquet:
            OpenAlex ids as strings ("W123"), or None for a null list.
        cases: The work that stands for each reference case, by name. Every
            case in docs/pagerank.md §1.1 has one:
            hub: cited by most other works.
            cycle: the first of three works that cite each other in a ring.
            duplicate: cites the same work twice.
            self_citation: cites itself, as well as another work.
            null_references: a null referenced_works.
            empty_references: an empty referenced_works.
            all_outside: every reference points outside the subset, so it
                becomes dangling once they are dropped.
            mixed: references inside and outside the subset, one outside id twice.
            uncited: no work cites it.
            large_id: the work whose raw id is above 2**32; it cites, and is cited.
        outside_ids: Raw ids referenced but not in the subset.
        rare_term: A term found only in rare_id's title.
        rare_id: The work whose title holds rare_term.
    """
    profile: Profile
    titles: dict[int, str]
    references: dict[int, list[str] | None]
    cases: dict[str, int]
    outside_ids: tuple[int, ...]
    rare_term: str
    rare_id: int


def openalex_works() -> tuple[dict[int, str], dict[int, list[str] | None], dict[str, int]]:
    """Returns the fixture's titles, references and named cases, the same on every call."""
    rng = random.Random(23)
    ids = OPENALEX_IDS
    w = lambda raw_id: f"W{raw_id}"
    titles = {raw_id: " ".join(rng.choices(FIXTURE_WORDS, k=rng.randint(3, 8))) for raw_id in ids}
    titles[OPENALEX_RARE_ID] = f"{OPENALEX_RARE_TERM} airship history"

    cases = {
        "hub": ids[0], "cycle": ids[1], "duplicate": ids[4], "self_citation": ids[5],
        "null_references": ids[6], "empty_references": ids[7], "all_outside": ids[8], "mixed": ids[9],
        "uncited": ids[28], "large_id": ids[-1],
    }
    special = {ids[1], ids[2], ids[3], *cases.values()}

    # Ordinary works cite the hub and up to three earlier ordinary works.
    references: dict[int, list[str] | None] = {}
    ordinary = [raw_id for raw_id in ids if raw_id not in special]
    for i, raw_id in enumerate(ordinary):
        earlier = rng.sample(ordinary[:i], k=min(i, rng.randint(0, 3)))
        references[raw_id] = [w(ids[0])] + [w(x) for x in earlier]

    references[ids[0]] = [w(ids[2])]                                         # hub
    references[ids[1]], references[ids[2]], references[ids[3]] = [w(ids[2])], [w(ids[3])], [w(ids[1])]  # cycle
    references[ids[4]] = [w(ids[0]), w(ids[1]), w(ids[0])]                   # duplicate
    references[ids[5]] = [w(ids[5]), w(ids[0])]                              # self_citation
    references[ids[6]] = None                                                # null_references
    references[ids[7]] = []                                                  # empty_references
    references[ids[8]] = [w(x) for x in OPENALEX_OUTSIDE_IDS]                # all_outside
    references[ids[9]] = [w(OPENALEX_OUTSIDE_IDS[0]), w(ids[0]), w(OPENALEX_OUTSIDE_IDS[0]), w(ids[-1])]  # mixed
    references[ids[28]] = [w(ids[0]), w(ids[10])]                           # uncited: cites, never cited
    references[ids[-1]] = [w(ids[0]), w(ids[3])]                            # large_id
    return titles, references, cases


def write_openalex_parquet(
    path: Path, rows: list[tuple[int | str, str, list[str] | None]], language: str = "en"
) -> None:
    """Writes Works rows as one Parquet file, with the columns the pipeline reads.

    Args:
        path: The file to write; its folder is created if needed.
        rows: (id, title, referenced_works) per work. An int id is written as
            "W<id>", as in the corpus; a str id is written as given, so a test
            can write a malformed one.
        language: Every row's language column.
    """
    topic = pa.struct([
        ("display_name", pa.string()), ("subfield_display_name", pa.string()),
        ("field_display_name", pa.string()), ("domain_display_name", pa.string()),
    ])
    schema = pa.schema([
        ("id", pa.string()), ("title", pa.string()), ("language", pa.string()),
        ("topics", pa.list_(topic)), ("keywords", pa.list_(pa.struct([("display_name", pa.string())]))),
        ("referenced_works", pa.list_(pa.string())),
    ])
    table = pa.table({
        "id": [raw_id if isinstance(raw_id, str) else f"W{raw_id}" for raw_id, _, _ in rows],
        "title": [title for _, title, _ in rows],
        "language": [language] * len(rows),
        "topics": [[{"display_name": "Fluvial Geomorphology", "subfield_display_name": "Earth-Surface Processes",
                     "field_display_name": "Earth Sciences", "domain_display_name": "Physical Sciences"}]] * len(rows),
        "keywords": [[{"display_name": "Landforms"}]] * len(rows),
        "referenced_works": [refs for _, _, refs in rows],
    }, schema=schema)
    path.parent.mkdir(parents=True, exist_ok=True)
    pq.write_table(table, path)


def openalex_profile(root: Path) -> Profile:
    """Returns an OpenAlex-kind profile materialized into root/works_subset, with its index under root/index."""
    return Profile(
        name="openalex-fixture",
        kind="openalex",
        filter="language = 'en'",
        materialize=True,
        subset_dir=root / "works_subset",
        collection=None,
        build_params=dict(FIXTURE_BUILD),
        pagerank_params=default_pagerank_params(),
        **index_folders(root / "index"),
    )


def dense_pagerank(graph_dir: Path, d: float) -> np.ndarray:
    """Solves (I - d·S) x = (1 - d)/n with numpy, S following citations and spreading dangling papers' scores.

    Reads a small graph's three arrays directly, so it shares no code with the
    C++ reader. Returns every paper's full score; they add up to 1.
    """
    offsets = np.fromfile(graph_dir / "offsets.bin", dtype="<u8", offset=16)
    sources = np.fromfile(graph_dir / "sources.bin", dtype="<u4", offset=16)
    out = np.fromfile(graph_dir / "out_degree.bin", dtype="<u4", offset=16).astype(np.float64)
    n = len(out)
    S = np.zeros((n, n))
    cited = np.repeat(np.arange(n), np.diff(offsets).astype(np.int64))
    S[cited, sources] = 1.0 / out[sources]
    S[:, out == 0] = 1.0 / n
    return np.linalg.solve(np.eye(n) - d * S, np.full(n, (1 - d) / n))


@pytest.fixture(scope="session")
def numpy_pagerank():
    """The function that solves PageRank exactly with numpy on a small graph folder: (graph_dir, d) -> x."""
    return dense_pagerank


@pytest.fixture(scope="session")
def write_openalex():
    """The function that writes Works rows as Parquet, for tests that need their own corpus."""
    return write_openalex_parquet


@pytest.fixture(scope="session")
def make_openalex_profile():
    """The function that returns an OpenAlex profile under a root: subset in root/works_subset, index in root/index."""
    return openalex_profile


@pytest.fixture(scope="session")
def openalex_fixture(tmp_path_factory) -> OpenAlexFixture:
    """Writes the OpenAlex fixture as a materialized subset, and builds its index once per session.

    The works are shuffled across three Parquet files in nested folders, like
    the real subset's updated_date=... partitions, so file order must not matter.
    """
    root = tmp_path_factory.mktemp("openalex_fixture")
    titles, references, cases = openalex_works()
    rows = [(raw_id, titles[raw_id], references[raw_id]) for raw_id in titles]
    random.Random(29).shuffle(rows)
    p = openalex_profile(root)
    assert p.subset_dir is not None
    for part, chunk in enumerate((rows[:10], rows[10:20], rows[20:])):
        write_openalex_parquet(p.subset_dir / f"updated_date=2026-06-2{part}" / "part_0000.parquet", chunk)
    PostingBuilder(p).build()
    return OpenAlexFixture(
        profile=p,
        titles=titles,
        references=references,
        cases=cases,
        outside_ids=OPENALEX_OUTSIDE_IDS,
        rare_term=OPENALEX_RARE_TERM,
        rare_id=OPENALEX_RARE_ID,
    )
