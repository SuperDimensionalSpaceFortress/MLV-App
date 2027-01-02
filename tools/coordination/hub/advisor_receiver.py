#!/usr/bin/env python3
"""Find the adviser comments on GitHub that ask for an answer, and record them (COS-ADVISOR-RECEIVER-1).

Discovery only: it reads one feed and writes one SQLite file. It posts nothing, answers nothing, starts nothing.

    py -3 advisor_receiver.py --repo <owner/name> --state-db <file> --answer-login <login> [--start-at <UTC>] [--until-stopped]

The feed is every comment of the repository's pull requests and issues, oldest change first. It does not depend on
whether a thread is open, closed or merged, nor on how long it is.

The reading place, `read_through`: every comment last changed before it has been read, in its present text.
- It moves in the same transaction that stores the comments of a page, so a stop at any point loses none of them.
- It stays SETTLE_SEC behind GitHub's clock, because GitHub may answer from a copy that is a little old. Those last
  seconds are read again in every pass. A comment that GitHub shows later than that is not found.
- An answer that cannot be read, is cut or misses a page is UNKNOWN: the place does not move past it, and the number
  of open asks is printed as UNKNOWN, never as 0.
- So is a second, not read before, whose changed comments fill a whole page (reason crowded-second). Numbered pages
  could shift unseen while they are read, so they are not used. Later comments are still found: the place stays at
  that second until fewer than a page of its comments are left in it, and a second cursor, `read_past`, keeps how
  far the passes have read beyond it.
- A next page has to go on from the page before and to hold as many comments as that one announced, or it is UNKNOWN.
  GitHub announces a number of pages, so of the last page only that it holds something new. The first answer of a pass
  has nothing to be held against and is believed.
- When GitHub's clock goes back by more than SETTLE_SEC, all records of the repository go and everything is read again from the
  start, because nobody can tell which of them came from rows that are gone. The asks get new `seq` numbers.
- A comment of another repository is UNKNOWN too. After a rename --repo has to name the new one.

One line per pass on stdout. Exit codes: 0 complete, 20 unknown, 3 refused (no record was changed), 2 bad arguments.

Table `asks`, one row per comment; `seq` only grows, so a consumer can read on from the last one it handled.
  written_at, edited_at       GitHub's times: of the comment, and of its present text
  asked_at                    since when it counts as asking: written_at, or the edit when it was read here before
                              without an ask or was withdrawn
  seen_at, change_seen_at     this host's times: when the ask was first stored, and when its present text was
  withdrawn_at                the present text asks for nothing any more
  answer_written_at, answer_seen_at   the answer's own times, NULL while there is none
Of two texts with the same time the one read last counts; the place passes them only when all copies agree.
Not seen here: deleted comments (their rows stay), and the texts of pull-request reviews.

Table `texts` holds every text read of a comment that ever asked or answered, so that an answer is judged by what stood
when it was written. GitHub keeps no earlier texts: of a comment first read after an edit, the text of its writing
time is stored as unknown (empty), and no ask is closed on a guess about it. A thread without an open ask leaves the
state once the last change of an ask or an answer in it is KEEP_DAYS old and was stored that long ago, so every ask can
be read for that long. Behind a full second the times `asked_at` of a note that became an ask can be its writing time.

An ask shown as open without need costs a look, and one closed or passed over in error is lost. So these limits stay:
- A comment that says no ACK is required holds the words of an ask and counts as one.
- An answer with an HTML link or a link defined elsewhere in it closes nothing.
- An answer that does not visibly name its ask closes nothing: not when it is the only ask of the thread, and not when the
  number stands in a hidden comment. Which ask is meant would be a guess.
- A receipt in words that RECEIPT_WORDS does not hold counts as an answer to the ask it names.
- A step back of GitHub's clock by SETTLE_SEC or less is not noticed as one.
- A fence or a comment that starts further in can be quoted text that still counts as an ask (see `own_text`).
When nobody reads stdout any more, the passes go on and the exit code is 20; the results are in the state.
"""
from __future__ import annotations

import argparse
import datetime as dt
import errno
import html
import json
import os
import re
import sqlite3
import subprocess
import sys
import time
from collections.abc import Callable, Container, Iterator
from contextlib import contextmanager, suppress
from pathlib import Path
from typing import BinaryIO, NamedTuple

_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0) if os.name == "nt" else 0

PER_PAGE = 100
MAX_CALLS = 20          # per pass; the next pass begins at the stored place, which passes a page once it has settled
CALL_TIMEOUT_SEC = 45
SETTLE_SEC = 120
KEEP_DAYS = 90
STATE_VERSION = 3
TIME_FORMAT = "%Y-%m-%dT%H:%M:%SZ"
SECOND = dt.timedelta(seconds=1)
FIRST_START = dt.datetime(2008, 1, 1, tzinfo=dt.timezone.utc)   # there was no GitHub before

ADVISOR_RE = re.compile(r"\b(dot|grok|muse)\b", re.IGNORECASE)
ASK_RE = re.compile(
    r"(\b(?:ack\s+or\s+distinguish|please\s+ack|ack/distinguish|ack\s+(?:required|requested|request)\b|"
    r"ack\s*:\s*(?:<\s*[a-z]|plan)|starting\s+with\s+\W{0,4}ack\b|"
    r"within\s+(?:5|five)\s+minutes|incident\s+observation|durable\s+repair\s+proposal|"
    r"material\s+follow-up|real\s+coordination\s+follow-up|remedy\s+contract)"
    r"|^\s{0,3}#{2,3}[^\S\n]+grok[^\S\n]+cos[^\S\n]+asks?(?![\w\u2010\u2011\ufe63\uff0d-]))",   # a heading as it is shown
    re.IGNORECASE | re.MULTILINE,
)
# a comment that starts its line hides all up to its end; one inside a paragraph ends with the paragraph
HIDDEN_RE = re.compile(r"<!---?>|^ {0,3}<!--.*?(?:-->|\Z)|<!--(?:(?!\n[ \t]*\n|<!--).)*?-->", re.DOTALL | re.MULTILINE)
HIDDEN_START_RE = re.compile(r" {0,3}<!--")
# a line that opens an HTML block; its marks are no fences. `alone` opens one only after a blank line.
HTML_BLOCK_RE = re.compile(
    r" {0,3}(?:(?:[-*+]|[0-9]{1,9}[.)])[ \t]+)*(?:<(?P<raw>pre|script|style|textarea)(?=[\s>]|$)"
    r"|</?(?:address|article|aside|base|basefont|blockquote|body|caption|center|col|colgroup|dd|details|dialog|dir|div|dl|dt|"
    r"fieldset|figcaption|figure|footer|form|frame|frameset|h[1-6]|head|header|hr|html|iframe|legend|li|link|main|menu|menuitem|"
    r"nav|noframes|ol|optgroup|option|p|param|section|source|summary|table|tbody|td|tfoot|th|thead|title|tr|track|ul)(?=\s|/?>|$)"
    r"|(?P<alone></?[A-Za-z][A-Za-z0-9-]*(?=[\s/>])[^<>]*>[ \t]*$))", re.IGNORECASE)
