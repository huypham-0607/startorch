"""One verifier check's outcome, and how a list of them is printed.

Shared by the lexical index's verifier (startorch.lexical.verify) and the
citation graph's (startorch.graph.verify), so both commands print the same way.
"""

from dataclasses import dataclass, field
from typing import Any


@dataclass(frozen=True)
class Check:
    """One check's outcome, from C++ or from Python.

    Attributes:
        name: Short id, e.g. "term order".
        description: The property, in a sentence.
        failures: How many items break it (terms, papers, files: each verifier says which).
        examples: The first few failures, described.
    """
    name: str
    description: str
    failures: int
    examples: list[str] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        return self.failures == 0

    @classmethod
    def from_cpp(cls, check: Any) -> "Check":
        """Copies a startorch_cpp.VerifyCheck."""
        return cls(check.name, check.description, check.failures, list(check.examples))


def check_lines(checks: list[Check]) -> list[str]:
    """Returns one line per check, indented, with each failure's examples under it."""
    width = max((len(check.name) for check in checks), default=0)
    lines = []
    for check in checks:
        if check.ok:
            lines.append(f"  ok      {check.name:<{width}}  {check.description}")
            continue
        lines.append(f"  FAILED  {check.name:<{width}}  {check.description} ({check.failures:,} failures)")
        lines += [f"            {example}" for example in check.examples]
        if check.failures > len(check.examples):
            lines.append(f"            ... and {check.failures - len(check.examples):,} more")
    return lines
