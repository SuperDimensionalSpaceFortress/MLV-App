#!/usr/bin/env python3
"""Find the adviser comments on GitHub that ask for an answer, and record them (COS-ADVISOR-RECEIVER-1).

Discovery only: it reads one feed and writes one SQLite file. It posts nothing, answers nothing, starts nothing.

    py -3 advisor_receiver.py --repo <owner/name> --state-db <file> --answer-login <login> [--start-at <UTC>] [--loop]

The feed is every comment of the repository's pull requests and issues, oldest change first. It does not depend on
whether a thread is open, closed or merged, nor on how long it is.

The reading place, `read_through`: every comment last changed before it has been read, in its present text.
- It moves in the same transaction that stores the comments of a page, so a stop at any point loses none of them.
- It stays SETTLE_SEC behind GitHub's clock, because GitHub may answer from a copy that is a little old. Those last
  seconds are read again in every pass. A comment that GitHub shows later than that is not found.
- An answer that cannot be read, is cut or misses a page is UNKNOWN: the place does not move past it, and the number
  of open asks is printed as UNKNOWN, never as 0.

One line per pass on stdout. Exit codes: 0 complete, 20 unknown, 3 refused (no record was changed), 2 bad arguments.

Table `asks`, one row per comment; `seq` only grows, so a consumer can read on from the last one it handled.
  written_at, edited_at       GitHub's times: of the comment, and of its present text
  seen_at, change_seen_at     this host's times: when the ask was first stored, and when its present text was
  withdrawn_at                the present text asks for nothing any more
  answer_written_at, answer_seen_at   the answer's own times, NULL while there is none
Not seen here: deleted comments (their rows stay), and the texts of pull-request reviews.
"""
from __future__ import annotations

import argparse
import datetime as dt
import email.utils
import json
import os
import re
import sqlite3
import subprocess
import sys
import time
from collections.abc import Callable, Iterator
from contextlib import contextmanager
from pathlib import Path
from typing import BinaryIO, NamedTuple

_NO_WINDOW = getattr(subprocess, "CREATE_NO_WINDOW", 0) if os.name == "nt" else 0

PER_PAGE = 100
MAX_CALLS = 20          # per pass; the next pass goes on from the last stored page
CALL_TIMEOUT_SEC = 45
SETTLE_SEC = 120
STATE_VERSION = 1
TIME_FORMAT = "%Y-%m-%dT%H:%M:%SZ"
SECOND = dt.timedelta(seconds=1)

ADVISOR_RE = re.compile(r"\b(dot|grok|muse)\b", re.IGNORECASE)
ASK_RE = re.compile(
    r"(ack\s+or\s+distinguish|please\s+ack|ack/distinguish|ack\s+required|"
    r"within\s+(?:5|five)\s+minutes|incident\s+observation|durable\s+repair\s+proposal|"
    r"material\s+follow-up|real\s+coordination\s+follow-up|remedy\s+contract)",
    re.IGNORECASE,
)
NO_ASK_HEADS = ("**Evidence packet", "**Review leg:", "## Adversary verdict:", "RED/GREEN ")
ANSWER_RE = re.compile(r"[\ufeff\s]*(ACK|DISTINGUISH):")
CITED_ID_RE = re.compile(r"\b\d{9,12}\b")