LINK_RE = re.compile(   # with a space in the address it is no link, and all of it is shown
    r"(?P<image>!?)\[(?P<label>(?:[^\[\]]|\[[^\[\]]*\])*)\]"
    # `(?!\s)`: a run of white space is taken whole; tried at every length, a long one costs the square of it
    r"\(\s*(?!\s)(?:(?P<address><[^<>\n]*>|(?:[^()\s]|\([^()\s]*\))*)(?:\s+(?!\s)(?:\"[^\"]*\"|'[^']*'|\([^()]*\)))?\s*\)"
    r"|(?<=\s)(?:\"[^\"]*\"|'[^']*'|\([^()]*\))\s*\))")   # a title and no address
# only names that nobody uses as a placeholder: the words in `ACK: <plan or ETA>` have to stay
TAG_RE = re.compile(
    r"(?:</?(?:a|b|i|u|s|p|em|br|del|ins|div|img|kbd|sub|sup|code|span|strong|h[1-6])"
    r"(?:\s+[\w-]+\s*=\s*(?:\"[^\"]*\"|'[^']*'))*\s*/?>)+", re.IGNORECASE)
MARK_RE = re.compile(r"[*`~]+|(?<![^\W_])_+|_+(?![^\W_])")
_LIST = r"(?:(?:[-*+]|[0-9]{1,9}[.)])[ \t]+)*"
# links written in another way; the comment that such a one leads to is not looked up
OTHER_LINK_RE = re.compile(rf"<a\s|^[ \t]*{_LIST}\[(?:\\.|[^\]\\]){{1,999}}\]:", re.IGNORECASE | re.MULTILINE)
QUOTE_RE = re.compile(rf"(?:[ \t]*{_LIST}>)+")   # also inside a list item, and a quote in a quote
LAZY_RE = re.compile(rf" {{0,4}}{_LIST}(?!`{{3}})[*_`\"'(]*[^\W_]")   # a quoted line that the next plain line can run on from
FENCE_RE = re.compile(rf" {{0,3}}{_LIST}(`{{3,}}|~{{3,}})(.*)")
# starts a block of its own
BLOCK_RE = re.compile(r"[ \t]*(?:#{1,6}[ \t]|[-*+][ \t]|[0-9]{1,9}[.)][ \t]|`{3}|~{3}|[-*_]{3}|\||<)")
NO_ASK_HEADS = ("**Evidence packet", "**Review leg:", "## Adversary verdict:", "RED/GREEN ")
# `ACK / ...` is how some replies start: no ask, and no answer, which starts `ACK:`. `ACK/DISTINGUISH ...` asks.
REPLY_RE = re.compile(r"[\ufeff\s]*(?:ACK|DISTINGUISH)\s*(?::|/(?!\s*DISTINGUISH\b))")
ANSWER_RE = re.compile(r"\ufeff?(?:[^\S\n]*\n)* {0,3}(ACK|DISTINGUISH):\s*\S")   # further in it is shown as code
# an answer that opens as a delivery receipt
RECEIPT_RE = re.compile(
    r"[\ufeff\s]*\w+:\W*(?:(?:this|it)\s+is\s+)?(?:(?:only|just)\s+)?(?:(?:a|the)\s+)?(?:bare\s+)?delivery\s+receipt\b", re.IGNORECASE)
# or one made of these words only, which say it was received and no more
RECEIPT_WORDS = frozenset(
    "ack acknowledged all and ask clear comment copy delivered details do for forwarded got have i is issuecomment it loud message "
    "noted ok okay pending received roger seen thank thanks that the this to understood we will you your".split())
EMOJI_RE = re.compile(r":[a-z0-9_+-]+:")
UNSEEN_RE = re.compile("[\u00ad\u200b-\u200f\u2060-\u2064\ufeff]")   # characters without a width
# or that calls itself only one, at the end of a clause and not where the words are spoken of
ONLY_RECEIPT_RE = re.compile(
    r"(?:\bdelivery\s+receipt\s+only\b"
    r"|\b(?:(?:this|it)\s+is|only|just)\s+(?:(?:only|just)\s+)?(?:(?:a|the)\s+)?(?:bare\s+)?delivery\s+receipt\b)"
    r"(?=\s*(?:$|[.,;:!?)\]*_\u2013\u2014-]))", re.IGNORECASE)
SPOKEN_OF_RE = re.compile(r'"[^"\n]*"|\u201c[^\u201c\u201d\n]*\u201d|`[^`\n]*`')   # no opening mark inside: linear
LONG_NUMBER_RE = re.compile(r"&#([0-9]{8,})")
GITHUB_LINK_RE = re.compile(
    r"(?:https?://[^\s<>()\[\]\"'`]+|(?<![\w./-])(?:www\.|api\.)?github\.com/[^\s<>()\[\]\"'`]+)", re.IGNORECASE)
HEADER_NAME_RE = re.compile(r"[!#$%&'*+.^_`|~0-9A-Za-z-]+")
LINK_ENTRY_RE = re.compile(r'\s*<([^<>]*)>((?:\s*;\s*[\w-]+\s*=\s*(?:"[^"]*"|[^\s;,"]+))*)\s*(?:,|$)')
LINK_PARAM_RE = re.compile(r';\s*([\w-]+)\s*=\s*(?:"([^"]*)"|([^\s;,"]+))')   # one by one, so a quoted value stays whole
LOGIN_RE = re.compile(r"[A-Za-z0-9][A-Za-z0-9_-]*(?:\[bot\])?")
DELETED = "(deleted account)"   # no account can have that name
# a whole link address that leads to a comment of the feed: (repository, thread, number) or (repository, number)
FEED_LINK_RE = re.compile(
    r"(?:www\.)?github\.com/([^/]+/[^/]+)/(?:issues|pull)/([0-9]{1,18})(?:\?[^#]*)?#issuecomment-([0-9]{1,18})"
    r"|api\.github\.com/repos/([^/]+/[^/]+)/issues/comments/([0-9]{1,18})")
