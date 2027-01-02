"""The retention section exists exactly once as live Markdown, and each session index links to it once.

Only that. The wording of the rule is not tested here (hub ruling, RETENTION-FOR-EVERY-WRITER-LAND-1 r2).
"""
from __future__ import annotations

import re
from itertools import takewhile
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
HEADING = "Data retention and purge checks"
ROW = f"| {HEADING} | [agents/testing-and-notes.md](agents/testing-and-notes.md) |"
INDEXES = ["AGENTS.md", "CLAUDE.md"]


def read(name: str) -> str:
    return (ROOT / name).read_text(encoding="utf-8")


def live_lines(text: str) -> list[str]:
    """The lines of `text`, with every line of a code fence or an HTML comment blanked."""
    live, fence, in_comment = [], "", False
    for line in text.splitlines():
        hidden = bool(fence) or in_comment
        if fence:
            if re.fullmatch(rf" {{0,3}}{re.escape(fence[0])}{{{len(fence)},}}[ \t]*", line):
                fence = ""
        elif not in_comment and (opener := re.match(r" {0,3}(`{3,}(?=[^`]*$)|~{3,})", line)):
            fence, hidden = opener.group(1), True
        else:
            for marker in re.findall(r"<!--|--!?>", line):
                in_comment = marker == "<!--"
                hidden = True
        live.append("" if hidden else line)
    return live


def has_one_section(text: str) -> bool:
    # Any live line that is nothing but the heading text counts, so a second heading in another form is seen too.
    return [line for line in live_lines(text) if line.strip("# \t") == HEADING] == [f"## {HEADING}"]


def has_one_index_row(text: str) -> bool:
    lines = live_lines(text)
    tables = [i for i, pair in enumerate(zip(lines, lines[1:]))
              if pair == ("| Section (stable ID) | Now lives in |", "|---|---|")]
    if len(tables) != 1:
        return False
    rows = list(takewhile(lambda line: line.startswith("|"), lines[tables[0]:]))
    return [line for line in rows if HEADING in line] == [ROW]


def test_the_section_exists_exactly_once() -> None:
    assert has_one_section(read("agents/testing-and-notes.md"))


@pytest.mark.parametrize("index", INDEXES)
def test_each_index_links_to_the_section_once(index: str) -> None:
    assert has_one_index_row(read(index))


@pytest.mark.parametrize("old, new, passes", [
    (f"## {HEADING}", f"<!--\n## {HEADING}\n-->", False),
    (f"## {HEADING}", f"~~~md\n## {HEADING}\n~~~", False),
    (f"## {HEADING}", f"````md\n```\n## {HEADING}\n````", False),
    (f"## {HEADING}", f"## {HEADING}\n\n## {HEADING} ##", False),
    (f"## {HEADING}", f"## {HEADING}\n\n{HEADING}\n---", False),
    (f"## {HEADING}", f"<!-- note --!>\n## {HEADING}", True),
    (f"## {HEADING}", f"<!--\n## {HEADING}\n--!>", False),
], ids=["comment", "tilde-fence", "nested-fence", "second-closing-hashes", "second-setext",
        "after-bang-closed-comment", "bang-closed-comment"])
def test_only_a_single_live_heading_passes(old: str, new: str, passes: bool) -> None:
    text = read("agents/testing-and-notes.md")
    assert old in text
    assert has_one_section(text.replace(old, new)) is passes


@pytest.mark.parametrize("index", INDEXES)
@pytest.mark.parametrize("tail", [
    f"\n<!--\n{ROW}\n-->\n", f"\n```\n{ROW}\n```\n", f"\n{ROW}\n", None,
], ids=["comment", "fence", "outside-the-table", "twice-in-the-table"])
def test_an_inert_or_second_index_row_fails(index: str, tail: str | None) -> None:
    text = read(index)
    assert ROW in text
    changed = text.replace(ROW, f"{ROW}\n{ROW}") if tail is None else text.replace(f"{ROW}\n", "") + tail
    assert not has_one_index_row(changed)
