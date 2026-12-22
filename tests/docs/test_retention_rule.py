"""The retention rule in agents/testing-and-notes.md covers every writer, never locks out its own cleanup, and is
reachable from both session indexes. The key sentences are pinned whole, so a reworded rule has to change this file too.

Named mutations (each turns the named test red, then is reverted):
  M1  limit the plan to persistent data                    -> test_temporary_writes_need_a_plan_too
  M2  require the cleanup path of recurring producers only -> test_a_one_off_writer_needs_automatic_cleanup_too
  M3  hold cleanup to the writer's admission rules         -> test_the_writers_gates_never_block_cleanup
  M4  drop the index row from AGENTS.md or CLAUDE.md       -> test_both_session_indexes_point_at_the_rule
"""
from __future__ import annotations

import re
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
HEADING = "Data retention and purge checks"


def sentences() -> list[str]:
    """The sentences of the one retention section, whitespace collapsed."""
    text = (ROOT / "agents" / "testing-and-notes.md").read_text(encoding="utf-8")
    sections = re.findall(rf"(?ms)^## {HEADING}[ \t]*$(.*?)(?=^## |\Z)", text)
    assert len(sections) == 1, f"{len(sections)} sections are headed {HEADING!r}; the rule needs exactly one"
    return re.split(r"(?<=\.)\s+", " ".join(sections[0].split()))


def test_temporary_writes_need_a_plan_too() -> None:
    # A one-time export is interrupted while it writes payload.zip.part: the .part needed a plan before it existed.
    assert ("Before writing any data, temporary or persistent, document the producer, exact owned directory, "
            "expected growth, space limit, retention period or count, automatic cleanup trigger and verification."
            ) in sentences()


def test_a_one_off_writer_needs_automatic_cleanup_too() -> None:
    # A one-time export with a seven-day window and a manual day-seven deletion stays on disk if nobody returns.
    assert ("For each producer, recurring or one-off, implement the cleanup path alongside the writer."
            ) in sentences()


def test_the_writers_gates_never_block_cleanup() -> None:
    # Space: 19 GiB free, 20 GiB floor, 1 GiB next write, 3 GiB reclaimable. The write waits (19 - 1 < 20), and only
    # the cleanup brings the volume back over the floor (19 + 3 - 1 = 21).
    # State: the writer starts on a PENDING job, the cleanup needs a COMPLETE one, so one gate cannot serve both.
    assert ("Gate cleanup on the checks below, not on the writer's admission rules: low space or a finished job "
            "stops new writes, never cleanup.") in sentences()


@pytest.mark.parametrize("index", ["AGENTS.md", "CLAUDE.md"])
def test_both_session_indexes_point_at_the_rule(index: str) -> None:
    row = f"| {HEADING} | [agents/testing-and-notes.md](agents/testing-and-notes.md) |"
    assert row in (ROOT / index).read_text(encoding="utf-8").splitlines()