# by itself, not as the end of a path that can lead to another thread
CITED_LINK_RE = re.compile(r"(?<![\w/#-])#?issuecomment-([0-9]{1,18})(?!\w)")
NUMBER_RE = re.compile(r"(?<![\w-])[0-9]{1,18}(?!\w)")
# lines far in after a blank line: code, or the next paragraph of a list item; neither way do they name anything
INDENTED_RE = re.compile(r"^[ \t]*\n(?:(?: {4}| {0,3}\t).*(?:\n|\Z))+", re.MULTILINE)

SCHEMA = (
    """CREATE TABLE asks (
        seq INTEGER PRIMARY KEY AUTOINCREMENT,
        repo TEXT NOT NULL, comment_id INTEGER NOT NULL, thread INTEGER NOT NULL, url TEXT NOT NULL,
        author TEXT NOT NULL, advisor TEXT NOT NULL, body TEXT NOT NULL,
        written_at TEXT NOT NULL, asked_at TEXT NOT NULL, edited_at TEXT NOT NULL,
        seen_at TEXT NOT NULL, change_seen_at TEXT NOT NULL, withdrawn_at TEXT,
        answer_comment_id INTEGER, answer_kind TEXT, answer_written_at TEXT, answer_seen_at TEXT,
        UNIQUE (repo, comment_id))""",
    "CREATE INDEX asks_thread ON asks (repo, thread)",
    # asks: 1 when the text asks; kind: ACK or DISTINGUISH when it answers; original: 1 for the text of the writing time
    """CREATE TABLE texts (
        repo TEXT NOT NULL, comment_id INTEGER NOT NULL, from_at TEXT NOT NULL, thread INTEGER NOT NULL, author TEXT NOT NULL,
        original INTEGER NOT NULL, asks INTEGER NOT NULL, kind TEXT, body TEXT NOT NULL, seen_at TEXT NOT NULL,
        stored_at TEXT NOT NULL,
        PRIMARY KEY (repo, comment_id, from_at))""",
    "CREATE INDEX texts_thread ON texts (repo, thread)",
    # the newest version read of every comment, whatever it says, so that an older copy cannot bring an old text back;
    # a row that the reading has passed goes, because no answer of GitHub reaches back there
    """CREATE TABLE versions (
        repo TEXT NOT NULL, comment_id INTEGER NOT NULL, edited_at TEXT NOT NULL,
        PRIMARY KEY (repo, comment_id)) WITHOUT ROWID""",
    # done_through: how far a reading that reached the end of the feed had got; whole_through: the same, of one that no
    # full second kept from reading every comment; served_at: the latest time of GitHub's clock seen
    """CREATE TABLE places (
        repo TEXT PRIMARY KEY, start_at TEXT NOT NULL, read_through TEXT NOT NULL, last_pass_at TEXT, last_status TEXT,
        last_reason TEXT, read_past TEXT, done_through TEXT, whole_through TEXT, served_at TEXT NOT NULL DEFAULT '')""",
)


class Unknown(Exception):
    """GitHub's answer does not say what there is to read."""

    def __init__(self, reason: str, detail: object = ""):
        super().__init__(reason)
        self.reason, self.detail = reason, str(detail)


class Refused(Exception):
    """Ended before any record was changed."""


class Comment(NamedTuple):
    id: int
    thread: int
    url: str
    author: str
    body: str
    written: dt.datetime
    edited: dt.datetime


class Page(NamedTuple):
    served: dt.datetime
    comments: list[Comment]
    more: bool
    least: int   # how many comments there are from `since` on, as far as the answer says: at least, and at most
    most: int


Fetch = Callable[[dt.datetime, int], bytes]   # (since, page size) -> GitHub's raw answer with its headers
Clock = Callable[[], dt.datetime]


def utc_now() -> dt.datetime:
    return dt.datetime.now(dt.timezone.utc)


def iso(when: dt.datetime) -> str:
    return when.astimezone(dt.timezone.utc).strftime(TIME_FORMAT)


def parse_time(text: str) -> dt.datetime:
    when = dt.datetime.strptime(text, TIME_FORMAT).replace(tzinfo=dt.timezone.utc)
    if iso(when) != text:   # strptime also takes small letters and short numbers, which would not sort as stored
        raise ValueError(f"time {text!r}")
    return when


def own_text(body: str, contained: bool = False) -> str:
    """The body without what it quotes: `>` lines, the lines that run on from them, and fenced blocks.

    A fence that is never closed hides nothing. Marks inside a hidden comment quote nothing.

    Whether a fence or a comment that starts further in belongs to a list item is not followed here. With `contained`
    comes the second reading: it ends with the first line that stands less far in, and a line of an HTML block opens
    no fence. An ask that either reading shows counts; a number or an answer only when both show it.
    """
    kept: list[str] = []
    fenced: list[str] = []
    fence = block = ""   # block: what ends the open HTML block, a line break for the next blank line
    depth = 0            # how far in the open fence or comment started
    blank = True
    hidden = quoting = quoted_fence = listed = False
    for line in re.split(r"\r\n?|\n", body):
        deep = line.startswith(("    ", "\t"))   # so far in that outside a list it is code
        after_blank, blank = blank, not line.strip()
        if contained and not blank and len(line) - len(line.lstrip(" \t")) < depth:
            if hidden:
                kept.append("-->")   # closed here, so that it hides no further
            fence, fenced, hidden, depth = "", [], False, 0
        if fence and listed and line[:1].strip():
            fence, fenced = "", []   # the list item has ended, and its fence with it
        if fence:
            fenced.append(line)
            end = line.strip()
            if end.startswith(fence) and not end.strip(fence[0]) and (listed or not deep):
                fence, fenced = "", []
            continue
        mark = FENCE_RE.match(line)
        if hidden or HIDDEN_START_RE.match(line):
            if not hidden:
                depth = len(line) - len(line.lstrip(" \t"))
            kept.append(line)
            hidden, quoting, quoted_fence = "-->" not in line, False, False
            continue
        quote = QUOTE_RE.match(line)
        if quote:
            quoted = line[quote.end():]
            quoted_fence ^= bool(FENCE_RE.match(quoted))
            quoting = not quoted_fence and not deep and bool(LAZY_RE.match(quoted))
            continue
        quoted_fence = False
        # a plain line right after a quoted one is shown as part of the quote
        quoting = quoting and bool(line.strip()) and not BLOCK_RE.match(line)
        if quoting:
            continue
        if contained:
            opens = None if block else HTML_BLOCK_RE.match(line)
            if opens and (after_blank or not opens["alone"]):
                block = f"</{opens['raw'].lower()}>" if opens["raw"] else "\n"
            if block:
                kept.append(line)
                if blank if block == "\n" else block in line.lower():
                    block = ""
                continue
        if mark and not (mark.group(1)[0] == "`" and "`" in mark.group(2)):
            fence, fenced, listed, depth = mark.group(1), [line], bool(line[:mark.start(1)].strip()), mark.start(1)
        else:
            kept.append(line)
    return "\n".join(kept + [line for line in fenced if not QUOTE_RE.match(line)])


