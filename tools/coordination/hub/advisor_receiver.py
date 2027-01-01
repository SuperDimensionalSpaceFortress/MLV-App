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
  could shift unseen while they are read, so they are not used. Later comments are still found, but the place stays
  there until fewer than a page of its comments are left in that second.
- A comment of another repository is UNKNOWN too. After a rename --repo has to name the new one.

One line per pass on stdout. Exit codes: 0 complete, 20 unknown, 3 refused (no record was changed), 2 bad arguments.

Table `asks`, one row per comment; `seq` only grows, so a consumer can read on from the last one it handled.
  written_at, edited_at       GitHub's times: of the comment, and of its present text
  asked_at                    since when it counts as asking: written_at, or the edit when it was read here before
                              without an ask
  seen_at, change_seen_at     this host's times: when the ask was first stored, and when its present text was
  withdrawn_at                the present text asks for nothing any more
  answer_written_at, answer_seen_at   the answer's own times, NULL while there is none
Of two texts with the same time the one read last counts; the place passes them only when all copies agree.
Not seen here: deleted comments (their rows stay), and the texts of pull-request reviews.

Table `texts` holds every text read of a comment that ever asked or answered, so that an answer is judged by what stood
when it was written. GitHub keeps no earlier texts: of a comment first read after an edit, the text of its writing
time is stored as unknown (empty), and no ask is closed on a guess about it. A thread without an open ask leaves the
state KEEP_DAYS after its last stored change, but not while the reading place stands before that change.
"""
from __future__ import annotations

import argparse
import datetime as dt
import errno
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
STATE_VERSION = 1
TIME_FORMAT = "%Y-%m-%dT%H:%M:%SZ"
SECOND = dt.timedelta(seconds=1)
FIRST_START = dt.datetime(2008, 1, 1, tzinfo=dt.timezone.utc)   # there was no GitHub before

ADVISOR_RE = re.compile(r"\b(dot|grok|muse)\b", re.IGNORECASE)
ASK_RE = re.compile(
    r"(\b(?:ack\s+or\s+distinguish|please\s+ack|ack/distinguish|ack\s+(?:required|requested|request)\b|"
    r"ack\s*:\s*(?:<\s*[a-z]|plan)|starting\s+with\s+\W{0,4}ack\b|"
    r"within\s+(?:5|five)\s+minutes|incident\s+observation|durable\s+repair\s+proposal|"
    r"material\s+follow-up|real\s+coordination\s+follow-up|remedy\s+contract)|^\s{0,3}#{2,3}\s+grok\s+cos\s+asks?\b)",
    re.IGNORECASE | re.MULTILINE,
)
QUOTE_RE = re.compile(r"[ \t]*(?:(?:[-*+]|[0-9]{1,9}[.)])[ \t]+)*>")   # also inside a list item
FENCE_RE = re.compile(r"[ \t]*(`{3,}|~{3,})(.*)")
NO_ASK_HEADS = ("**Evidence packet", "**Review leg:", "## Adversary verdict:", "RED/GREEN ")
# `ACK / ...` is how some replies start: no ask, and no answer, which starts `ACK:`. `ACK/DISTINGUISH ...` asks.
REPLY_RE = re.compile(r"[\ufeff\s]*(?:ACK|DISTINGUISH)\s*(?::|/(?!\s*DISTINGUISH\b))")
ANSWER_RE = re.compile(r"[\ufeff\s]*(ACK|DISTINGUISH):\s*\S")
# an answer that opens as a delivery receipt, or says nothing but that it was received
RECEIPT_RE = re.compile(
    r"[\ufeff\s]*\w+:\W*(?:(?:this|it)\s+is\s+)?(?:(?:only|just)\s+)?(?:(?:a|the)\s+)?(?:bare\s+)?delivery\s+receipt\b"
    r"|[\ufeff\s]*\w+:(?:\W*\b(?:seen|received|noted|acknowledged|ack|ok|okay|got\s+it|thanks|thank\s+you|copy|roger|understood)\b)*\W*\Z",
    re.IGNORECASE)
# or that calls itself only one, at the end of a clause and not where the words are spoken of
ONLY_RECEIPT_RE = re.compile(r"\bdelivery\s+receipt\s+only\b(?=\s*(?:$|[.,;:!?)\]*_\u2013\u2014-]))", re.IGNORECASE)
SPOKEN_OF_RE = re.compile(r'"[^"\n]*"|\u201c[^\u201d\n]*\u201d|`[^`\n]*`')
GITHUB_LINK_RE = re.compile(
    r"(?:https?://[^\s<>()\[\]\"'`]+|(?<![\w./-])(?:www\.|api\.)?github\.com/[^\s<>()\[\]\"'`]+)", re.IGNORECASE)
LINK_ENTRY_RE = re.compile(r'\s*<[^<>]*>((?:\s*;\s*[\w-]+\s*=\s*(?:"[^"]*"|[^\s;,"]+))*)\s*(?:,|$)')
LINK_PARAM_RE = re.compile(r';\s*([\w-]+)\s*=\s*(?:"([^"]*)"|([^\s;,"]+))')   # one by one, so a quoted value stays whole
LOGIN_RE = re.compile(r"[A-Za-z0-9][A-Za-z0-9_-]*(?:\[bot\])?")
DELETED = "(deleted account)"   # no account can have that name
CITED_LINK_RE = re.compile(r"(?<![\w-])issuecomment-([0-9]{1,18})(?!\w)")
NUMBER_RE = re.compile(r"(?<!\w)[0-9]{1,18}(?!\w)")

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
        PRIMARY KEY (repo, comment_id, from_at))""",
    "CREATE INDEX texts_thread ON texts (repo, thread)",
    # the newest version read of every comment, whatever it says, so that an older copy cannot bring an old text back;
    # a row that the place has passed goes, because no answer of GitHub reaches back there
    """CREATE TABLE versions (
        repo TEXT NOT NULL, comment_id INTEGER NOT NULL, edited_at TEXT NOT NULL,
        PRIMARY KEY (repo, comment_id)) WITHOUT ROWID""",
    """CREATE TABLE places (
        repo TEXT PRIMARY KEY, start_at TEXT NOT NULL, read_through TEXT NOT NULL,
        last_pass_at TEXT, last_status TEXT, last_reason TEXT)""",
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


