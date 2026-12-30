"""The startorch command-line interface.

Nine commands: ingest, gen-works-subset, build-posting (tokenizer plus the C++
index build), verify-index, query, build-graph (the citation graph: reset,
extraction, the C++ build and its verification), verify-graph,
compute-pagerank (reset, the C++ run and save, and verification) and
verify-pagerank. Every path and build parameter comes from project-config.toml
through startorch.utils.paths; this module only parses arguments and
dispatches.

Typical usage example:

    startorch query --query "graph neural networks" --k 10 --profile full-en
"""

import argparse
import sys

from startorch import (
    EntityIngestor, PostingBuilder, Searcher, WorksSubsetter,
    build_graph, compute_pagerank_profile, corpus_paths, get_logger, profile, profile_names,
    verify_graph_profile, verify_pagerank_profile, verify_profile,
)

logger = get_logger(__name__)

def cmd_ingest(args: argparse.Namespace) -> None:
    """Runs `ingest`: fetches, compacts and checks one OpenAlex entity.

    Args:
        args: Parsed arguments, with entity and forced_fetch.
    """
    corpus = corpus_paths()
    ingestor_cls = EntityIngestor.registry[args.entity]
    ingestor = ingestor_cls(
        upstream_prefix=corpus.upstream,
        raw_path=corpus.raw,
        compact_path=corpus.compact,
    )
    ingestor.orchestrate(forced_fetch=args.forced_fetch)

def cmd_gen_works_subset(args: argparse.Namespace) -> None:
    """Runs `gen-works-subset` for one OpenAlex profile.

    Copies and validates the subset if the profile is materialized; otherwise
    only logs how many works its filter matches.

    Args:
        args: Parsed arguments, with profile.
    """
    p = profile(args.profile)
    # argparse only offers OpenAlex profiles here, and they always have both.
    assert p.subset_dir is not None and p.filter is not None, f"{p.name} is not an OpenAlex profile"
    subsetter = WorksSubsetter(corpus_paths().compact, p.subset_dir, p.spill_dir, p.filter)
    if not p.materialize:
        n_works = subsetter.count_matching()
        logger.info(f"Profile {p.name} reads the corpus through its filter ({n_works} works); nothing to copy.")
        return
    subsetter.subset_database()
    subsetter.validate_database()

def cmd_build_posting(args: argparse.Namespace) -> None:
    """Runs `build-posting`: tokenizes a profile's documents and builds its index.

    Args:
        args: Parsed arguments, with profile.
    """
    PostingBuilder(profile(args.profile)).build()

def cmd_verify_index(args: argparse.Namespace) -> None:
    """Runs `verify-index`: prints every check, and exits with 1 if any failed.

    Args:
        args: Parsed arguments, with profile.
    """
    result = verify_profile(profile(args.profile))
    print(result.summary())
    if not result.ok:
        sys.exit(1)

def cmd_query(args: argparse.Namespace) -> None:
    """Runs `query` and prints one "raw_id score" line per hit, best first.

    Args:
        args: Parsed arguments, with query, k and profile.
    """
    result = Searcher(profile(args.profile)).search(args.query, args.k)
    for doc_id, score in result.hits:
        print(f"{doc_id} {score}")

def cmd_build_graph(args: argparse.Namespace) -> None:
    """Runs `build-graph`: resets, extracts, builds and verifies a profile's citation graph.

    Prints the verification, and exits with 1 if it failed.

    Args:
        args: Parsed arguments, with profile.
    """
    result = build_graph(profile(args.profile))
    print(result.extraction.counts.summary())
    print(result.verification.summary())
    if not result.ok:
        sys.exit(1)

def cmd_verify_graph(args: argparse.Namespace) -> None:
    """Runs `verify-graph`: prints every check, and exits with 1 if any failed.

    Args:
        args: Parsed arguments, with profile.
    """
    result = verify_graph_profile(profile(args.profile))
    print(result.summary())
    if not result.ok:
        sys.exit(1)

def cmd_compute_pagerank(args: argparse.Namespace) -> None:
    """Runs `compute-pagerank`: resets, computes, saves and verifies a profile's PageRank scores.

    Prints the verification, and exits with 1 if it failed. A run that cannot
    start or does not converge raises, which also exits with 1.

    Args:
        args: Parsed arguments, with profile.
    """
    result = compute_pagerank_profile(profile(args.profile))
    print(result.verification.summary())
    if not result.ok:
        sys.exit(1)

def cmd_verify_pagerank(args: argparse.Namespace) -> None:
    """Runs `verify-pagerank`: prints every check, and exits with 1 if any failed.

    Args:
        args: Parsed arguments, with profile.
    """
    result = verify_pagerank_profile(profile(args.profile))
    print(result.summary())
    if not result.ok:
        sys.exit(1)