def drop(pattern: re.Pattern, text: str) -> str:
    """The text without these marks; two words that only a mark keeps apart stay two words."""
    def gap(mark: re.Match) -> str:
        return " " if text[mark.start() - 1:mark.start()].isalnum() and text[mark.end():mark.end() + 1].isalnum() else ""

    return pattern.sub(gap, text)


def unescape(text: str) -> str:
    """html.unescape, which raises on a character number of thousands of digits; eight already say: no character."""
    return html.unescape(LONG_NUMBER_RE.sub(lambda found: "&#" + (found[1].lstrip("0")[:8] or "0"), text))


def spelled_out(text: str) -> str:
    return UNSEEN_RE.sub("", unescape(text))


def link_label(found: re.Match) -> str:
    return "" if found["image"] else found["label"]


def visible_text(body: str, link: Callable[[re.Match], str] = link_label, contained: bool = False) -> str:
    """What a reader sees as the writer's own words; every rule about the wording goes by this text.

    Left out are quotes, hidden comments, the addresses of links and HTML tags, and entities are spelled out. `link`
    gives the text that stands for a link. The marks of emphasis and code are still there.
    """
    return shown_text(own_text(body, contained), link)


def shown_text(own: str, link: Callable[[re.Match], str]) -> str:
    """`visible_text` of what `own_text` has left."""
    return spelled_out(drop(TAG_RE, LINK_RE.sub(link, HIDDEN_RE.sub("", own))))


def advisor_asking(body: str) -> str | None:
    """The adviser a comment speaks for when it asks for an answer, else None."""
    for contained in (False, True):
        own = own_text(body, contained)
        if REPLY_RE.match(own) or own.lstrip().startswith(NO_ASK_HEADS):
            continue
        if not ASK_RE.search(drop(MARK_RE, visible_text(body, contained=contained))):
            continue
        name = ADVISOR_RE.search(drop(MARK_RE, spelled_out(own)))   # also in a hidden comment
        if name:
            return name.group(1).lower()
    return None


def answer_kind(body: str) -> str | None:
    """ACK or DISTINGUISH when a comment is an answer with content; a delivery receipt answers nothing."""
    match = ANSWER_RE.match(body)
    if not match or any(only_received(visible_text(body, contained=contained)) for contained in (False, True)):
        return None
    return match.group(1)


def only_received(shown: str) -> bool:
    """Whether what is shown of a reply says no more than that it was received."""
    said = drop(MARK_RE, shown)
    if RECEIPT_RE.match(said) or ONLY_RECEIPT_RE.search(drop(MARK_RE, SPOKEN_OF_RE.sub("it", shown))):
        return True
    words = re.findall(r"[^\W_]+", EMOJI_RE.sub(" ", GITHUB_LINK_RE.sub(" ", said.partition(":")[2])))
    # an address or a long number only names something
    return all(word.lower() in RECEIPT_WORDS or (word.isdigit() and len(word) >= 9) for word in words)


def gh_fetch(repo: str) -> Fetch:
    def fetch(since: dt.datetime, size: int) -> bytes:
        path = f"repos/{repo}/issues/comments?sort=updated&direction=asc&per_page={size}&since={iso(since)}"
        try:
            proc = subprocess.run(
                ["gh", "api", "--include", "--method", "GET", "--hostname", "github.com", path],
                stdin=subprocess.DEVNULL, capture_output=True, timeout=CALL_TIMEOUT_SEC, creationflags=_NO_WINDOW,
            )
        except subprocess.TimeoutExpired:
            raise Unknown("gh-timeout") from None
        except OSError as exc:
            raise Unknown("gh-not-started", type(exc).__name__) from exc
        if proc.returncode != 0:
            raise Unknown("gh-failed", f"rc={proc.returncode} {proc.stderr.decode('utf-8', 'replace').strip()}")
        return proc.stdout
    return fetch


def parse_comment(row: dict, repo: str) -> Comment:
    there = re.fullmatch(r"https://api\.github\.com/repos/([^/]+/[^/]+)/issues/([1-9][0-9]{0,17})", row["issue_url"])
    if there.group(1).lower() != repo.lower():
        raise Unknown("answer-from-another-repository", there.group(1))
    number, body, user = int(there.group(2)), row["body"], row["user"]
    if type(row["id"]) is not int or not 0 < row["id"] < 2**63:
        raise ValueError("id")
    address = rf"https://github\.com/{re.escape(repo)}/(?:issues|pull)/{number}#issuecomment-{row['id']}"
    if not re.fullmatch(address, row["html_url"], re.IGNORECASE | re.ASCII):
        raise ValueError("address")
    author = DELETED if user is None else user["login"]
    if not isinstance(author, str) or not author:
        raise ValueError("author")
    if not isinstance(body, str):
        raise ValueError("text")   # read as empty, it would withdraw the ask it stands for
    written, edited = parse_time(row["created_at"]), parse_time(row["updated_at"])
    if edited < written:
        raise ValueError("times")
    # an unpaired surrogate is legal JSON that SQLite cannot store
    return Comment(row["id"], number, row["html_url"], author, body.encode("utf-8", "replace").decode("utf-8"), written, edited)


def link_relations(value: str) -> dict[str, str]:
    """The relations a Link header names, with their addresses. One that cannot be read whole could hide that there is a next page."""
    at, relations = 0, {}
    while at < len(value) or not relations:
        entry = LINK_ENTRY_RE.match(value, at)
        params = LINK_PARAM_RE.findall(entry.group(2)) if entry else []
        named = next((f"{quoted}{bare}".lower().split() for name, quoted, bare in params if name.lower() == "rel"), [])
        if not named:
            raise ValueError("link")
        relations.update(dict.fromkeys(named, entry.group(1)))
        at = entry.end()
    return relations