Fetch = Callable[[dt.datetime, int], bytes]   # (since, page size) -> GitHub's raw answer with its headers
Clock = Callable[[], dt.datetime]


def utc_now() -> dt.datetime:
    return dt.datetime.now(dt.timezone.utc)


def iso(when: dt.datetime) -> str:
    return when.strftime(TIME_FORMAT)


def parse_time(text: str) -> dt.datetime:
    return dt.datetime.strptime(text, TIME_FORMAT).replace(tzinfo=dt.timezone.utc)


def own_text(body: str) -> str:
    """The body without what it quotes: `>` lines and fenced blocks. A fence that is never closed hides nothing."""
    kept: list[str] = []
    fenced: list[str] = []
    fence = ""
    for line in body.split("\n"):
        mark = FENCE_RE.match(line)
        if fence:
            fenced.append(line)
            if mark and mark.group(1).startswith(fence) and not mark.group(2).strip():
                fence, fenced = "", []
        elif mark and not (mark.group(1)[0] == "`" and "`" in mark.group(2)):
            fence, fenced = mark.group(1), [line]
        else:
            kept.append(line)
    return "\n".join(line for line in kept + fenced if not QUOTE_RE.match(line))


def advisor_asking(body: str) -> str | None:
    """The adviser a comment speaks for when it asks for an answer, else None."""
    own = own_text(body)
    if REPLY_RE.match(own) or own.lstrip().startswith(NO_ASK_HEADS) or not ASK_RE.search(own):
        return None
    name = ADVISOR_RE.search(own)
    return name.group(1).lower() if name else None


def answer_kind(body: str) -> str | None:
    """ACK or DISTINGUISH when a comment is an answer with content; a delivery receipt answers nothing."""
    match = ANSWER_RE.match(body)
    own = own_text(body)
    if not match or RECEIPT_RE.match(own) or ONLY_RECEIPT_RE.search(SPOKEN_OF_RE.sub("it", own)):
        return None
    return match.group(1)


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
    if not re.fullmatch(rf"https://github\.com/{re.escape(repo)}/(?:issues|pull)/{number}#issuecomment-{row['id']}", row["html_url"], re.IGNORECASE):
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


def link_relations(value: str) -> set[str]:
    """The relations a Link header names. One that cannot be read whole could hide that there is a next page."""
    at, relations = 0, set()
    while at < len(value) or not relations:
        entry = LINK_ENTRY_RE.match(value, at)
        params = LINK_PARAM_RE.findall(entry.group(1)) if entry else []
        named = next((f"{quoted}{bare}".lower().split() for name, quoted, bare in params if name.lower() == "rel"), [])
        if not named:
            raise ValueError("link")
        relations.update(named)
        at = entry.end()
    return relations


