"""The retention rule in agents/testing-and-notes.md covers every writer and never locks out its own cleanup.

Named mutations (each turns the named test red, then is reverted):
  M1  require the cleanup path of recurring producers only  -> test_a_one_off_writer_needs_automatic_cleanup_too
  M2  hold cleanup to the writer's free-space floor         -> test_low_free_space_never_blocks_cleanup
"""
from __future__ import annotations

import re
from pathlib import Path

RULE = Path(__file__).resolve().parents[2] / "agents" / "testing-and-notes.md"


def sentence_with(phrase: str) -> str:
    """The one sentence of the retention section that holds `phrase`, whitespace collapsed."""
    text = RULE.read_text(encoding="utf-8")
    section = text.split("## Data retention and purge checks\n", 1)[1].split("\n## ", 1)[0]
    sentences = re.split(r"(?<=\.)\s+", " ".join(section.split()))
    found = [s for s in sentences if phrase in s]
    assert len(found) == 1, f"{phrase!r} is in {len(found)} sentences of the retention section"
    return found[0]


def test_a_one_off_writer_needs_automatic_cleanup_too() -> None:
    # A one-time export with a seven-day window and a manual day-seven deletion stays on disk if nobody returns.
    assert "one-off" in sentence_with("cleanup path alongside")
    assert "automatic cleanup trigger" in sentence_with("exact owned directory")


def test_low_free_space_never_blocks_cleanup() -> None:
    # 19 GiB free, 20 GiB floor, 1 GiB next write, 3 GiB reclaimable: the write waits (19 - 1 < 20), and the
    # cleanup must still run, because only it brings the volume back over the floor (19 + 3 - 1 = 21).
    admission = sentence_with("same admission rules as the writer")
    assert "except the free-space floor" in admission
    assert "never cleanup" in admission