def parse_page(raw: bytes, repo: str, since: dt.datetime, size: int) -> Page:
    split = re.search(rb"\r?\n\r?\n", raw)
    if not split or not re.match(rb"HTTP/[0-9](?:\.[0-9])? 200[ \r\n]", raw):
        raise Unknown("answer-not-200", raw[:40])
    headers: dict[str, str] = {}
    for line in raw[:split.start()].decode("latin-1").split("\n")[1:]:
        name, colon, value = line.partition(":")
        if not colon or not HEADER_NAME_RE.fullmatch(name):
            raise Unknown("answer-unreadable", f"header {line!r}")
        key = name.strip().lower()
        headers[key] = f"{headers[key]}, {value.strip()}" if key in headers else value.strip()
    try:
        # only the one form that names GMT: any other could be read as this host's time
        served = dt.datetime.strptime(headers["date"], "%a, %d %b %Y %H:%M:%S GMT").replace(tzinfo=dt.timezone.utc)
        if "content-length" in headers and int(headers["content-length"]) != len(raw) - split.end():
            raise ValueError("length")   # gh leaves it out when it unpacks an answer
        rows = json.loads(raw[split.end():].decode("utf-8"))
        if not isinstance(rows, list):
            raise ValueError("not a list")
        comments = [parse_comment(row, repo) for row in rows]
        links = headers.get("link")
        relations = {} if links is None else link_relations(links)
    except (ValueError, KeyError, TypeError, AttributeError, IndexError, OverflowError, RecursionError) as exc:
        raise Unknown("answer-unreadable", f"{type(exc).__name__}: {exc}") from exc
    times = [since, *(c.edited for c in comments)]
    if times != sorted(times) or len({c.id for c in comments}) != len(comments):
        raise Unknown("answer-not-in-order")
    more = len(comments) >= size or "next" in relations
    if more and not comments:
        raise Unknown("page-missing")
    least = most = count = len(comments)
    if "next" in relations:   # a request never names a page, so this is the first one, and every page but the last is as long
        last = re.search(r"[?&]page=([0-9]{1,9})(?:&|$)", relations.get("last", ""))
        pages = max(2, int(last.group(1))) if last else 2
        least, most = (pages - 1) * count + 1, pages * count if last else sys.maxsize
    return Page(served, comments, more, least, most)


@contextmanager
def transaction(conn: sqlite3.Connection) -> Iterator[None]:
    try:
        conn.execute("BEGIN IMMEDIATE")
        yield
        conn.execute("COMMIT")
    except BaseException:
        if conn.in_transaction:
            conn.execute("ROLLBACK")
        raise


def store_comment(conn: sqlite3.Connection, repo: str, c: Comment, seen: str, stored: str, read_from: str, whole_through: str) -> None:
    """Store what the comment says now, unless a newer version of it has been read already."""
    key = (repo, c.id)
    written, edited = iso(c.written), iso(c.edited)
    newest = conn.execute(
        """SELECT MAX(at) FROM (SELECT edited_at AS at FROM versions WHERE repo = ? AND comment_id = ?
           UNION ALL SELECT from_at FROM texts WHERE repo = ? AND comment_id = ?)""", key * 2).fetchone()[0]
    if newest and edited < newest:
        return
    conn.execute("INSERT OR REPLACE INTO versions VALUES (?, ?, ?)", (*key, edited))

    advisor, kind = advisor_asking(c.body), answer_kind(c.body)
    followed = conn.execute("SELECT 1 FROM texts WHERE repo = ? AND comment_id = ?", key).fetchone()
    # read before and neither asked nor answered then, it does so since the edit
    # Only a reading that reached the end says so: while one is under way a comment can move behind its place unread. And
    # only one without a full second, which can have held the comment unread. Only `asked_at` goes by this.
    read_before = newest is not None or read_from <= written < whole_through
    if advisor or kind or followed:
        # a comment that was read without an ask or an answer had another text then, even within the same second
        first = written if newest is None or followed else None
        texts = [(edited, advisor is not None, kind, c.body)]
        if newest is None and written != edited:   # what it said when written is not known
            texts.append((written, False, None, ""))
        # another text within the same second is an edit, whatever that second was: `original` goes, and so do its times
        conn.executemany(
            """INSERT INTO texts VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
               ON CONFLICT (repo, comment_id, from_at) DO UPDATE SET
                   original = texts.original AND texts.body = excluded.body, asks = excluded.asks, kind = excluded.kind, body = excluded.body,
                   seen_at = CASE WHEN texts.body = excluded.body THEN texts.seen_at ELSE excluded.seen_at END,
                   stored_at = CASE WHEN texts.body = excluded.body THEN texts.stored_at ELSE excluded.stored_at END""",
            [(*key, at, c.thread, c.author.lower(), at == first, asks, said, body, seen, stored) for at, asks, said, body in texts])
    # an account can be renamed; the name it has now is the one that counts
    conn.execute("UPDATE texts SET author = ? WHERE repo = ? AND comment_id = ?", (c.author.lower(), *key))
    conn.execute("UPDATE asks SET author = ? WHERE repo = ? AND comment_id = ?", (c.author, *key))

    known = conn.execute("SELECT edited_at, body, withdrawn_at FROM asks WHERE repo = ? AND comment_id = ?", key).fetchone()
    if known is None:
        if advisor:
            conn.execute(
                """INSERT INTO asks (repo, comment_id, thread, url, author, advisor, body, written_at, asked_at, edited_at, seen_at, change_seen_at)
                   VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)""",
                (*key, c.thread, c.url, c.author, advisor, c.body, written, edited if read_before else written, edited, seen, seen))
    elif (edited, c.body) != known[:2]:
        conn.execute(
            """UPDATE asks SET advisor = COALESCE(?1, advisor), body = ?2, change_seen_at = ?4, withdrawn_at = ?5, edited_at = ?3,
                   asked_at = CASE WHEN ?1 IS NOT NULL AND withdrawn_at IS NOT NULL THEN ?3 ELSE asked_at END   -- it asks again
               WHERE repo = ?6 AND comment_id = ?7""",
            (advisor, c.body, edited, seen, None if advisor else known[2] or edited, *key))


def cited_ids(body: str, asks: Container[int], repo: str, thread: int | None = None) -> set[int]:
    """The comments an answer names in what is visible of it: every linked one of this thread, and every known ask by its number.

    Of a link only the comment it leads to counts, not its label. An answer with a link in another form (OTHER_LINK_RE)
    names nothing. Only what both readings of `own_text` show names anything, and nothing named in lines that stand
    four spaces in after a blank line.
    """
    first, second = (cited_in(body, asks, repo, thread, contained) for contained in (False, True))
    return first & second