def parse_page(raw: bytes, repo: str, since: dt.datetime, size: int) -> Page:
    split = re.search(rb"\r?\n\r?\n", raw)
    if not split or not re.match(rb"HTTP/\S+ 200[ \r\n]", raw):
        raise Unknown("answer-not-200", raw[:40])
    headers: dict[str, str] = {}
    for line in raw[:split.start()].decode("latin-1").splitlines()[1:]:
        name, _, value = line.partition(":")
        key = name.strip().lower()
        headers[key] = f"{headers[key]}, {value.strip()}" if key in headers else value.strip()
    try:
        # only the one form that names GMT: any other could be read as this host's time
        served = dt.datetime.strptime(headers["date"], "%a, %d %b %Y %H:%M:%S GMT").replace(tzinfo=dt.timezone.utc)
        rows = json.loads(raw[split.end():].decode("utf-8"))
        if not isinstance(rows, list):
            raise ValueError("not a list")
        comments = [parse_comment(row, repo) for row in rows]
        relations = link_relations(headers["link"]) if "link" in headers else set()
    except (ValueError, KeyError, TypeError, AttributeError, IndexError, OverflowError, RecursionError) as exc:
        raise Unknown("answer-unreadable", f"{type(exc).__name__}: {exc}") from exc
    times = [since, *(c.edited for c in comments)]
    if times != sorted(times) or len({c.id for c in comments}) != len(comments):
        raise Unknown("answer-not-in-order")
    more = len(comments) >= size or "next" in relations
    if more and not comments:
        raise Unknown("page-missing")
    return Page(served, comments, more)


@contextmanager
def transaction(conn: sqlite3.Connection) -> Iterator[None]:
    conn.execute("BEGIN IMMEDIATE")
    try:
        yield
        conn.execute("COMMIT")
    except BaseException:
        if conn.in_transaction:
            conn.execute("ROLLBACK")
        raise


def store_comment(conn: sqlite3.Connection, repo: str, c: Comment, seen: str, read_from: str, read_through: str) -> None:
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
    read_before = newest is not None or read_from <= written < read_through
    if advisor or kind or followed:
        texts = [(edited, advisor is not None, kind, c.body)]
        if not read_before and written != edited:
            texts.append((written, False, None, ""))   # first read after an edit: what it said when written is unknown
        conn.executemany(
            """INSERT INTO texts VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
               ON CONFLICT (repo, comment_id, from_at) DO UPDATE SET asks = excluded.asks, kind = excluded.kind, body = excluded.body""",
            [(*key, at, c.thread, c.author.lower(), at == written, asks, said, body, seen) for at, asks, said, body in texts])

    known = conn.execute("SELECT edited_at, body, withdrawn_at FROM asks WHERE repo = ? AND comment_id = ?", key).fetchone()
    if known is None:
        if advisor:
            conn.execute(
                """INSERT INTO asks (repo, comment_id, thread, url, author, advisor, body, written_at, asked_at, edited_at, seen_at, change_seen_at)
                   VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)""",
                (*key, c.thread, c.url, c.author, advisor, c.body, written, edited if read_before else written, edited, seen, seen))
    elif (edited, c.body) != known[:2]:
        conn.execute(
            """UPDATE asks SET advisor = COALESCE(?, advisor), body = ?, edited_at = ?, change_seen_at = ?, withdrawn_at = ?
               WHERE repo = ? AND comment_id = ?""",
            (advisor, c.body, edited, seen, None if advisor else known[2] or edited, *key))


def cited_ids(body: str, asks: Container[int], repo: str) -> set[int]:
    """The comments an answer names: every linked one, every known ask, and a bare number that looks like an id.

    No number in a link elsewhere counts. A link to a comment of another repository adds 0, which is no comment: the
    answer is meant there, so it is not taken for one that names nothing.
    """
    own = (f"github.com/{repo}/".lower(), f"api.github.com/repos/{repo}/".lower())
    foreign: set[int] = set()

    def keep_own(link: re.Match) -> str:
        address = re.sub(r"^https?://", "", link.group(0).lower())
        if address.startswith(own):
            return link.group(0)
        if re.search(r"issuecomment-[0-9]|/issues/comments/[0-9]", address):
            foreign.add(0)
        return " "

    body = GITHUB_LINK_RE.sub(keep_own, body)
    return foreign | {int(n) for n in CITED_LINK_RE.findall(body)} | {
        int(n) for n in NUMBER_RE.findall(body) if 9 <= len(n) <= 11 or int(n) in asks}