def build_parser() -> argparse.ArgumentParser:
    """Builds the argument parser, with one subcommand per command.

    Profile choices are read from project-config.toml, so the config must be
    readable when the parser is built.

    Returns:
        The parser. Each subcommand sets func to its handler.
    """
    parser = argparse.ArgumentParser(prog="startorch")
    subparsers = parser.add_subparsers(dest="command", required = True)

    # ingest
    ingest_parser = subparsers.add_parser("ingest", help="Fetch + extract OpenAlex shards")
    ingest_parser.add_argument(
        "--entity",
        required=True,
        choices=sorted(EntityIngestor.registry.keys()),
        help="Which OpenAlex entity to ingest.",
    )
    ingest_parser.add_argument(
        "--forced-fetch",
        help="Force a refetch regardless if compact shards are present.",
        action="store_true"
    )
    ingest_parser.set_defaults(func=cmd_ingest)

    # gen_works_subset
    gen_works_subset_parser = subparsers.add_parser("gen-works-subset", help="Extract works subset from full corpus.")
    gen_works_subset_parser.add_argument(
        "--profile",
        required=True,
        choices=profile_names("openalex"),
        help="OpenAlex profile to use (see project-config.toml for filter conditions). "
             "Profiles with materialize = false are only counted, not copied."
    )
    gen_works_subset_parser.set_defaults(func=cmd_gen_works_subset)

    # build_posting
    build_posting_parser = subparsers.add_parser("build-posting", help="Build inverted index posting from data.")
    build_posting_parser.add_argument(
        "--profile",
        required=True,
        choices=profile_names(),
        help="Profile to build (see project-config.toml). Copied OpenAlex profiles need gen-works-subset first."
    )
    build_posting_parser.set_defaults(func=cmd_build_posting)

    # verify_index
    verify_index_parser = subparsers.add_parser(
        "verify-index", help="Check a finished index and its doc-id lookup; exits with 1 if anything fails."
    )
    verify_index_parser.add_argument(
        "--profile",
        required=True,
        choices=profile_names(),
        help="Profile whose index to check (see project-config.toml)."
    )
    verify_index_parser.set_defaults(func=cmd_verify_index)

    # query
    query_parser = subparsers.add_parser("query", help="Retrieve top-k documents relevant to a query")
    query_parser.add_argument(
        "--query",
        required=True,
        help="The query string to evaluate."
    )
    query_parser.add_argument(
        "--k",
        type=int,
        default=10,
        help="Number of documents to retrieve, defaults to 10."
    )
    query_parser.add_argument(
        "--profile",
        default="full-en",
        choices=profile_names(),
        help="Profile to query (Defaults to full-en)."
    )
    query_parser.set_defaults(func=cmd_query)

    # build_graph
    build_graph_parser = subparsers.add_parser(
        "build-graph",
        help="Build the citation graph from the corpus's references, then verify it; exits with 1 if it is invalid. "
             "Clears the old graph and the PageRank scores first.",
    )
    build_graph_parser.add_argument(
        "--profile",
        required=True,
        choices=profile_names("openalex"),
        help="OpenAlex profile to build (see project-config.toml). Needs build-posting first, for the doc-id lookup."
    )
    build_graph_parser.set_defaults(func=cmd_build_graph)

    # verify_graph
    verify_graph_parser = subparsers.add_parser(
        "verify-graph", help="Check a finished citation graph against its doc-id lookup; exits with 1 if anything fails."
    )
    verify_graph_parser.add_argument(
        "--profile",
        required=True,
        choices=profile_names("openalex"),
        help="Profile whose graph to check (see project-config.toml)."
    )
    verify_graph_parser.set_defaults(func=cmd_verify_graph)

    # compute_pagerank
    compute_pagerank_parser = subparsers.add_parser(
        "compute-pagerank",
        help="Compute PageRank on the finished citation graph, save the scores, then verify them; exits with 1 "
             "on any failure. Clears the old scores first.",
    )
    compute_pagerank_parser.add_argument(
        "--profile",
        required=True,
        choices=profile_names("openalex"),
        help="OpenAlex profile to score (see project-config.toml). Needs build-graph first."
    )
    compute_pagerank_parser.set_defaults(func=cmd_compute_pagerank)

    # verify_pagerank
    verify_pagerank_parser = subparsers.add_parser(
        "verify-pagerank",
        help="Check saved PageRank scores against their doc-id lookup, without the graph; exits with 1 if "
             "anything fails.",
    )
    verify_pagerank_parser.add_argument(
        "--profile",
        required=True,
        choices=profile_names("openalex"),
        help="Profile whose scores to check (see project-config.toml)."
    )
    verify_pagerank_parser.set_defaults(func=cmd_verify_pagerank)

    return parser


def main():
    """Parses the command line and runs the chosen command."""
    parser = build_parser()
    args = parser.parse_args()
    args.func(args)


if __name__ == "__main__":
    main()