def cited_in(body: str, asks: Container[int], repo: str, thread: int | None, contained: bool) -> set[int]:
    """`cited_ids` in one reading of the body."""
    own = own_text(body, contained)
    if OTHER_LINK_RE.search(HIDDEN_RE.sub("", own)):
        return set()
    linked: set[int] = set()

    def take(link: re.Match) -> str:
        address = re.sub(r"^https?://", "", link.group(0).lower()).rstrip(".,;:!?*_~|")
        comment = FEED_LINK_RE.fullmatch(address)
        if comment:
            where, page, number, api_where, api_number = comment.groups()
            if (where or api_where) == repo.lower() and (thread is None or page is None or int(page) == thread):
                linked.add(int(number or api_number))
        return " "

    def follow(link: re.Match) -> str:
        address = unescape(link["address"] or "").strip("<>")
        if address.startswith("/"):
            address = "https://github.com" + address
        if address.startswith("#"):   # in this thread
            linked.update(int(n) for n in CITED_LINK_RE.findall(address))
        elif whole := GITHUB_LINK_RE.fullmatch(address):
            take(whole)
        return " "

    # taken out after the fences have been read: one of their closing marks can stand this far in
    text = GITHUB_LINK_RE.sub(take, shown_text(INDENTED_RE.sub("\n", own), follow))
    return linked | {int(n) for n in CITED_LINK_RE.findall(text)} | {int(n) for n in NUMBER_RE.findall(text) if int(n) in asks}


def assign_answers(conn: sqlite3.Connection, repo: str, thread: int, answer_logins: set[str]) -> None:
    """Give each ask of the thread the first answer to its present text, by going through the stored texts in their order.

    An answer belongs to the asks it names. One that names none closes nothing: which ask it means would be a guess, and
    comments that nobody has read yet can have been asking too.
    A new text of an ask is unanswered. A new text of an answer gives up the asks it no longer names, keeps its time
    for the others, and answers from then on those it did not name before. A comment that asks no longer answers.

    An empty original text is one that was never read. An answer first read after an edit may have been written as it
    reads now, so it takes no ask whose text was edited since.
    """
    written = dict(conn.execute("SELECT comment_id, written_at FROM asks WHERE repo = ? AND thread = ?", (repo, thread)))
    if not written:
        return
    # Within one second only the originals have an order, their ids; an edited answer comes before and an edited ask after them.
    texts = conn.execute(
        """SELECT comment_id, from_at, original, author, asks, kind, body, seen_at FROM texts WHERE repo = ? AND thread = ?
           ORDER BY from_at, CASE WHEN original THEN 1 WHEN kind IS NOT NULL THEN 0 ELSE 2 END, comment_id""", (repo, thread)).fetchall()
    asking: dict[int, dict[int, tuple[str, str]]] = {}   # ask -> its answers, first one first: id -> (time, seen)
    said: dict[int, tuple[str, str, set[int]]] = {}      # answer -> (kind, time of its last text, the comments named there)
    stands: dict[int, tuple[str, int]] = {}              # ask -> (time of its present text, whether that is the original)
    unread: dict[int, str] = {}                          # comment whose original was never read -> its writing time
    for number, at, original, author, asks, kind, body, seen in texts:
        if original and not body:
            unread[number] = at
            continue
        unknown = unread.pop(number, None)
        asking.pop(number, None)
        before = said.pop(number, None)
        named = cited_ids(body, written, repo, thread) if kind and author in answer_logins else set()
        for ask, answers in asking.items():
            if ask not in named:
                answers.pop(number, None)
        if asks:
            asking[number], stands[number] = {}, (at, original)
        if not named:
            continue
        said[number] = (kind, at, named)
        # An ask written after the last text cannot have been meant there, whatever that text says.
        mine = [ask for ask in asking if ask in named and (before is None or ask not in before[2] or before[1] < written[ask])]
        if unknown:
            mine = [ask for ask in mine if stands[ask][1] or stands[ask][0] < unknown]
        for ask in mine:
            asking[ask].setdefault(number, (at, seen))
    for ask in written:
        answer = next(iter(asking.get(ask, {}).items()), None)
        found = (answer[0], said[answer[0]][0], *answer[1]) if answer else (None,) * 4
        conn.execute(
            """UPDATE asks SET answer_comment_id = ?, answer_kind = ?, answer_written_at = ?, answer_seen_at = ?
               WHERE repo = ? AND comment_id = ?""", (*found, repo, ask))


def forget_old(conn: sqlite3.Connection, repo: str, place: dt.datetime, done: dt.datetime, served: dt.datetime) -> None:
    """Keep the state bounded. An open ask is never forgotten, nor is anything in its thread.

    What changes here are the texts in `texts`, of comments that asked or answered; a new plain comment keeps nothing. A
    thread with such a change at or after the place can be read again, so it stays: forgetting it would report its asks
    anew. It is also kept for KEEP_DAYS from its last change and from when that was stored (both by GitHub's clock), so
    that an ask read late can still be read from here. Versions go once a reading to the end has passed them.
    """
    keep = dt.timedelta(days=KEEP_DAYS)
    conn.execute("DELETE FROM versions WHERE repo = ? AND edited_at < ?", (repo, iso(done - SECOND)))
    old = conn.execute(
        """SELECT thread FROM texts WHERE repo = ?1 GROUP BY thread HAVING MAX(from_at) < ?2 AND MAX(stored_at) < ?3 AND NOT EXISTS (
               SELECT 1 FROM asks WHERE asks.repo = ?1 AND asks.thread = texts.thread AND withdrawn_at IS NULL AND answer_comment_id IS NULL)""",
        (repo, iso(min(place - SECOND, served - keep)), iso(served - keep))).fetchall()
    for table in ("asks", "texts"):
        conn.executemany(f"DELETE FROM {table} WHERE repo = ? AND thread = ?", [(repo, thread) for (thread,) in old])


def assign_all(conn: sqlite3.Connection, repo: str, answer_logins: set[str]) -> None:
    """The accounts that may answer can be others than in the last run."""
    with transaction(conn):
        for (thread,) in conn.execute("SELECT DISTINCT thread FROM asks WHERE repo = ?", (repo,)).fetchall():
            assign_answers(conn, repo, thread, answer_logins)
        conn.execute("UPDATE places SET last_status = 'unknown', last_reason = 'pass-not-finished' WHERE repo = ?", (repo,))