SCHEMA = (
    """CREATE TABLE asks (
        seq INTEGER PRIMARY KEY AUTOINCREMENT,
        repo TEXT NOT NULL, comment_id INTEGER NOT NULL, thread INTEGER NOT NULL, url TEXT NOT NULL,
        author TEXT NOT NULL, advisor TEXT NOT NULL, body TEXT NOT NULL,
        written_at TEXT NOT NULL, edited_at TEXT NOT NULL, seen_at TEXT NOT NULL, change_seen_at TEXT NOT NULL,
        withdrawn_at TEXT,
        answer_comment_id INTEGER, answer_kind TEXT, answer_written_at TEXT, answer_seen_at TEXT,
        UNIQUE (repo, comment_id))""",
    "CREATE INDEX asks_thread ON asks (repo, thread)",
    """CREATE TABLE answers (
        repo TEXT NOT NULL, comment_id INTEGER NOT NULL, thread INTEGER NOT NULL,
        kind TEXT NOT NULL, body TEXT NOT NULL,
        written_at TEXT NOT NULL, edited_at TEXT NOT NULL, seen_at TEXT NOT NULL,
        PRIMARY KEY (repo, comment_id))""",
    "CREATE INDEX answers_thread ON answers (repo, thread)",
    """CREATE TABLE places (
        repo TEXT PRIMARY KEY, read_through TEXT NOT NULL,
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


class Step(NamedTuple):
    served: dt.datetime
    comments: list[Comment]
    next_at: dt.datetime | None   # every comment changed before it has been read; None: the feed is read to its end


Fetch = Callable[[dt.datetime, int, int], bytes]   # (since, page number, page size) -> GitHub's raw answer with its headers
Clock = Callable[[], dt.datetime]


def utc_now() -> dt.datetime:
    return dt.datetime.now(dt.timezone.utc)


def iso(when: dt.datetime) -> str:
    return when.strftime(TIME_FORMAT)


def parse_time(text: str) -> dt.datetime:
    return dt.datetime.strptime(text, TIME_FORMAT).replace(tzinfo=dt.timezone.utc)


def advisor_asking(body: str) -> str | None:
    """The adviser a comment speaks for when it asks for an answer, else None."""
    if ANSWER_RE.match(body) or body.lstrip().startswith(NO_ASK_HEADS) or not ASK_RE.search(body):
        return None
    name = ADVISOR_RE.search(body)
    return name.group(1).lower() if name else None


def answer_kind(body: str) -> str | None:
    """ACK or DISTINGUISH when a comment is an answer with content; a bare receipt answers nothing."""
    match = ANSWER_RE.match(body)
    low = body.strip().lower()
    if not match or len(low) < 40 or ("delivery receipt" in low and "owner" not in low):
        return None
    return match.group(1)


def gh_fetch(repo: str) -> Fetch:
    def fetch(since: dt.datetime, page: int, size: int) -> bytes:
        path = f"repos/{repo}/issues/comments?sort=updated&direction=asc&per_page={size}&since={iso(since)}&page={page}"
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


def parse_comment(row: dict) -> Comment:
    number = int(row["issue_url"].rsplit("/", 1)[1])
    if type(row["id"]) is not int or not 0 < row["id"] < 2**63 or not 0 < number < 2**63:
        raise ValueError("id")
    body = row["body"] if row["body"] is not None else ""
    # an unpaired surrogate is legal JSON that SQLite cannot store
    return Comment(
        row["id"], number, str(row["html_url"]), str((row["user"] or {}).get("login") or "unknown"),
        body.encode("utf-8", "replace").decode("utf-8"), parse_time(row["created_at"]), parse_time(row["updated_at"]),
    )


def parse_page(raw: bytes, since: dt.datetime, size: int) -> Page:
    split = re.search(rb"\r?\n\r?\n", raw)
    if not split or not re.match(rb"HTTP/\S+ 200\b", raw):
        raise Unknown("answer-not-200", raw[:40])
    headers = {}
    for line in raw[:split.start()].decode("latin-1").splitlines()[1:]:
        name, _, value = line.partition(":")
        headers[name.strip().lower()] = value.strip()
    try:
        served = email.utils.parsedate_to_datetime(headers["date"]).astimezone(dt.timezone.utc)
        rows = json.loads(raw[split.end():].decode("utf-8"))
        if not isinstance(rows, list):
            raise ValueError("not a list")
        comments = [parse_comment(row) for row in rows]
    except (ValueError, KeyError, TypeError, AttributeError, IndexError, OverflowError, RecursionError) as exc:
        raise Unknown("answer-unreadable", f"{type(exc).__name__}: {exc}") from exc
    times = [since, *(c.edited for c in comments)]
    if times != sorted(times):
        raise Unknown("answer-not-in-order")
    more = len(comments) >= size or 'rel="next"' in headers.get("link", "")
    if more and not comments:
        raise Unknown("page-missing")
    return Page(served, comments, more)


def read_step(get: Fetch, at: dt.datetime, per_page: int) -> Step:
    """What changed from `at` on, as far as one page goes.

    The next step starts at the last time read, not at a page number: a comment edited in between moves to the end and
    would shift the rest over the edge of a numbered page. Only when more than a page changed within the same second
    are page numbers needed. Then two walks must agree on that second, the other one with pages one shorter: when rows
    shift between two pages, the two walks lose different ones. What follows the second is left to the next step.
    """
    since = at - SECOND   # so that it does not matter whether GitHub takes `since` as inclusive
    page = parse_page(get(since, 1, per_page), since, per_page)
    if not page.more:
        return Step(page.served, page.comments, None)
    if page.comments[-1].edited > at:
        return Step(page.served, page.comments, page.comments[-1].edited)
    served = page.served   # the earliest: no later page may vouch for a second that the first one could not show yet
    walks = []
    for size in (per_page, per_page - 1):
        crowd: dict[int, Comment] = {}
        number = 1
        while True:
            page = parse_page(get(since, number, size), since, size)
            ids = [c.id for c in page.comments]
            if len(set(ids)) != len(ids) or not crowd.keys().isdisjoint(ids):
                raise Unknown("page-moved")
            crowd.update((c.id, c) for c in page.comments if c.edited <= at)
            if not page.more or page.comments[-1].edited > at:
                break
            number += 1
        walks.append(crowd)
    if walks[0].keys() != walks[1].keys():
        raise Unknown("page-moved")
    return Step(served, list(walks[1].values()), at + SECOND)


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


def store_comment(conn: sqlite3.Connection, repo: str, c: Comment, answer_logins: set[str], seen: str) -> None:
    """Store what the comment says now; an older text never replaces a newer one."""
    edited = iso(c.edited)
    key = (repo, c.id)

    kind = answer_kind(c.body) if c.author.lower() in answer_logins else None
    if kind:
        conn.execute(
            """INSERT INTO answers VALUES (?, ?, ?, ?, ?, ?, ?, ?)
               ON CONFLICT (repo, comment_id) DO UPDATE SET kind = excluded.kind, body = excluded.body,
                   edited_at = excluded.edited_at WHERE excluded.edited_at >= edited_at""",
            (*key, c.thread, kind, c.body, iso(c.written), edited, seen))
    else:
        conn.execute("DELETE FROM answers WHERE repo = ? AND comment_id = ? AND edited_at <= ?", (*key, edited))

    advisor = advisor_asking(c.body)
    known = conn.execute("SELECT edited_at, body, withdrawn_at FROM asks WHERE repo = ? AND comment_id = ?", key).fetchone()
    if known is None:
        if advisor:
            conn.execute(
                """INSERT INTO asks (repo, comment_id, thread, url, author, advisor, body, written_at, edited_at, seen_at, change_seen_at)
                   VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)""",
                (*key, c.thread, c.url, c.author, advisor, c.body, iso(c.written), edited, seen, seen))
        return
    known_edited, known_body, withdrawn = known
    if edited >= known_edited and c.body != known_body:
        conn.execute(
            """UPDATE asks SET advisor = COALESCE(?, advisor), body = ?, edited_at = ?, change_seen_at = ?, withdrawn_at = ?
               WHERE repo = ? AND comment_id = ?""",
            (advisor, c.body, edited, seen, None if advisor else withdrawn or edited, *key))


def assign_answers(conn: sqlite3.Connection, repo: str, thread: int) -> None:
    """Give each ask of the thread its first answer that is not older than the ask's present text.

    An answer that names comment ids belongs to those asks only, also when none of them is known here. One that names
    none belongs to the ask that stood when it was written; if several stood it is nobody's, and they stay open.
    """
    asks = conn.execute(
        "SELECT comment_id, written_at, edited_at, withdrawn_at FROM asks WHERE repo = ? AND thread = ?", (repo, thread)).fetchall()
    if not asks:
        return
    answers = conn.execute(
        "SELECT comment_id, kind, body, written_at, seen_at FROM answers WHERE repo = ? AND thread = ? ORDER BY written_at, comment_id",
        (repo, thread)).fetchall()
    answered_at: dict[int, str] = {}
    result: dict[int, tuple] = {}
    for answer_id, kind, body, written, seen in answers:
        # An edit after an answer opens the ask again, but only from the edit on.
        standing = [
            ask for ask, ask_written, ask_edited, withdrawn in asks
            if (ask_written, ask) < (written, answer_id) and (withdrawn is None or written < withdrawn)
            and (ask not in answered_at or answered_at[ask] < ask_edited <= written)
        ]
        cited = {int(number) for number in CITED_ID_RE.findall(body)}
        mine = [ask for ask in standing if ask in cited] if cited else standing if len(standing) == 1 else []
        for ask, _, ask_edited, withdrawn in asks:
            if ask in mine:
                answered_at[ask] = written
                if ask_edited <= written and not withdrawn:
                    result[ask] = (answer_id, kind, written, seen)
    for ask, *_ in asks:
        conn.execute(
            """UPDATE asks SET answer_comment_id = ?, answer_kind = ?, answer_written_at = ?, answer_seen_at = ?
               WHERE repo = ? AND comment_id = ?""", (*result.get(ask, (None,) * 4), repo, ask))


def read_pass(
    conn: sqlite3.Connection, repo: str, fetch: Fetch, answer_logins: set[str], clock: Clock = utc_now,
    settle_sec: int = SETTLE_SEC, per_page: int = PER_PAGE, max_calls: int = MAX_CALLS,
) -> None:
    """Read from the stored place to the end of the feed, or raise Unknown; what was read whole until then is stored."""
    calls = 0

    def get(since: dt.datetime, number: int, size: int) -> bytes:
        nonlocal calls
        if calls >= max_calls:
            raise Unknown("page-limit", f"calls={calls}")
        calls += 1
        return fetch(since, number, size)

    place = at = parse_time(conn.execute("SELECT read_through FROM places WHERE repo = ?", (repo,)).fetchone()[0])
    while True:
        step = read_step(get, at, per_page)
        if place > step.served:
            raise Unknown("place-in-future", iso(place))
        now = clock()
        settled = min(step.served, now) - dt.timedelta(seconds=settle_sec)
        place = max(place, min(step.next_at or settled, settled))
        with transaction(conn):
            for comment in step.comments:
                store_comment(conn, repo, comment, answer_logins, iso(now))
            for thread in {c.thread for c in step.comments}:
                assign_answers(conn, repo, thread)
            conn.execute("UPDATE places SET read_through = ? WHERE repo = ?", (iso(place), repo))
        if step.next_at is None:
            return
        at = step.next_at


def report_pass(conn: sqlite3.Connection, repo: str, fetch: Fetch, answer_logins: set[str], clock: Clock = utc_now) -> int:
    """One pass and its line. Whatever goes wrong is UNKNOWN, so that a loop goes on and nobody reads it as no asks."""
    before = after = open_asks = place = "UNKNOWN"
    status, reason, detail = "complete", "-", ""
    try:
        before = conn.execute("SELECT COUNT(*) FROM asks WHERE repo = ?", (repo,)).fetchone()[0]
        read_pass(conn, repo, fetch, answer_logins, clock)
    except Unknown as exc:
        status, reason, detail = "unknown", exc.reason, exc.detail
    except Exception as exc:  # noqa: BLE001
        status, reason, detail = "unknown", "state-failed" if isinstance(exc, sqlite3.Error) else "internal-error", f"{type(exc).__name__}: {exc}"
    try:
        with transaction(conn):
            conn.execute("UPDATE places SET last_pass_at = ?, last_status = ?, last_reason = ? WHERE repo = ?", (iso(clock()), status, reason, repo))
        after, still_open = conn.execute(
            "SELECT COUNT(*), COALESCE(SUM(withdrawn_at IS NULL AND answer_comment_id IS NULL), 0) FROM asks WHERE repo = ?", (repo,)).fetchone()
        place = conn.execute("SELECT read_through FROM places WHERE repo = ?", (repo,)).fetchone()[0]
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
    except OSError:
        handle.close()
        return None
    return handle


def open_state(path: Path, repo: str, start_at: dt.datetime | None) -> sqlite3.Connection:
    conn = sqlite3.connect(path, timeout=30, isolation_level=None)
    try:
        version = conn.execute("PRAGMA user_version").fetchone()[0]
        tables = {name for (name,) in conn.execute("SELECT name FROM sqlite_master WHERE type = 'table'")}
        fresh = version == 0 and not tables
        if not fresh and (version != STATE_VERSION or not {"asks", "answers", "places"} <= tables):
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
                conn.execute("INSERT INTO places (repo, read_through) VALUES (?, ?)", (repo, iso(start_at)))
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
        if int(text) < 5:
            raise argparse.ArgumentTypeError("at least 5")
        return int(text)

    parser = argparse.ArgumentParser(description="Find and record adviser comments that ask for an answer. Posts nothing.")
    parser.add_argument("--repo", required=True, type=repo_name, help="owner/name")
    parser.add_argument("--state-db", required=True, type=Path, help="the SQLite file; its own, not shared with another tool")
    parser.add_argument("--answer-login", required=True, action="append", help="account whose ACK:/DISTINGUISH: counts as an answer; may be repeated")
    parser.add_argument("--start-at", type=parse_time, help="YYYY-MM-DDTHH:MM:SSZ: where to begin while the state has no place for this repository")
    parser.add_argument("--loop", action="store_true", help="go on until stopped; without it, one pass")
    parser.add_argument("--interval-sec", type=interval, default=20, help="pause between passes (at least 5)")
    return parser.parse_args(argv)


def main(argv: list[str] | None = None, sleep: Callable[[float], None] = time.sleep) -> int:
    args = parse_args(argv)
    lock = conn = None
    try:
        lock_path = args.state_db.with_name(args.state_db.name + ".lock")
        if args.state_db.is_symlink() or lock_path.is_symlink():
            raise Refused("state-is-a-link")
        args.state_db.parent.mkdir(parents=True, exist_ok=True)
        lock = take_lock(lock_path)
        if lock is None:
            raise Refused("already-running")
        conn = open_state(args.state_db, args.repo, args.start_at)
        logins = {login.lower() for login in args.answer_login}
        while True:
            code = report_pass(conn, args.repo, gh_fetch(args.repo), logins)
            if not args.loop:
                return code
            sleep(args.interval_sec)
    except Refused as exc:
        print(f"ADVISOR_RECEIVER_REFUSED reason={exc}", flush=True)
        return 3
    except (OSError, sqlite3.Error) as exc:
        print(f"ADVISOR_RECEIVER status=unknown reason=state-failed new=UNKNOWN open=UNKNOWN detail={ascii(str(exc)[:200])}", flush=True)
        return 20
    except KeyboardInterrupt:
        return 0
    finally:
        if conn is not None:
            conn.close()
        if lock is not None:
            lock.close()


if __name__ == "__main__":
    sys.exit(main())