def assign_answers(conn: sqlite3.Connection, repo: str, thread: int, answer_logins: set[str]) -> None:
    """Give each ask of the thread the first answer to its present text, by going through the stored texts in their order.

    An answer that names comments belongs to those asks only, also when none of them is known here. One that names
    none belongs to the ask that stood when it was written; if several stood it is nobody's, and they stay open.
    A new text of an ask is unanswered. A new text of an answer gives up the asks it no longer names, keeps its time
    for the others, and answers from then on those it did not name before. A comment that asks no longer answers.

    An empty original text is one that was never read. An answer first read after an edit may have been written as it
    reads now: it takes no ask whose text was edited since, and when it names none, only an ask that stood alone both
    then and at the edit. An ask whose first text is unknown may have stood, so an answer naming none is not given.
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
    unread: dict[int, tuple[str, dict[int, str] | None]] = {}   # original never read -> (its time, who stood then, if known)
    unsure: set[int] = set()                             # asks that may have stood: original never read

    def open_now() -> dict[int, str]:
        return {ask: stands[ask][0] for ask, answers in asking.items() if not answers}

    for number, at, original, author, asks, kind, body, seen in texts:
        if original and not body:
            unread[number] = (at, None if unsure else open_now())
            if number in written:
                unsure.add(number)
            continue
        unsure.discard(number)
        unknown = unread.pop(number, None)
        asking.pop(number, None)
        before = said.pop(number, None)
        named = cited_ids(body, written, repo) if kind and author in answer_logins else None
        if named is None or named or (before and before[2]):
            for ask, answers in asking.items():
                if not named or ask not in named:
                    answers.pop(number, None)
        if asks:
            asking[number], stands[number] = {}, (at, original)
        if named is None:
            continue
        said[number] = (kind, at, named)
        if named:
            # An ask written after the last text cannot have been meant there, whatever that text says.
            mine = [ask for ask in asking if ask in named and (before is None or ask not in before[2] or before[1] < written[ask])]
            if unknown:
                mine = [ask for ask in mine if stands[ask][1] or stands[ask][0] < unknown[0]]
        elif before is None or before[2]:
            standing = open_now()
            sure = len(standing) == 1 and not unsure and (unknown is None or unknown[1] == standing)
            mine = list(standing) if sure else []
        else:
            mine = []
        for ask in mine:
            asking[ask].setdefault(number, (at, seen))
    for ask in written:
        answer = next(iter(asking.get(ask, {}).items()), None)
        found = (answer[0], said[answer[0]][0], *answer[1]) if answer else (None,) * 4
        conn.execute(
            """UPDATE asks SET answer_comment_id = ?, answer_kind = ?, answer_written_at = ?, answer_seen_at = ?
               WHERE repo = ? AND comment_id = ?""", (*found, repo, ask))


def forget_old(conn: sqlite3.Connection, repo: str, place: dt.datetime, settled: dt.datetime) -> None:
    """Keep the state bounded. An open ask is never forgotten, nor is anything in its thread.

    `settled`: no copy GitHub answers from is older than that, so no older text of what changed before it can come back.
    It can be later than the place, which a full second holds. A thread with a change behind the place is read again
    in every pass, so forgetting it would report its asks as new each time: threads go by the place.
    """
    conn.execute("DELETE FROM versions WHERE repo = ? AND edited_at < ?", (repo, iso(max(place, settled) - SECOND)))
    old = conn.execute(
        """SELECT thread FROM texts WHERE repo = ?1 GROUP BY thread HAVING MAX(from_at) < ?2 AND NOT EXISTS (
               SELECT 1 FROM asks WHERE asks.repo = ?1 AND asks.thread = texts.thread AND withdrawn_at IS NULL AND answer_comment_id IS NULL)""",
        (repo, iso(min(place - SECOND, settled - dt.timedelta(days=KEEP_DAYS))))).fetchall()
    for table in ("asks", "texts"):
        conn.executemany(f"DELETE FROM {table} WHERE repo = ? AND thread = ?", [(repo, thread) for (thread,) in old])


def assign_all(conn: sqlite3.Connection, repo: str, answer_logins: set[str]) -> None:
    """The accounts that may answer can be others than in the last run."""
    with transaction(conn):
        for (thread,) in conn.execute("SELECT DISTINCT thread FROM asks WHERE repo = ?", (repo,)).fetchall():
            assign_answers(conn, repo, thread, answer_logins)


def read_pass(
    conn: sqlite3.Connection, repo: str, fetch: Fetch, answer_logins: set[str], clock: Clock = utc_now,
    settle_sec: int = SETTLE_SEC, per_page: int = PER_PAGE, max_calls: int = MAX_CALLS,
) -> None:
    """Read from the stored place to the end of the feed, or raise Unknown; what was read whole until then is stored.

    The next page starts at the last time read, not at a page number: a comment edited in between moves to the end and
    would shift the rest over the edge of a numbered page.
    """
    settle = dt.timedelta(seconds=settle_sec)
    read_from, read_through = conn.execute("SELECT start_at, read_through FROM places WHERE repo = ?", (repo,)).fetchone()
    start, place = parse_time(read_from), parse_time(read_through)
    at = read_up_to = place
    crowded: dt.datetime | None = None
    anchor: dt.datetime | None = None   # the last time of the page before, which the next one has to reach back to
    for _ in range(max_calls):
        since = at - SECOND   # so that it does not matter whether GitHub takes `since` as inclusive
        page = parse_page(fetch(since, per_page), repo, since, per_page)
        if place > page.served:
            raise Unknown("place-in-future", iso(place))
        if anchor is not None and not (page.comments and page.comments[0].edited <= anchor):
            # the named next page does not begin where the page before ended: rows can be missing
            raise Unknown("page-missing", iso(anchor))
        now = clock()
        last = next_at = anchor = page.comments[-1].edited if page.more else None
        if last is not None and last <= at:
            # The page ends where it began. With rows of two seconds it began one second early, and the next one holds
            # the later second whole; with rows of one second nobody can tell how many more that second has, which
            # matters only if that second has not been read already.
            if page.comments[0].edited == last and last >= read_up_to:
                crowded = crowded or last
            next_at, anchor = at + SECOND, None   # its request begins at `at`, so no later second is passed over
        if crowded is None:
            # forward as far as both clocks allow; back when GitHub's clock went back, but never before the start
            place = max(start, min(max(place, min(last or now, now - settle)), page.served - settle))
        with transaction(conn):
            for comment in page.comments:
                if comment.edited >= start:
                    store_comment(conn, repo, comment, iso(now), read_from, read_through)
            for thread in {c.thread for c in page.comments}:
                assign_answers(conn, repo, thread, answer_logins)
            forget_old(conn, repo, place, page.served - settle)
            # the list changes with this page: no earlier `complete` may stand beside it until the pass says so again
            conn.execute("UPDATE places SET read_through = ?, last_status = 'unknown', last_reason = 'pass-not-finished' WHERE repo = ?",
                         (iso(place), repo))
        if next_at is None:
            if crowded is not None:
                raise Unknown("crowded-second", iso(crowded))
            return
        at = next_at
    raise Unknown("page-limit", f"calls={max_calls}")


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
    print(f"ADVISOR_RECEIVER status={status} reason={reason} new={new} open={open_asks} read_through={place}"
          + (f" detail={ascii(detail[:200])}" if detail else ""), flush=True)
    return 0 if status == "complete" else 20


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


def open_state(path: Path, repo: str, start_at: dt.datetime | None) -> sqlite3.Connection:
    conn = sqlite3.connect(path, timeout=30, isolation_level=None)
    try:
        version = conn.execute("PRAGMA user_version").fetchone()[0]
        objects = conn.execute("SELECT type, name FROM sqlite_master").fetchall()
        tables = {name for kind, name in objects if kind == "table"}
        fresh = version == 0 and not objects   # a view alone makes it somebody's database
        if not fresh and (version != STATE_VERSION or not {"asks", "texts", "versions", "places"} <= tables):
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
        print(f"ADVISOR_RECEIVER_REFUSED reason={exc}", flush=True)
        return 3
    except (OSError, sqlite3.Error) as exc:
        print(f"ADVISOR_RECEIVER status=unknown reason=state-failed new=UNKNOWN open=UNKNOWN detail={ascii(str(exc)[:200])}", flush=True)
        return 20
    except KeyboardInterrupt:
        if code is not None:   # stopped in the pause after a pass
            return 0
        print("ADVISOR_RECEIVER status=unknown reason=interrupted new=UNKNOWN open=UNKNOWN", flush=True)
        return 20
    finally:
        for held in (conn, lock):   # a failing close changes neither the result nor what happens to the other one
            if held is not None:
                with suppress(OSError, sqlite3.Error):
                    held.close()


if __name__ == "__main__":
    sys.exit(main())