def read_pass(
    conn: sqlite3.Connection, repo: str, fetch: Fetch, answer_logins: set[str], clock: Clock = utc_now,
    settle_sec: int = SETTLE_SEC, per_page: int = PER_PAGE, max_calls: int = MAX_CALLS,
) -> None:
    """Read from the stored place to the end of the feed, or raise Unknown; what was read whole until then is stored.

    The next page starts at the last time read, not at a page number: a comment edited in between moves to the end and
    would shift the rest over the edge of a numbered page.
    """
    settle = dt.timedelta(seconds=settle_sec)
    read_from, read_through, read_past, done_through, whole_through, served_at = conn.execute(
        "SELECT start_at, read_through, read_past, done_through, whole_through, served_at FROM places WHERE repo = ?", (repo,)).fetchone()
    start, place = parse_time(read_from), parse_time(read_through)
    past = parse_time(read_past) if read_past else None   # read up to here, beyond a full second that holds the place
    done = parse_time(done_through) if done_through else start
    at = read_up_to = place
    crowded: dt.datetime | None = None
    before: dict[int, dt.datetime] | None = None   # the page before, if the next one has to go on from it: id -> time
    due = 0                                        # how many comments at least it said there are after its own
    for call in range(max_calls):
        since = at - SECOND   # so that it does not matter whether GitHub takes `since` as inclusive
        page = parse_page(fetch(since, per_page), repo, since, per_page)
        if place > page.served or served_at > iso(page.served + settle):
            # GitHub's clock went back behind what was read. What was derived from rows that may be gone cannot be told
            # from the rest, so nothing of it stays, and the passes from now on read everything again from the start.
            with transaction(conn):
                for table in ("asks", "texts", "versions"):
                    conn.execute(f"DELETE FROM {table} WHERE repo = ?", (repo,))
                conn.execute("""UPDATE places SET read_through = start_at, read_past = NULL, done_through = NULL, whole_through = NULL, served_at = '',
                                last_status = 'unknown', last_reason = 'pass-not-finished' WHERE repo = ?""", (repo,))
            raise Unknown("place-in-future", iso(place))
        if before is not None:
            reached = max(before.values())
            anchor = {number for number, edited in before.items() if edited == reached}   # shown again, as `since` is earlier
            again = sum(c.id in before for c in page.comments)   # also one edited since: it is no comment more
            if (not anchor <= {c.id for c in page.comments} or page.most - again < due
                    or page.comments[0].edited > reached and len(page.comments) >= per_page):
                # not what the page before announced: rows can be missing
                raise Unknown("page-missing", iso(reached))
        if page.comments and page.comments[-1].edited > page.served + settle:
            raise Unknown("answer-from-the-future", iso(page.comments[-1].edited))
        now = clock()
        last = next_at = page.comments[-1].edited if page.more else None
        before, due = {c.id: c.edited for c in page.comments} if page.more else None, page.least - len(page.comments)
        if last is not None and last <= at:
            # The page ends where it began. With rows of two seconds it began one second early, and the next one holds
            # the later second whole; with rows of one second nobody can tell how many more that second has, which
            # matters only if that second has not been read already.
            next_at = at + SECOND   # its request begins at `at`, so no later second is passed over
            if page.comments[0].edited == last:
                before = None
                if last >= read_up_to and crowded is None:
                    crowded = last
                    if past:   # what lies between has been read: go on where the passes before had got to
                        next_at = max(next_at, min(past, page.served - settle))
        # forward as far as both clocks allow; back when GitHub's clock went back, but never before the start
        if crowded is None:
            place = max(start, min(max(place, min(last or now, now - settle)), page.served - settle))
        else:
            past = max(start, min(max(past or at, min(last or now, now - settle)), page.served - settle))
        if past and past <= place:
            past = None
        if next_at is None:
            # The end of the feed. Beyond a full second the next pass walks again: another second there may have
            # been full too, and one that has shrunk since is read then.
            done, past = past or place, None
        with transaction(conn):
            for comment in page.comments:
                if comment.edited >= start:
                    store_comment(conn, repo, comment, iso(now), iso(page.served), read_from, whole_through or read_from)
            for thread in {c.thread for c in page.comments}:
                assign_answers(conn, repo, thread, answer_logins)
            if next_at is None or call == max_calls - 1:
                forget_old(conn, repo, place, done, page.served)
            # the list changes with this page: no earlier `complete` may stand beside it until the pass says so again
            whole = iso(place) if next_at is None and crowded is None else whole_through
            served_at = max(served_at, iso(page.served))
            conn.execute("""UPDATE places SET read_through = ?, read_past = ?, done_through = ?, whole_through = ?, served_at = ?,
                            last_status = 'unknown', last_reason = 'pass-not-finished' WHERE repo = ?""",
                         (iso(place), past and iso(past), iso(done), whole, served_at, repo))
        if next_at is None:
            if crowded is not None:
                raise Unknown("crowded-second", iso(crowded))
            return
        at = next_at
    raise Unknown("page-limit", f"calls={max_calls}")


def say(line: str) -> bool:
    """False when nobody reads stdout any more. The passes go on without it, and their results are in the state."""
    try:
        print(line, flush=True)
    except OSError:
        sys.stdout = None   # or the exit would fail on what is still in its buffer
    return sys.stdout is not None


def report_pass(conn: sqlite3.Connection, repo: str, fetch: Fetch, answer_logins: set[str], clock: Clock = utc_now) -> int:
    """One pass and its line. Whatever goes wrong is UNKNOWN, so that a loop goes on and nobody reads it as no asks."""
    last_seq = "SELECT COALESCE((SELECT seq FROM sqlite_sequence WHERE name = 'asks'), 0)"   # rows can have been forgotten since
    before = after = open_asks = place = "UNKNOWN"
    status, reason, detail = "complete", "-", ""
    try:
        before = conn.execute(last_seq).fetchone()[0]
        read_pass(conn, repo, fetch, answer_logins, clock)
    except Unknown as exc:
        status, reason, detail = "unknown", exc.reason, exc.detail
    except Exception as exc:  # noqa: BLE001
        status, reason, detail = "unknown", "state-failed" if isinstance(exc, sqlite3.Error) else "internal-error", f"{type(exc).__name__}: {exc}"
    try:
        with transaction(conn):
            after = conn.execute(last_seq).fetchone()[0]
            still_open = conn.execute(
                "SELECT COUNT(*) FROM asks WHERE repo = ? AND withdrawn_at IS NULL AND answer_comment_id IS NULL", (repo,)).fetchone()[0]
            place = conn.execute("SELECT read_through FROM places WHERE repo = ?", (repo,)).fetchone()[0]
            conn.execute("UPDATE places SET last_pass_at = ?, last_status = ?, last_reason = ? WHERE repo = ?", (iso(clock()), status, reason, repo))
        open_asks = still_open if status == "complete" else "UNKNOWN"
    except sqlite3.Error as exc:
        status, reason, detail, open_asks = "unknown", "state-failed", f"{type(exc).__name__}: {exc}", "UNKNOWN"
    new = after - before if isinstance(before, int) and isinstance(after, int) else "UNKNOWN"
    said = say(f"ADVISOR_RECEIVER status={status} reason={reason} new={new} open={open_asks} read_through={place}"
               + (f" detail={ascii(detail[:200])}" if detail else ""))
    return 0 if said and status == "complete" else 20


def take_lock(path: Path) -> BinaryIO | None:
    """The open lock file, or None when another process holds it. The system lets go of it when the process ends."""
    handle = open(path, "a+b")
    try:
        if os.name == "nt":
            import msvcrt
            handle.seek(0)
            msvcrt.locking(handle.fileno(), msvcrt.LK_NBLCK, 1)
        else:
            import fcntl
            fcntl.flock(handle, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError as exc:
        handle.close()
        if exc.errno in (errno.EACCES, errno.EAGAIN, errno.EDEADLK):   # held by another; anything else is a failure
            return None
        raise
    return handle


def layout(conn: sqlite3.Connection) -> set[tuple[str, str, str]]:
    return set(conn.execute("SELECT type, name, sql FROM sqlite_master WHERE name NOT LIKE 'sqlite!_%' ESCAPE '!'"))


def own_layout() -> set[tuple[str, str, str]]:
    conn = sqlite3.connect(":memory:")
    try:
        for statement in SCHEMA:
            conn.execute(statement)
        return layout(conn)
    finally:
        conn.close()


def open_state(path: Path, repo: str, start_at: dt.datetime | None) -> sqlite3.Connection:
    conn = sqlite3.connect(path, timeout=30, isolation_level=None)
    try:
        version = conn.execute("PRAGMA user_version").fetchone()[0]
        objects = layout(conn)
        fresh = version == 0 and not objects   # a view alone makes it somebody's database, and so does an application's mark
        if conn.execute("PRAGMA application_id").fetchone()[0] or not fresh and (
                version != STATE_VERSION or objects != own_layout()):   # the same names are not enough
            raise Refused("foreign-state")
        known = not fresh and conn.execute("SELECT 1 FROM places WHERE repo = ?", (repo,)).fetchone()
        if not known and start_at is None:
            raise Refused("no-place-stored-and-no-start-at")
        conn.execute("PRAGMA journal_mode = WAL")
        conn.execute("PRAGMA synchronous = FULL")
        with transaction(conn):
            if fresh:
                for statement in SCHEMA:
                    conn.execute(statement)
                conn.execute(f"PRAGMA user_version = {STATE_VERSION}")
            if not known:
                conn.execute("INSERT INTO places (repo, start_at, read_through) VALUES (?, ?, ?)", (repo, iso(start_at), iso(start_at)))
        return conn
    except BaseException:
        conn.close()
        raise


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    def repo_name(text: str) -> str:
        if not re.fullmatch(r"[\w.-]+/[\w.-]+", text, re.ASCII):
            raise argparse.ArgumentTypeError("expected owner/name")
        return text.lower()

    def interval(text: str) -> int:
        if not 5 <= int(text) <= 3600:
            raise argparse.ArgumentTypeError("from 5 to 3600")
        return int(text)

    def start(text: str) -> dt.datetime:
        if parse_time(text) < FIRST_START:
            raise argparse.ArgumentTypeError("before there was GitHub")
        return parse_time(text)

    def file(text: str) -> Path:
        full = os.path.realpath(text)   # `x/..` can end at a root, which names no file
        if not Path(text).name or not Path(full).name or os.path.isdir(full):
            raise argparse.ArgumentTypeError("expected a file")
        return Path(text)

    def login(text: str) -> str:
        if not LOGIN_RE.fullmatch(text):
            raise argparse.ArgumentTypeError("expected an account name")
        return text

    parser = argparse.ArgumentParser(description="Find and record adviser comments that ask for an answer. Posts nothing.", allow_abbrev=False)
    parser.add_argument("--repo", required=True, type=repo_name, help="owner/name")
    parser.add_argument("--state-db", required=True, type=file, help="the SQLite file; its own, not shared with another tool")
    parser.add_argument("--answer-login", required=True, type=login, action="append", help="account whose ACK:/DISTINGUISH: counts as an answer; may be repeated")
    parser.add_argument("--start-at", type=start, help="YYYY-MM-DDTHH:MM:SSZ: where to begin while the state has no place for this repository")
    parser.add_argument("--until-stopped", action="store_true", help="pass after pass until stopped; without it, one pass")
    parser.add_argument("--interval-sec", type=interval, default=20, help="pause between passes (5 to 3600)")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None, sleep: Callable[[float], None] = time.sleep) -> int:
    args = parse_args(argv)
    lock = conn = code = None
    try:
        if args.state_db.is_symlink():
            raise Refused("state-is-a-link")
        state_db = args.state_db.resolve()   # one name for one file, so that two instances meet at one lock
        lock_path = state_db.with_name(state_db.name + ".lock")
        if lock_path.is_symlink() or any(p.exists() and p.stat().st_nlink > 1 for p in (state_db, lock_path)):
            raise Refused("state-is-a-link")
        state_db.parent.mkdir(parents=True, exist_ok=True)
        lock = take_lock(lock_path)
        if lock is None:
            raise Refused("already-running")
        conn = open_state(state_db, args.repo, args.start_at)
        logins = {login.lower() for login in args.answer_login}
        assign_all(conn, args.repo, logins)
        while True:
            code = None
            code = report_pass(conn, args.repo, gh_fetch(args.repo), logins)
            if not args.until_stopped:
                return code
            sleep(args.interval_sec)
    except Refused as exc:
        say(f"ADVISOR_RECEIVER_REFUSED reason={exc}")
        return 3
    except (OSError, sqlite3.Error) as exc:
        say(f"ADVISOR_RECEIVER status=unknown reason=state-failed new=UNKNOWN open=UNKNOWN detail={ascii(str(exc)[:200])}")
        return 20
    except KeyboardInterrupt:
        if code is not None:   # stopped in the pause after a pass: its result stands
            return code
        if conn is not None:   # the pass may have stored `complete` without having said it
            with suppress(sqlite3.Error):
                conn.execute("UPDATE places SET last_status = 'unknown', last_reason = 'interrupted' WHERE repo = ?", (args.repo,))
        say("ADVISOR_RECEIVER status=unknown reason=interrupted new=UNKNOWN open=UNKNOWN")
        return 20
    finally:
        for held in (conn, lock):   # a failing close changes neither the result nor what happens to the other one
            if held is not None:
                with suppress(OSError, sqlite3.Error):
                    held.close()


if __name__ == "__main__":
    sys.exit(main())
