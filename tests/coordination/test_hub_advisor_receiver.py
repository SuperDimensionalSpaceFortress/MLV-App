"""Tests of tools/coordination/hub/advisor_receiver.py (COS-ADVISOR-RECEIVER-1). GitHub is a fake; no test reaches the network."""
import contextlib
import datetime as dt
import email.utils
import errno
import html
import importlib.util
import io
import itertools
import json
import os
import random
import re
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from unittest import mock

SCRIPT = Path(__file__).resolve().parents[2] / "tools" / "coordination" / "hub" / "advisor_receiver.py"
_spec = importlib.util.spec_from_file_location("advisor_receiver", SCRIPT)
ar = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(ar)

REPO = "example-org/example-repo"
HUB, ADVISER = "hub-account", "adviser-account"
T0 = dt.datetime(2026, 12, 31, tzinfo=dt.timezone.utc)
ASK = "Dot / TO: Hub | ACK REQUIRED | item %s"
NOTE = "build finished, item %s"
ANSWER = "ACK: answering %s. Owner is the hub, the repair lands within one hour."
DISTINGUISH = "DISTINGUISH: %s does not apply here, the owner of that file is another card."


def at(seconds):
    return T0 + dt.timedelta(seconds=seconds)


class FakeGitHub:
    """The repository-wide comment feed, answered from a copy that may lag behind."""

    def __init__(self, lag=lambda: 0, call_sec=0, newest_id_first=lambda: False, skew_sec=0, since_included=True):
        self.now, self.events, self.calls = 0, [], 0
        self.lag, self.call_sec, self.newest_id_first, self.skew_sec = lag, call_sec, newest_id_first, skew_sec
        self.since_included = since_included   # GitHub's text says `after`, its answers include the time itself
        self.spoil = {}   # call number -> function(raw) -> raw

    def write(self, when, number, body, thread=1, author=ADVISER):
        """A new comment, or an edit of it; body None deletes it."""
        self.events.append((when, number, thread, author, body))

    def comments(self, when):
        state = {}
        for t, number, thread, author, body in sorted(self.events, key=lambda e: e[0]):
            if t > when:
                break
            if body is None:
                state.pop(number, None)
            else:
                created = state[number]["created_at"] if number in state else ar.iso(at(t))
                state[number] = {
                    "id": number, "body": body, "created_at": created, "updated_at": ar.iso(at(t)), "user": {"login": author},
                    "issue_url": f"https://api.github.com/repos/{REPO}/issues/{thread}",
                    "html_url": f"https://github.com/{REPO}/pull/{thread}#issuecomment-{number}"}
        return state

    def fetch(self, since, size):
        self.now += self.call_sec
        self.calls += 1
        sign = -1 if self.newest_id_first() else 1
        first = ar.iso(since if self.since_included else since + ar.SECOND)
        rows = sorted((r for r in self.comments(self.now - self.lag()).values() if r["updated_at"] >= first),
                      key=lambda r: (r["updated_at"], sign * r["id"]))
        raw = answer(rows[:size], at(self.now), more=len(rows) > size, pages=-(-len(rows) // size))
        return self.spoil.pop(self.calls, lambda r: r)(raw)

    def clock(self):
        return at(self.now + self.skew_sec)


def answer(rows, served, more=False, status="200 OK", pages=None):
    last = f', <https://api.github.com/x?per_page=100&page={pages}>; rel="last"' if pages else ""
    link = f'Link: <https://api.github.com/x?page=1>; rel="prev", <https://api.github.com/x?page=3>; rel="next"{last}\r\n' if more else ""
    head = f"HTTP/2.0 {status}\r\nDate: {email.utils.format_datetime(served, usegmt=True)}\r\n{link}\r\n"
    return head.encode("ascii") + json.dumps(rows).encode("utf-8")


def with_links(*ends):
    """An empty answer with one Link header for each end."""
    links = "".join(f"\r\nLink: <https://api.github.com/x?page=2>{end}" for end in ends)
    return answer([], at(5000)).replace(b"\r\n\r\n", links.encode("ascii") + b"\r\n\r\n", 1)


class ReceiverCase(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="advisor-receiver-test-")
        self.addCleanup(tmp.cleanup)
        self.db = Path(tmp.name) / "state.sqlite3"
        self.hub = FakeGitHub()
        self.conn = None
        self.addCleanup(lambda: self.conn.close())
        self.reopen()

    def reopen(self):
        if self.conn is not None:
            self.conn.close()
        self.conn = ar.open_state(self.db, REPO, T0)

    def read(self, now=None, **options):
        if now is not None:
            self.hub.now = now
        ar.read_pass(self.conn, REPO, self.hub.fetch, {HUB}, self.hub.clock, **options)

    def report(self, now=None):
        if now is not None:
            self.hub.now = now
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = ar.report_pass(self.conn, REPO, self.hub.fetch, {HUB}, self.hub.clock)
        return code, out.getvalue()

    def place(self):
        return self.conn.execute("SELECT read_through FROM places").fetchone()[0]

    def ask(self, number):
        cursor = self.conn.execute("SELECT * FROM asks WHERE comment_id = ?", (number,))
        row = cursor.fetchone()
        return dict(zip([c[0] for c in cursor.description], row)) if row else None

    def asks(self):
        return [n for (n,) in self.conn.execute("SELECT comment_id FROM asks ORDER BY seq")]

    def open_asks(self):
        return [n for (n,) in self.conn.execute(
            "SELECT comment_id FROM asks WHERE withdrawn_at IS NULL AND answer_comment_id IS NULL ORDER BY comment_id")]


class RestartTests(ReceiverCase):
    def test_stop_between_two_pages_loses_and_repeats_nothing(self):
        for k in range(250):
            self.hub.write(10 + k, 100000000 + k, ASK % k)

        def stop(raw):
            raise KeyboardInterrupt

        self.hub.spoil[2] = stop
        with self.assertRaises(KeyboardInterrupt):
            self.read(now=1000)
        self.assertEqual(len(self.asks()), 100)
        self.assertEqual(self.place(), ar.iso(at(109)))
        self.reopen()
        self.read(now=2000)
        self.assertEqual(self.asks(), [100000000 + k for k in range(250)])
        self.assertEqual([self.ask(100000000 + k)["seen_at"] for k in (0, 99, 100, 249)], [ar.iso(at(s)) for s in (1000, 1000, 2000, 2000)])

    def test_process_that_dies_inside_a_page_leaves_the_page_unread(self):
        child = (
            "import importlib.util, os, sys\n"
            "spec = importlib.util.spec_from_file_location('t', sys.argv[1])\n"
            "t = importlib.util.module_from_spec(spec); spec.loader.exec_module(t)\n"
            "hub = t.FakeGitHub(); hub.now = 1000\n"
            "[hub.write(10 + k, 100000000 + k, t.ASK % k) for k in range(150)]\n"
            "real = t.ar.assign_answers\n"
            "t.ar.assign_answers = lambda *a: os._exit(9) if hub.calls == 2 else real(*a)\n"
            "t.ar.read_pass(t.ar.open_state(t.Path(sys.argv[2]), t.REPO, t.T0), t.REPO, hub.fetch, {t.HUB}, hub.clock)\n")
        done = subprocess.run([sys.executable, "-c", child, __file__, str(self.db)], capture_output=True, text=True, timeout=120)
        self.assertEqual(done.returncode, 9, done.stderr)
        self.reopen()
        self.assertEqual((len(self.asks()), self.place()), (100, ar.iso(at(109))))
        for k in range(150):
            self.hub.write(10 + k, 100000000 + k, ASK % k)
        self.read(now=2000)
        self.assertEqual(self.asks(), [100000000 + k for k in range(150)])


class UnknownTests(ReceiverCase):
    BAD = {
        "nothing": lambda raw: b"",
        "headers only": lambda raw: raw[:raw.index(b"\r\n\r\n")],
        "body cut": lambda raw: raw[:-20],
        "not 200": lambda raw: raw.replace(b"200 OK", b"502 Bad Gateway"),
        "no list": lambda raw: raw[:raw.index(b"\r\n\r\n") + 4] + b'{"message": "x"}',
        "no time": lambda raw: raw.replace(b"Date:", b"X-Date:"),
        "no text field": lambda raw: raw.replace(b'"body"', b'"text"', 1),
        "bad time of a comment": lambda raw: raw.replace(b'"updated_at": "2026', b'"updated_at": "x026', 1),
        "id as text": lambda raw: raw.replace(b'"id": 1', b'"id": "1" , "x": 1', 1),
        "not UTF-8": lambda raw: raw.replace(b"TO: Hub", b"TO: \xff\xfe", 1),
        "rows missing but a next page named": lambda raw: answer([], at(5000), more=True),
        "a row twice": lambda raw: raw.replace(b'"id": 100000002', b'"id": 100000001', 1).replace(b'"id": 100000101', b'"id": 100000100', 1),
        "no thread": lambda raw: raw.replace(b"/issues/1", b"/issues/+2", 1),
        "no address": lambda raw: raw.replace(b'"html_url": "', b'"html_url": null, "x": "', 1),
        "odd status line": lambda raw: raw.replace(b" 200 OK", b" 200.5 OK"),
        "next page named in the first of two Link headers": lambda raw: with_links('; rel="next"', '; rel="prev"'),
        "next page named without quotes": lambda raw: with_links("; rel=next"),
        "time that does not name GMT": lambda raw: raw.replace(b" GMT", b" -0000", 1),
        "comment of another repository": lambda raw: raw.replace(b"/repos/example-org/", b"/repos/other-org/", 1),
        "address in another repository": lambda raw: raw.replace(b"github.com/example-org/", b"github.com/other-org/", 1),
        "address of another comment": lambda raw: raw.replace(b"#issuecomment-1", b"#issuecomment-2", 1),
        "odd author": lambda raw: raw.replace(b'"user": {"login": "adviser-account"}', b'"user": false', 1),
        "older than asked for": lambda raw: raw.replace(b'"updated_at": "2026-12-31', b'"updated_at": "2026-12-30', 1),
        "link that cannot be read": lambda raw: with_links("; rel="),
        "text that is null": lambda raw: re.sub(rb'"body": "[^"]*"', b'"body": null', raw, count=1),
        "edited before it was written": lambda raw: raw.replace(b'"created_at": "2026-12-31', b'"created_at": "2027-01-01', 1),
    }

    def test_answer_that_cannot_be_read_is_unknown_and_the_place_stays(self):
        for label, spoil in self.BAD.items():
            for call in (1, 2):
                with self.subTest(label, call=call):
                    self.hub = FakeGitHub()
                    self.conn.execute("DELETE FROM asks")
                    self.conn.execute("UPDATE places SET read_through = ?", (ar.iso(T0),))
                    for k in range(150):
                        self.hub.write(10 + k, 100000000 + k, ASK % k)
                    self.hub.spoil[call] = spoil
                    code, line = self.report(now=5000)
                    self.assertEqual(code, 20, line)
                    self.assertRegex(line, r"^ADVISOR_RECEIVER status=unknown reason=(answer|page)-\S+ new=\d+ open=UNKNOWN ")
                    self.assertEqual(self.place(), ar.iso(T0 if call == 1 else at(109)))
                    code, line = self.report()
                    self.assertEqual(code, 0, line)
                    self.assertRegex(line, r"status=complete reason=- new=\d+ open=150 ")
                    self.assertEqual(len(self.asks()), 150)

    def test_gh_that_fails_is_unknown(self):
        failed = subprocess.CompletedProcess([], 1, b"", b"HTTP 403: rate limit")
        for outcome, reason in ((failed, "gh-failed"), (subprocess.TimeoutExpired("gh", 1), "gh-timeout"), (FileNotFoundError("gh"), "gh-not-started")):
            kind = {"return_value": outcome} if isinstance(outcome, subprocess.CompletedProcess) else {"side_effect": outcome}
            with self.subTest(reason), mock.patch.object(ar.subprocess, "run", **kind), self.assertRaises(ar.Unknown) as caught:
                ar.gh_fetch(REPO)(T0, 100)
            self.assertEqual(caught.exception.reason, reason)

    def test_page_limit_keeps_what_was_read_and_the_next_pass_goes_on(self):
        for k in range(30):
            self.hub.write(10 + k, 100000000 + k, ASK % k)
        with self.assertRaises(ar.Unknown) as caught:
            self.read(now=1000, per_page=5, max_calls=3)
        self.assertEqual(caught.exception.reason, "page-limit")
        self.assertLess(0, len(self.asks()))
        for _ in range(5):
            with contextlib.suppress(ar.Unknown):
                self.read(per_page=5, max_calls=3)
        self.assertEqual(len(self.asks()), 30)

    def test_backlog_that_has_not_settled_ends_complete_without_help(self):
        for k in range(30):
            self.hub.write(900 + k, 100000000 + k, ASK % k)
        for now in range(1000, 1000 + 2 * ar.SETTLE_SEC, 5):
            try:
                self.read(now=now, per_page=5, max_calls=3)
                break
            except ar.Unknown as unknown:
                self.assertEqual(unknown.reason, "page-limit")
        else:
            self.fail("never complete")
        self.assertEqual(len(self.asks()), 30)

    def test_place_after_the_time_of_github_is_unknown(self):
        self.conn.execute("UPDATE places SET read_through = ?", (ar.iso(at(9000)),))
        self.assertIn("reason=place-in-future", self.report(now=1000)[1])

    def test_host_clock_that_runs_ahead_does_not_move_the_place(self):
        self.hub.skew_sec = 7200
        self.read(now=1000)
        self.assertEqual(self.place(), ar.iso(at(1000 - ar.SETTLE_SEC)))

    def test_host_clock_that_runs_behind_holds_the_place_back(self):
        for k in range(150):
            self.hub.write(700 + k, 100000000 + k, ASK % k)
        self.hub.skew_sec = -400
        self.hub.spoil[2] = lambda raw: b""
        self.report(now=1000)
        self.assertEqual(self.place(), ar.iso(at(1000 - 400 - ar.SETTLE_SEC)))
        self.report()
        self.assertEqual((self.place(), len(self.asks())), (ar.iso(at(1000 - 400 - ar.SETTLE_SEC)), 150))

    def test_clock_of_github_that_steps_back_takes_the_place_back(self):
        self.report(now=1000)
        self.hub.write(850, 100000001, ASK % 1)
        self.hub.skew_sec = 100
        self.report(now=900)
        self.assertEqual(self.place(), ar.iso(at(780)))
        self.assertIn("new=1 open=1", self.report(now=910)[1])

    def test_state_that_cannot_be_written_is_unknown(self):
        self.hub.write(10, 100000001, ASK % 1)
        self.conn.execute("DROP TABLE texts")
        code, line = self.report(now=1000)
        self.assertEqual(code, 20)
        self.assertRegex(line, "status=unknown reason=state-failed new=0 open=UNKNOWN")
        self.assertEqual(self.place(), ar.iso(T0))

    def test_stored_result_of_a_pass_is_the_printed_one(self):
        import sqlite3
        self.conn.set_authorizer(lambda action, table, column, *_: sqlite3.SQLITE_DENY if column == "withdrawn_at" else sqlite3.SQLITE_OK)
        code, line = self.report(now=1000)
        self.conn.set_authorizer(None)
        self.assertEqual((code, line.split()[1]), (20, "status=unknown"))
        self.assertEqual(self.conn.execute("SELECT last_status FROM places").fetchone(), (None,))


class FeedTests(ReceiverCase):
    def test_every_mix_of_full_and_other_seconds(self):
        """All feeds of four seconds with 0 to 6 changes each and a page of 4: a full second is UNKNOWN, and nothing else is missed."""
        for included, counts in itertools.product((True, False), itertools.product((0, 1, 3, 4, 6), repeat=4)):
            hub = FakeGitHub(since_included=included)
            rows = [(second, 100000000 + 10 * second + k) for second, count in enumerate(counts, 10) for k in range(count)]
            for second, number in rows:
                hub.write(second, number, ASK % number)
            hub.now = 1000
            full = [second for second, count in enumerate(counts, 10) if count >= 4]
            conn = ar.open_state(Path(":memory:"), REPO, T0)
            try:
                ar.read_pass(conn, REPO, hub.fetch, {HUB}, hub.clock, per_page=4, max_calls=40)
                outcome = None
            except ar.Unknown as unknown:
                outcome = (unknown.reason, unknown.detail)
            stored = {n for (n,) in conn.execute("SELECT comment_id FROM asks")}
            place = conn.execute("SELECT read_through FROM places").fetchone()[0]
            conn.close()
            label = f"included={included} counts={counts}"
            self.assertEqual(outcome, ("crowded-second", ar.iso(at(full[0]))) if full else None, label)
            self.assertEqual({number for second, number in rows if second not in full} - stored, set(), label)
            self.assertEqual(place, ar.iso(at(full[0] if full else 1000 - ar.SETTLE_SEC)), label)

    def test_nothing_before_the_start_is_read(self):
        for included in (True, False):
            with self.subTest(included=included):
                self.hub = FakeGitHub(since_included=included)
                self.hub.write(900, 100000001, ASK % "before")
                self.hub.write(999, 100000002, ASK % "one second before")
                self.hub.write(1000, 100000003, ASK % "at the start")
                conn = ar.open_state(Path(":memory:"), REPO, at(1000))
                for now, place in ((1000, 1000), (1020, 1000), (2000, 2000 - ar.SETTLE_SEC)):
                    self.hub.now = now
                    ar.read_pass(conn, REPO, self.hub.fetch, {HUB}, self.hub.clock)
                    self.assertEqual(conn.execute("SELECT comment_id, read_through FROM asks, places").fetchall(), [(100000003, ar.iso(at(place)))])
                conn.close()

    def test_the_feed_of_the_whole_repository_is_read_whatever_the_state_of_a_thread(self):
        # merged and closed threads: nothing in the request or in the record asks for a state
        with mock.patch.object(ar.subprocess, "run", return_value=subprocess.CompletedProcess([], 0, b"x", b"")) as run:
            self.assertEqual(ar.gh_fetch(REPO)(at(5), 99), b"x")
        command = run.call_args.args[0]
        self.assertEqual(command[:-1], ["gh", "api", "--include", "--method", "GET", "--hostname", "github.com"])
        self.assertEqual(command[-1], f"repos/{REPO}/issues/comments?sort=updated&direction=asc&per_page=99&since=2026-12-31T00:00:05Z")

    def test_ask_behind_more_than_one_page_of_an_old_thread(self):
        for k in range(230):
            self.hub.write(10 + k, 100000000 + k, NOTE % k, thread=7)
        self.hub.write(300, 100000900, ASK % "late", thread=7)
        self.hub.write(301, 100000901, ASK % "other thread", thread=8)
        self.read(now=1000)
        self.assertEqual(self.asks(), [100000900, 100000901])
        self.assertEqual(self.ask(100000900)["thread"], 7)

    def test_second_with_more_changes_than_a_page_is_unknown_and_hides_nothing_behind_it(self):
        for k in range(900):
            self.hub.write(10, 100000000 + k, ASK % k)
        self.hub.write(15, 100000901, ASK % "later")
        for _ in range(2):
            code, line = self.report(now=1000)
            self.assertEqual(code, 20)
            self.assertRegex(line, r"status=unknown reason=crowded-second new=\d+ open=UNKNOWN read_through=2026-12-31T00:00:10Z detail='2026-12-31T00:00:10Z'")
        self.assertIn(100000901, self.asks())

    def test_exactly_a_page_within_one_second_is_read_on_when_it_shrinks(self):
        for k in range(100):
            self.hub.write(10, 100000000 + k, ASK % k)
        self.assertIn("reason=crowded-second", self.report(now=1000)[1])   # a full page cannot show that it is the last one
        self.hub.write(1500, 100000000, ASK % "edited")
        self.assertIn("status=complete reason=- new=0 open=100", self.report(now=2000)[1])


class ContentTests(ReceiverCase):
    def test_what_is_an_ask(self):
        for body, want in (
            (ASK % 1, "dot"), ("<!-- advisor-actor: dot -->\nTO: Hub | ACK or DISTINGUISH requested", "dot"), ("Grok: please ack by noon", "grok"),
            ("Muse incident observation", "muse"), ("ACK/DISTINGUISH required from the hub. Dot", "dot"),
            ("Dot / TO: Hub | ACK requested by noon.", "dot"), ("Muse: reply with ACK: <plan or ETA>", "muse"),
            ("## Grok CoS ask (same standing as Dot)\n\nReply on this thread with a plan.", "grok"), ("The Grok CoS asks were counted", None),
            ("", None), (NOTE % 1, None), ("Dot says hello", None), ("please ack", None), (ANSWER % "Dot, please ACK", None),
            ("\ufeffACK / triage for the Dot CI incident observation", None), ("ACK / DISTINGUISH within five minutes. Dot", "dot"),
            ("Dot noted that the rollback required a restart.", None), ("> " + ASK % 1 + "\nI will handle it before noon.", None),
            ("> I will do it.\n\nDot / TO: Hub | ACK REQUIRED", "dot"), ("> " + ASK % 1 + "\n\nACK: by noon.", None),
            ("## Adversary verdict: Dot, ACK required", None), ("**Evidence packet (not an ACK)** Dot, please ack", None),
        ):
            with self.subTest(body):
                self.assertEqual(ar.advisor_asking(body), want)

    def test_comment_without_an_ask_leaves_no_record(self):
        self.hub.write(10, 100000001, NOTE % 1)
        code, line = self.report(now=1000)
        self.assertEqual((code, self.asks()), (0, []))
        self.assertIn("new=0 open=0 ", line)

    def test_edits_after_the_ask_was_seen(self):
        self.hub.write(10, 100000001, ASK % "first text")
        self.read(now=100)
        self.hub.write(150, 100000001, ASK % "second text")
        self.read(now=200)
        self.assertEqual(self.asks(), [100000001])
        row = self.ask(100000001)
        self.assertEqual([row[k] for k in ("body", "written_at", "edited_at", "seen_at", "change_seen_at")],
                         [ASK % "second text", *(ar.iso(at(s)) for s in (10, 150, 100, 200))])
        self.hub.write(300, 100000001, NOTE % "no ask any more")
        self.read(now=400)
        self.assertEqual((self.ask(100000001)["withdrawn_at"], self.open_asks()), (ar.iso(at(300)), []))
        self.hub.write(500, 100000001, ASK % "again")
        self.read(now=600)
        self.assertEqual((self.ask(100000001)["withdrawn_at"], self.asks(), self.open_asks()), (None, [100000001], [100000001]))

    def test_note_edited_into_an_ask(self):
        self.hub.write(10, 100000001, NOTE % 1)
        self.read(now=100)
        self.hub.write(5000, 100000001, ASK % 1)
        self.read(now=5100)
        row = self.ask(100000001)
        self.assertEqual((row["written_at"], row["edited_at"], row["seen_at"]), tuple(ar.iso(at(s)) for s in (10, 5000, 5100)))

    def test_older_text_never_replaces_the_newer_one(self):
        self.hub.write(10, 100000001, ASK % "old")
        self.hub.write(50, 100000001, ASK % "new")
        self.read(now=60)
        self.hub.lag = lambda: 20
        self.read(now=61)
        self.assertEqual(self.ask(100000001)["body"], ASK % "new")

    def test_two_texts_of_one_second_end_with_the_one_that_github_keeps(self):
        self.hub.write(20, 100000001, ASK % "old")
        self.hub.write(20, 100000001, ASK % "new")
        newest, older = self.hub.events[::-1], self.hub.events[:1]
        for events in (newest[:1], older, newest[:1]):
            self.hub.events = events
            self.read(now=100)
        self.assertEqual(self.ask(100000001)["body"], ASK % "new")

    def test_ask_edited_there_and_back_between_two_passes_is_open_again(self):
        self.hub.write(10, 100000001, ASK % "A")
        self.hub.write(20, 100000002, ANSWER % 100000001, author=HUB)
        self.read(now=30)
        self.assertEqual(self.open_asks(), [])
        self.hub.write(40, 100000001, ASK % "B")
        self.hub.write(50, 100000001, ASK % "A")
        self.read(now=60)
        self.assertEqual((self.ask(100000001)["edited_at"], self.open_asks()), (ar.iso(at(50)), [100000001]))

    def test_text_that_sqlite_cannot_hold_does_not_stop_the_pass(self):
        self.hub.write(10, 100000001, ASK % "\ud800")
        self.hub.write(11, 100000002, ASK % "\x00 zero")
        self.hub.spoil[1] = lambda raw: raw.replace(b'"login": "' + ADVISER.encode(), b'"login": "x')
        self.read(now=1000)
        self.assertEqual(self.asks(), [100000001, 100000002])


    def test_comment_of_a_deleted_account_is_read(self):
        self.hub.write(10, 100000001, ASK % 1)
        self.hub.spoil[1] = lambda raw: raw.replace(b'{"login": "adviser-account"}', b"null")
        self.read(now=1000)
        self.assertEqual(self.ask(100000001)["author"], "(deleted account)")

    def test_state_stays_bounded_and_keeps_every_open_ask(self):
        day = 86400
        for thread, body in enumerate((ASK, ASK, NOTE, ASK), 1):
            self.hub.write(10, 100000000 + thread, body % thread, thread=thread)
        self.hub.write(20, 100000005, ANSWER % 100000001, author=HUB, thread=1)
        self.hub.write(30, 100000004, ASK % "edited", thread=4)
        self.hub.write(40, 100000004, NOTE % "withdrawn", thread=4)

        def rows(table):
            return sorted({n for (n,) in self.conn.execute(f"SELECT comment_id FROM {table}")})

        self.read(now=35)
        self.read(now=100)
        self.assertEqual(rows("versions"), [100000001, 100000002, 100000003, 100000004, 100000005])
        self.read(now=ar.KEEP_DAYS * day)
        self.assertEqual(rows("versions"), [])
        self.assertEqual((rows("asks"), rows("texts")), ([100000001, 100000002, 100000004], [100000001, 100000002, 100000004, 100000005]))
        self.hub.write((ar.KEEP_DAYS + 1) * day - 500, 100000009, ASK % "new", thread=9)
        self.assertIn("new=1 open=2 ", self.report(now=(ar.KEEP_DAYS + 1) * day)[1])
        self.hub.write((ar.KEEP_DAYS + 1) * day + 5, 100000009, None, thread=9)
        self.conn.execute("DELETE FROM asks WHERE comment_id = 100000009")
        self.conn.execute("DELETE FROM texts WHERE comment_id = 100000009")
        self.assertEqual((rows("asks"), rows("texts"), self.open_asks()), ([100000002], [100000002], [100000002]))

    def test_note_edited_into_an_ask_long_after_it_was_read(self):
        self.hub.write(10, 100000001, NOTE % 1)
        self.read(now=5000)
        self.hub.write(9000, 100000001, ASK % 1)
        self.read(now=9100)
        self.assertEqual(self.ask(100000001)["asked_at"], ar.iso(at(9000)))


class AnswerTests(ReceiverCase):
    A, B = 100000001, 100000002

    def test_answer_that_is_edited_to_name_a_newer_ask_answers_it_from_then_on(self):
        for stages in ((25, 60), (60,)):   # both texts seen, and only the last one
            with self.subTest(stages=stages):
                self.hub = FakeGitHub()
                self.conn.execute("DELETE FROM asks")
                self.conn.execute("DELETE FROM versions")
                with contextlib.suppress(Exception):
                    self.conn.execute("DELETE FROM texts")
                self.conn.execute("UPDATE places SET read_through = ?", (ar.iso(T0),))
                self.hub.write(10, self.A, ASK % "A")
                self.hub.write(20, 100000003, ANSWER % self.A, author=HUB)
                self.hub.write(30, self.B, ASK % "B")
                self.hub.write(40, 100000003, ANSWER % self.B, author=HUB)
                for now in stages:
                    self.read(now=now)
                self.assertEqual(self.open_asks(), [self.A])
                self.assertEqual(self.ask(self.B)["answer_written_at"], ar.iso(at(40)))

    def test_answer_that_is_edited_keeps_its_time_for_the_ask_it_still_names(self):
        self.two_asks()
        self.hub.write(30, 100000003, ANSWER % self.A, author=HUB)
        self.read(now=35)
        self.hub.write(40, 100000003, DISTINGUISH % f"{self.A} and {self.B}", author=HUB)
        self.read(now=50)
        self.assertEqual([(self.ask(n)["answer_written_at"], self.ask(n)["answer_kind"]) for n in (self.A, self.B)],
                         [(ar.iso(at(30)), "DISTINGUISH"), (ar.iso(at(40)), "DISTINGUISH")])

    def test_small_edit_of_an_answer_answers_nothing_new(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(20, 100000003, ANSWER % self.A, author=HUB)
        self.hub.write(30, self.A, ASK % "A, and one thing more")
        self.read(now=35)
        self.hub.write(40, 100000003, ANSWER % self.A + " ", author=HUB)
        self.read(now=45)
        self.assertEqual(self.open_asks(), [self.A])
        self.hub.write(50, self.B, ASK % "B")
        self.hub.write(60, 100000004, ANSWER % "the question above", author=HUB)   # names none
        self.read(now=65)
        self.hub.write(70, self.B, NOTE % "B")
        self.hub.write(80, 100000004, ANSWER % "the question above" + " ", author=HUB)
        self.read(now=85)
        self.assertEqual(self.open_asks(), [self.A])

    def test_answer_that_names_no_ask_stays_nobodys_after_later_edits(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(20, 100000003, ANSWER % self.A, author=HUB)
        self.hub.write(30, self.A, ASK % "A, edited")
        self.hub.write(35, self.B, ASK % "B")
        self.hub.write(40, 100000004, ANSWER % "the question above", author=HUB)
        self.read(now=45)
        self.assertEqual(self.open_asks(), [self.A, self.B])
        self.hub.write(50, self.A, ASK % "A, edited again")
        self.read(now=60)
        self.assertEqual(self.open_asks(), [self.A, self.B])

    def test_answer_stays_when_a_withdrawn_ask_comes_back(self):
        self.hub.write(10, self.A, ASK % "A")
        self.read(now=15)
        self.hub.write(20, self.A, NOTE % "A")
        self.hub.write(25, self.B, ASK % "B")
        self.hub.write(30, 100000003, ANSWER % self.B, author=HUB)
        self.read(now=35)
        self.assertEqual(self.open_asks(), [])
        self.hub.write(40, self.A, ASK % "A")
        self.read(now=45)
        self.assertEqual(self.open_asks(), [self.A])

    def test_an_event_changes_only_the_asks_it_touches(self):
        """Random histories, read after every event: an ask changes its own answer, an answer only those it had or gets."""
        rng = random.Random(20270101)
        asks, answers = range(100000001, 100000004), (100000005, 100000006)
        given = 0
        for history in range(300):
            hub, conn = FakeGitHub(), ar.open_state(Path(":memory:"), REPO, T0)
            before, trail = {}, []
            for step in range(1, 13):
                hub.now = 10 * step
                if rng.random() < 0.5:
                    number, author, body = rng.choice(asks), ADVISER, rng.choice((ASK, ASK, NOTE)) % step
                else:
                    number, author = rng.choice(answers), HUB
                    body = rng.choice((ANSWER % rng.choice(asks), ANSWER % "the question above", NOTE % step))
                hub.write(hub.now, number, body, author=author)
                trail.append((number, body))
                ar.read_pass(conn, REPO, hub.fetch, {HUB}, hub.clock)
                after = dict(conn.execute("SELECT comment_id, answer_comment_id FROM asks"))
                for ask in after:
                    if after[ask] != before.get(ask):
                        given += after[ask] is not None
                        self.assertIn(number, (ask, before.get(ask), after[ask]), f"history={history} ask={ask} {trail}")
                before = after
            conn.close()
        self.assertGreater(given, 200)

    def two_asks(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(20, self.B, ASK % "B")

    def test_answer_goes_to_the_ask_it_names_and_to_no_other(self):
        self.two_asks()
        for reply in (ANSWER, DISTINGUISH):
            with self.subTest(reply[:4]):
                self.hub.write(30, 100000003, reply % self.B, author=HUB)
                self.read(now=1000)
                self.assertEqual(self.open_asks(), [self.A])
                self.assertEqual(self.ask(self.B)["answer_kind"], reply.split(":")[0])
                self.conn.execute("UPDATE places SET read_through = ?", (ar.iso(T0),))

    def test_answer_to_something_else_leaves_the_ask_open(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(30, 100000003, ANSWER % "999999999", author=HUB)
        self.hub.write(31, 100000004, ANSWER % self.A, author=HUB, thread=2)
        self.hub.write(32, 100000005, ANSWER % self.A, author="a-stranger")
        self.hub.write(33, 100000006, "ACK: delivery receipt for %s forwarded to the owner. Details pending." % self.A, author=HUB)
        self.hub.write(5, 100000007, ANSWER % self.A, author=HUB)
        self.read(now=1000)
        self.assertEqual(self.open_asks(), [self.A])

    def test_what_is_an_answer(self):
        for body, want in (("ACK: plan by noon.", "ACK"), ("\n DISTINGUISH: other card", "DISTINGUISH"), ("ACK:", None), ("ACK: \n", None),
                           ("ACK: Delivery  receipt forwarded. Details pending.", None), ("ACK: **Delivery receipt** only", None),
                           ("ACK: received, this is a delivery receipt only.", None), ("DISTINGUISH: This is a delivery\nreceipt.", None),
                           ("ACK: I will repair the delivery receipt parser by noon.", "ACK"),
                           ("ack: plan", None), ("ACK / plan by noon", None), ("ACK received", None), ("ACK: delivery receipt forwarded to the owner. Details pending.", None)):
            with self.subTest(body):
                self.assertEqual(ar.answer_kind(body), want)

    def test_what_an_answer_names(self):
        for body, closes in (
            ("ACK: Answering #issuecomment-777. Owner will review tonight.", False), ("ACK: Plan by 202612311200. Owner will review tonight.", False),
            ("ACK: run 41636891010 is mine, answering %s." % self.A, True), ("ACK: see run 41636891010.", False),
            ("ACK: the fakeissuecomment-%ssuffix parser, by noon." % self.A, False), ("ACK: the fakeissuecomment-%s parser, by noon." % self.A, False),
            ("ACK: see issuecomment-" + "1" * 4301, False), ("ACK: see issuecomment-%s, by noon." % self.A, True),
            ("ACK: see https://github.com/x/y/pull/1#issuecomment-999999999", False),
        ):
            with self.subTest(body):
                self.hub = FakeGitHub()
                self.hub.write(10, self.A, ASK % "A")
                self.hub.write(30, 100000003, body, author=HUB)
                self.conn.execute("UPDATE places SET read_through = ?", (ar.iso(T0),))
                self.read(now=1000)
                self.assertEqual(self.open_asks(), [] if closes else [self.A])

    def test_answer_stays_with_its_ask_when_a_note_becomes_an_ask_later(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(20, self.B, NOTE % "B")
        self.hub.write(30, 100000003, ANSWER % f"{self.A} and {self.B}", author=HUB)
        self.read(now=100)
        self.hub.write(105, self.B, ASK % "B")
        self.read(now=110)
        self.assertEqual(self.open_asks(), [self.B])
        self.assertEqual(self.ask(self.B)["asked_at"], ar.iso(at(105)))

    def test_note_that_becomes_an_answer_answers_from_then_on(self):
        self.hub.write(5, 100000003, NOTE % "x", author=HUB)
        self.hub.write(10, self.A, ASK % "A")
        self.read(now=20)
        self.hub.write(50, 100000003, ANSWER % self.A, author=HUB)
        self.read(now=60)
        self.assertEqual(self.ask(self.A)["answer_written_at"], ar.iso(at(50)))

    def test_answer_in_the_second_of_an_edit_does_not_answer_the_edit(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(100, 100000003, ANSWER % self.A, author=HUB)
        self.hub.write(100, self.A, ASK % "A, and one thing more")
        self.read(now=1000)
        self.assertEqual(self.open_asks(), [self.A])
        self.hub.write(1001, 100000004, ANSWER % self.A, author=HUB)
        self.read(now=1100)
        self.assertEqual(self.open_asks(), [])

    def test_answer_in_the_second_of_an_ask_goes_by_the_ids(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(10, self.A - 1, ANSWER % self.A, author=HUB)
        self.read(now=1000)
        self.assertEqual(self.open_asks(), [self.A])
        self.hub.write(10, self.A + 5, ANSWER % self.A, author=HUB)
        self.conn.execute("UPDATE places SET read_through = ?", (ar.iso(T0),))
        self.read(now=1000)
        self.assertEqual(self.open_asks(), [])

    def test_old_copy_does_not_bring_a_withdrawn_answer_back(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(20, self.B, ANSWER % self.A, author=HUB)
        self.read(now=100)
        self.hub.write(120, self.B, NOTE % "no answer", author=HUB)
        self.read(now=130)
        self.assertEqual(self.open_asks(), [self.A])
        self.hub.lag = lambda: 30
        self.read(now=140)
        self.assertEqual(self.open_asks(), [self.A])

    def test_answer_that_names_no_ask(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(15, 100000003, ANSWER % "the question above", author=HUB)
        self.hub.write(20, self.B, ASK % "B")
        self.read(now=1000)
        self.assertEqual(self.open_asks(), [self.A, self.B])   # also while only one ask stood

    def test_answer_that_could_have_meant_two_asks_is_not_given_to_one_after_an_edit(self):
        self.two_asks()
        self.hub.write(30, 100000003, ANSWER % "the question above", author=HUB)
        for change in (ASK % "A, edited", NOTE % "A, withdrawn"):
            self.hub.write(40, self.A, change)
            self.read(now=1000)
            self.assertIn(self.B, self.open_asks())
            self.conn.execute("UPDATE places SET read_through = ?", (ar.iso(T0),))

    def test_ask_edited_after_its_answer_is_open_again_until_the_next_answer(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(30, 100000003, ANSWER % self.A, author=HUB)
        self.read(now=100)
        self.assertEqual(self.open_asks(), [])
        self.hub.write(110, self.A, ASK % "A, and one thing more")
        self.read(now=200)
        self.assertEqual((self.open_asks(), self.ask(self.A)["answer_written_at"]), ([self.A], None))
        self.hub.write(210, 100000004, ANSWER % self.A, author=HUB)
        self.read(now=300)
        self.assertEqual((self.open_asks(), self.ask(self.A)["answer_comment_id"]), ([], 100000004))

    def test_answer_that_is_edited_to_name_another_ask(self):
        self.two_asks()
        self.hub.write(30, 100000003, ANSWER % self.A, author=HUB)
        self.read(now=100)
        self.hub.write(110, 100000003, ANSWER % self.B, author=HUB)
        self.read(now=200)
        self.assertEqual(self.open_asks(), [self.A])
        self.hub.write(210, 100000003, NOTE % "no answer", author=HUB)
        self.read(now=300)
        self.assertEqual(self.open_asks(), [self.A, self.B])

    def test_times_of_asking_seeing_and_answering_are_separate(self):
        self.hub.skew_sec = 3
        self.hub.write(10, self.A, ASK % "A")
        self.read(now=40)
        before = self.ask(self.A)
        self.assertEqual([before[k] for k in ("comment_id", "written_at", "seen_at", "answer_comment_id", "answer_written_at", "answer_seen_at")],
                         [self.A, ar.iso(at(10)), ar.iso(at(43)), None, None, None])
        self.hub.write(70, 100000003, ANSWER % self.A, author=HUB)
        for now in (90, 130):
            self.read(now=now)
        after = self.ask(self.A)
        self.assertEqual({k: after[k] for k in after if after[k] != before[k]},
                         {"answer_comment_id": 100000003, "answer_kind": "ACK", "answer_written_at": ar.iso(at(70)), "answer_seen_at": ar.iso(at(93))})


class ProcessTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="advisor-receiver-test-")
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.db = self.dir / "state.sqlite3"

    def run_script(self, *more):
        # No gh on the PATH: a run that gets past its refusal ends as gh-not-started and never reaches GitHub.
        env = {**os.environ, "PATH": str(self.dir), "GH_TOKEN": "invalid-token-hermetic"}
        done = subprocess.run([sys.executable, str(SCRIPT), "--repo", REPO, "--state-db", str(self.db), "--answer-login", HUB, *more],
                              capture_output=True, text=True, timeout=120, env=env)
        return done.returncode, done.stdout, done.stderr

    def snapshot(self):
        return {p.name: (p.stat().st_mtime_ns, None if p.suffix == ".lock" else p.read_bytes()) for p in self.dir.iterdir()}

    def test_second_instance_ends_with_a_typed_line_and_changes_nothing(self):
        ar.open_state(self.db, REPO, T0).close()
        lock = ar.take_lock(self.dir / "state.sqlite3.lock")
        before = self.snapshot()
        for more in ((), ("--until-stopped",), ("--start-at", "2026-01-01T00:00:00Z")):
            self.assertEqual(self.run_script(*more), (3, "ADVISOR_RECEIVER_REFUSED reason=already-running\n", ""))
        self.assertEqual(self.snapshot(), before)
        lock.close()
        code, out, err = self.run_script()
        self.assertEqual((code, err), (20, ""))
        self.assertIn("status=unknown reason=gh-not-started new=0 open=UNKNOWN", out)

    def test_lock_of_a_killed_process_is_free(self):
        child = ("import importlib.util, sys\n"
                 "spec = importlib.util.spec_from_file_location('a', sys.argv[1])\n"
                 "a = importlib.util.module_from_spec(spec); spec.loader.exec_module(a)\n"
                 "held = a.take_lock(a.Path(sys.argv[2])); print('held', flush=True); sys.stdin.read()\n")
        path = self.dir / "state.sqlite3.lock"
        with subprocess.Popen([sys.executable, "-c", child, str(SCRIPT), str(path)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True) as holder:
            self.assertEqual(holder.stdout.readline(), "held\n")
            self.assertIsNone(ar.take_lock(path))
            holder.kill()
            holder.wait(60)
        lock = ar.take_lock(path)
        self.assertIsNotNone(lock)
        lock.close()

    def test_refusals(self):
        self.assertEqual(self.run_script()[:2], (3, "ADVISOR_RECEIVER_REFUSED reason=no-place-stored-and-no-start-at\n"))
        import sqlite3
        conn = sqlite3.connect(self.db)
        conn.execute("CREATE TABLE inbox (x)")
        conn.commit()
        conn.close()
        before = self.db.read_bytes()
        self.assertEqual(self.run_script("--start-at", "2026-01-01T00:00:00Z")[:2], (3, "ADVISOR_RECEIVER_REFUSED reason=foreign-state\n"))
        self.assertEqual(self.db.read_bytes(), before)
        self.assertEqual(self.run_script("--start-at", "yesterday")[0], 2)
        self.assertEqual(self.run_script("--start-at", "0001-01-01T00:00:00Z")[0], 2)
        for more in (["--loop"], ["--until"], ["--u"], ["--state-db="], ["--state-db", "."], ["--state-db", self.dir.anchor]):   # one name for a flag; a file
            code, out, err = self.run_script(*more)
            self.assertEqual((code, out), (2, ""), (more, err))
            self.assertNotIn("Traceback", err)
        for seconds in ("1", "3601", "1" + "0" * 400):
            self.assertEqual(self.run_script("--interval-sec", seconds)[0], 2)

    def test_state_or_lock_that_is_a_link_is_refused(self):
        for name in ("state.sqlite3", "state.sqlite3.lock"):
            with self.subTest(name), mock.patch.object(Path, "is_symlink", lambda p: p.name == name):
                out = io.StringIO()
                with contextlib.redirect_stdout(out):
                    code = ar.main(["--repo", REPO, "--state-db", str(self.db), "--answer-login", HUB, "--start-at", "2026-01-01T00:00:00Z"])
                self.assertEqual((code, out.getvalue()), (3, "ADVISOR_RECEIVER_REFUSED reason=state-is-a-link\n"))
                self.assertEqual(list(self.dir.iterdir()), [])

    def test_state_or_lock_with_a_second_name_is_refused(self):
        ar.open_state(self.db, REPO, T0).close()
        other = self.dir / "other.sqlite3"
        os.link(self.db, other)
        for path in (self.db, other):
            self.assertEqual(self.run_script("--state-db", str(path))[:2], (3, "ADVISOR_RECEIVER_REFUSED reason=state-is-a-link\n"))
        other.unlink()
        self.assertEqual(self.run_script()[0], 20)
        os.link(self.dir / "state.sqlite3.lock", self.dir / "other.lock")
        self.assertEqual(self.run_script()[:2], (3, "ADVISOR_RECEIVER_REFUSED reason=state-is-a-link\n"))

    def test_stop_inside_a_pass_is_not_a_complete_pass(self):
        def stopped(since, size):
            raise KeyboardInterrupt

        for more in ((), ("--until-stopped",)):
            with self.subTest(more):
                out = io.StringIO()
                with mock.patch.object(ar, "gh_fetch", lambda repo: stopped), contextlib.redirect_stdout(out):
                    code = ar.main(["--repo", REPO, "--state-db", str(self.db), "--answer-login", HUB, "--start-at", ar.iso(T0), *more])
                self.assertEqual((code, out.getvalue()), (20, "ADVISOR_RECEIVER status=unknown reason=interrupted new=UNKNOWN open=UNKNOWN\n"))

    def test_stop_inside_a_later_pass_is_not_a_complete_pass(self):
        hub, out = FakeGitHub(), io.StringIO()
        hub.now = 1000

        def fetch(since, size):
            if hub.calls:
                raise KeyboardInterrupt
            return hub.fetch(since, size)

        with mock.patch.object(ar, "gh_fetch", lambda repo: fetch), contextlib.redirect_stdout(out):
            code = ar.main(["--repo", REPO, "--state-db", str(self.db), "--answer-login", HUB, "--start-at", ar.iso(T0), "--until-stopped"], sleep=lambda _: None)
        self.assertEqual((code, [line.split()[2] for line in out.getvalue().splitlines()]), (20, ["reason=-", "reason=interrupted"]))

    def test_change_of_the_answering_account_counts_for_what_is_stored(self):
        hub = FakeGitHub()
        hub.write(10, 100000001, ASK % 1)
        hub.write(20, 100000002, ANSWER % 100000001, author=HUB)
        hub.now = 1000
        for login, still_open in ((HUB, 0), ("new-hub-account", 1), (HUB.upper(), 0)):
            out = io.StringIO()
            with mock.patch.object(ar, "gh_fetch", lambda repo: hub.fetch), contextlib.redirect_stdout(out):
                ar.main(["--repo", REPO, "--state-db", str(self.db), "--answer-login", login, "--start-at", ar.iso(T0)])
            self.assertIn(f"open={still_open} ", out.getvalue())

    def test_loop_goes_on_after_an_unknown_pass(self):
        hub = FakeGitHub()
        hub.now = 1000
        hub.write(10, 100000001, ASK % 1)
        hub.spoil[1] = lambda raw: raw[:-5]
        pauses = []

        def sleep(seconds):
            pauses.append(seconds)
            if len(pauses) == 3:
                raise KeyboardInterrupt

        out = io.StringIO()
        with mock.patch.object(ar, "gh_fetch", lambda repo: hub.fetch), contextlib.redirect_stdout(out):
            code = ar.main(["--repo", REPO, "--state-db", str(self.db), "--answer-login", HUB, "--start-at", ar.iso(T0), "--until-stopped"], sleep=sleep)
        self.assertEqual((code, pauses), (0, [20, 20, 20]))
        self.assertEqual([line.split()[1:5] for line in out.getvalue().splitlines()], [
            ["status=unknown", "reason=answer-unreadable", "new=0", "open=UNKNOWN"],
            ["status=complete", "reason=-", "new=1", "open=1"], ["status=complete", "reason=-", "new=0", "open=1"]])


def simulate(rng, max_lag, interval, call_sec, settle_sec=ar.SETTLE_SEC):
    """A random history read by a loop of passes. Returns the comments that were passed over, by the meaning of the reading place."""
    hub = FakeGitHub(lag=lambda: rng.randint(0, max_lag), call_sec=call_sec, newest_id_first=lambda: rng.random() < 0.3, skew_sec=rng.choice((-400, 0, 400)),
                     since_included=rng.random() < 0.5)
    numbers, last = [], 0
    while last < 700:
        last += rng.choice((0, 0, 0, 1, 1, 2, 30, 90))
        if [e[0] for e in hub.events[-2:]] == [last, last]:
            last += 1   # never more than 2 changes a second: a page of 5 gets past any two seconds
        if numbers and rng.random() < 0.35:
            number = rng.choice(numbers)
            body = rng.choice((ASK, NOTE, None)) if rng.random() < 0.9 else ASK
            if body is None:
                numbers.remove(number)
        else:
            number = 100000000 + len(hub.events)
            numbers.append(number)
            body = rng.choice((ASK, NOTE))
        hub.write(last, number, body and body % len(hub.events), thread=number % 3 + 1)
    conn = ar.open_state(Path(":memory:"), REPO, T0)
    missed, complete = set(), False
    hub.now = 100
    while hub.now <= last + 2 * (ar.SETTLE_SEC + max_lag) + 400 + interval or not complete:
        if hub.now > last + 20000:
            raise AssertionError("never complete after the feed went quiet")
        try:
            ar.read_pass(conn, REPO, hub.fetch, {HUB}, hub.clock, settle_sec, per_page=5)
            complete = True
        except ar.Unknown:
            complete = False
        place = conn.execute("SELECT read_through FROM places").fetchone()[0]
        stored = {n: (body, withdrawn) for n, body, withdrawn in conn.execute("SELECT comment_id, body, withdrawn_at FROM asks")}
        for number, row in hub.comments(hub.now).items():
            if row["updated_at"] < place:
                body, withdrawn = stored.get(number, (None, "never stored"))
                if (body, withdrawn) != (row["body"], None) if ar.advisor_asking(row["body"]) else withdrawn is None:
                    missed.add((number, row["updated_at"]))
        hub.now += interval
    conn.close()
    return missed


class TimingSweepTests(unittest.TestCase):
    """Every timing input of the loop: the age of GitHub's copies up to the bound, the pause between passes, the length of a call."""

    def sweep(self, interval):
        points = list(itertools.product(range(0, ar.SETTLE_SEC + 1, 10), (0, 1, 20, 44)))
        self.assertEqual(len(points), 52)
        for k, (max_lag, call_sec) in enumerate(points):
            seed = 1000 * interval + k
            self.assertEqual(simulate(random.Random(seed), max_lag, interval, call_sec), set(), f"lag={max_lag} call={call_sec} seed={seed}")

    def test_nothing_before_the_reading_place_is_missed_with_a_pause_of_5_s(self):
        self.sweep(5)

    def test_nothing_before_the_reading_place_is_missed_with_a_pause_of_20_s(self):
        self.sweep(20)

    def test_nothing_before_the_reading_place_is_missed_with_a_pause_of_60_s(self):
        self.sweep(60)

    def test_nothing_before_the_reading_place_is_missed_with_a_pause_of_130_s(self):
        self.sweep(130)

    def test_the_sweep_sees_a_bound_that_is_too_short(self):
        # the same check beyond the bound: copies older than the settling time do lose comments, so an empty set above means something
        self.assertTrue(any(simulate(random.Random(k), 3 * ar.SETTLE_SEC, 20, 1) for k in range(10)))
        self.assertTrue(any(simulate(random.Random(k), 60, 20, 1, settle_sec=0) for k in range(10)))


class CoverageTests(ReceiverCase):
    def test_empty_next_page_is_unknown_and_the_place_stays_before_what_was_not_read(self):
        for k in range(150):
            self.hub.write(10 + k, 100000000 + k, ASK % k)
        self.hub.spoil[2] = lambda raw: answer([], at(1000))
        code, line = self.report(now=1000)
        self.assertEqual(code, 20, line)
        self.assertIn("status=unknown reason=page-missing new=100 open=UNKNOWN", line)
        self.assertEqual(self.place(), ar.iso(at(109)))
        self.assertIn("status=complete reason=- new=50 open=150 ", self.report()[1])

    def test_full_second_that_was_read_already_does_not_block(self):
        """`since` reaches one second back; a full second there is before the start or before the reading place."""
        for k in range(100):
            self.hub.write(9, 100000000 + k, ASK % k)
        self.hub.write(11, 100000901, ASK % "in scope")
        conn = ar.open_state(Path(":memory:"), REPO, at(10))
        self.addCleanup(conn.close)
        self.hub.now = 1000
        ar.read_pass(conn, REPO, self.hub.fetch, {HUB}, self.hub.clock)
        self.assertEqual([n for (n,) in conn.execute("SELECT comment_id FROM asks")], [100000901])

    def test_link_header_against_the_relations_it_was_built_from(self):
        """Generated headers: a next page is seen exactly when `next` was put there; a header that cannot be read is UNKNOWN."""
        rng = random.Random(1263)
        row = FakeGitHub()
        row.write(10, 100000001, ASK % 1)
        rows = list(row.comments(10).values())
        for case in range(600):
            rels = [rng.choice(("next", "prev", "last", "first", "nextpage")) for _ in range(rng.randint(1, 4))]
            entries = []
            for rel in rels:
                value = rng.choice((f'"{rel}"', rel, f'"{rel} x"'))
                extra = rng.choice(("", '; title="a, b; rel=next"', "; type=x"))
                entries.append(f"<https://api.github.com/x?a=1,2&page=2>{extra}; rel{rng.choice(('=', ' = '))}{value}")
            good = case % 2 == 0
            if not good:
                broken = rng.randrange(len(entries))
                entries[broken] = rng.choice(('<u>; rel=', "<u>", 'u; rel="next"', '<u>; rel="', '<u>; rel=""', "<u> rel=next"))
            header = rng.choice((", ", "\r\nLink: ")).join(entries)                    # one header, or one each
            raw = answer(rows, at(100)).replace(b"\r\n\r\n", f"\r\nLink: {header}\r\n\r\n".encode("ascii"), 1)
            if good:
                self.assertEqual(ar.parse_page(raw, REPO, T0, 100).more, "next" in rels, header)
            else:
                with self.assertRaises(ar.Unknown, msg=header):
                    ar.parse_page(raw, REPO, T0, 100)

    def test_stored_status_is_not_complete_beside_a_half_read_list(self):
        self.hub.write(10, 100000000, ASK % 0)
        self.assertEqual(self.report(now=1000)[0], 0)
        for k in range(1, 151):
            self.hub.write(2000 + k, 100000000 + k, ASK % k)

        def stop(raw):
            raise KeyboardInterrupt

        self.hub.spoil[self.hub.calls + 2] = stop
        with self.assertRaises(KeyboardInterrupt):
            self.report(now=3000)
        self.assertGreater(len(self.asks()), 1)
        self.assertEqual(self.conn.execute("SELECT last_status, last_reason FROM places").fetchone(), ("unknown", "pass-not-finished"))

    def test_state_behind_a_full_second_stays_bounded_whatever_the_age_of_a_copy(self):
        """The place stays at the full second. Rows of deleted comments still go once no copy of GitHub can be that old,
        and no sooner: an older copy, of any age up to the settling time, never brings an old text back."""
        for age in range(0, ar.SETTLE_SEC + 1, 5):
            with self.subTest(age=age):
                hub, conn = FakeGitHub(), ar.open_state(Path(":memory:"), REPO, T0)
                for k in range(100):
                    hub.write(10, 100000000 + k, NOTE % k)
                sizes = []
                for turn in range(1, 9):
                    now = 500 * turn
                    hub.write(now - 200, 200000000 + turn, NOTE % turn)
                    hub.now = now
                    with self.assertRaises(ar.Unknown):
                        ar.read_pass(conn, REPO, hub.fetch, {HUB}, hub.clock)
                    sizes.append(conn.execute("SELECT COUNT(*) FROM versions WHERE comment_id >= 200000000").fetchone()[0])
                    hub.write(now + 1, 200000000 + turn, None)
                self.assertLessEqual(max(sizes), 1, sizes)
                hub.write(5000, 200000999, ASK % "old")
                hub.write(5010, 200000999, NOTE % "withdrawn")
                for now, lag in ((5011, 0), (5009 + age, age)):
                    hub.now, hub.lag = now, lambda lag=lag: lag
                    with self.assertRaises(ar.Unknown):
                        ar.read_pass(conn, REPO, hub.fetch, {HUB}, hub.clock)
                    self.assertEqual(conn.execute("SELECT COUNT(*) FROM asks").fetchone()[0], 0)
                conn.close()

    def test_nothing_past_a_full_second_is_missed_whatever_the_age_of_a_copy_with_calls_of_0_s(self):
        self.sweep_past_a_full_second(0)

    def test_nothing_past_a_full_second_is_missed_whatever_the_age_of_a_copy_with_calls_of_1_s(self):
        self.sweep_past_a_full_second(1)

    def test_nothing_past_a_full_second_is_missed_whatever_the_age_of_a_copy_with_calls_of_44_s(self):
        self.sweep_past_a_full_second(44)

    def sweep_past_a_full_second(self, call_sec):
        """The second cursor: every age up to the settling time, quick and slow calls, asks that arrive between passes."""
        for max_lag in range(0, ar.SETTLE_SEC + 1, 10):
            with self.subTest(lag=max_lag, call=call_sec):
                rng = random.Random(1000 * max_lag + call_sec)
                hub, conn = FakeGitHub(lag=lambda: rng.randint(0, max_lag), call_sec=call_sec), ar.open_state(Path(":memory:"), REPO, T0)
                for k in range(100):
                    hub.write(10, 100000000 + k, NOTE % k)
                wanted = [200000000 + n for n in range(40)]
                for n, number in enumerate(wanted):
                    hub.write(50 + 17 * n, number, ASK % n)
                hub.now = 200
                while hub.now < 2000:
                    with self.assertRaises(ar.Unknown):
                        ar.read_pass(conn, REPO, hub.fetch, {HUB}, hub.clock, per_page=100, max_calls=4)
                    hub.now += 20
                self.assertEqual(sorted(n for (n,) in conn.execute("SELECT comment_id FROM asks")), wanted)
                conn.close()


class ProvenanceTests(ReceiverCase):
    A, B = 100000001, 100000002

    def answered_at(self, number):
        return self.ask(number)["answer_written_at"]

    def test_answer_first_read_after_an_edit_is_not_dated_back(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(20, 100000003, NOTE % "x", author=HUB)
        self.hub.write(40, 100000003, ANSWER % self.A, author=HUB)
        self.read(now=60)
        self.assertEqual(self.answered_at(self.A), ar.iso(at(40)))

    def test_answer_first_read_after_an_edit_is_not_missed_in_the_second_of_its_ask(self):
        self.hub.write(10, self.A, NOTE % "x", author=HUB)
        self.hub.write(10, self.B, ASK % "B")
        self.hub.write(40, self.A, ANSWER % self.B, author=HUB)
        self.read(now=60)
        self.assertEqual((self.open_asks(), self.answered_at(self.B)), ([], ar.iso(at(40))))

    def test_answer_first_read_after_an_edit_takes_nothing_it_may_not_have_meant(self):
        for label, events in (
            ("the ask was edited after the answer was written", ((10, self.A, ASK % "A"), (20, self.B, ANSWER % self.A), (30, self.A, ASK % "A2"), (40, self.B, ANSWER % self.A + " "))),
            ("no ask stood when it was written", ((5, self.B, ANSWER % "the question above"), (10, self.A, ASK % "A"), (40, self.B, ANSWER % "the question above" + " "))),
            ("two asks stood when it was written", ((10, self.A, ASK % "A"), (11, 100000004, ASK % "C"), (20, self.B, ANSWER % "the question above"),
                                                   (30, 100000005, ANSWER % 100000004), (40, self.B, ANSWER % "the question above" + " "))),
            ("the other ask was a note or an ask, unread", ((10, self.A, ASK % "A"), (20, 100000004, NOTE % "C"), (30, self.B, ANSWER % "the question above"), (40, 100000004, ASK % "C"))),
        ):
            with self.subTest(label):
                self.hub = FakeGitHub()
                conn = ar.open_state(Path(":memory:"), REPO, T0)
                for when, number, body in events:
                    self.hub.write(when, number, body, author=ADVISER if body.startswith(("Dot", "build")) else HUB)
                self.hub.now = 60
                ar.read_pass(conn, REPO, self.hub.fetch, {HUB}, self.hub.clock)
                self.assertIsNone(conn.execute("SELECT answer_comment_id FROM asks WHERE comment_id = ?", (self.A,)).fetchone()[0])
                conn.close()

    def test_reading_late_never_closes_an_ask_that_reading_at_once_leaves_open(self):
        """Differential: the same histories read after every event, and read at random times only. A comment is edited once
        at most and no ask is withdrawn, so that all a late reader can lack is what an edited comment said when written.
        A second edit loses a text in between for good, and no reader can tell when it went."""
        rng = random.Random(1263)
        asks, answers = (100000001, 100000002, 100000003), (100000005, 100000006, 100000007)
        closed = 0
        for history in range(1500):
            hub = FakeGitHub()
            full, late = (ar.open_state(Path(":memory:"), REPO, T0) for _ in range(2))
            writes, asking, trail = dict.fromkeys(asks + answers, 0), set(), []
            for step in range(1, 13):
                hub.now = 10 * step
                number = rng.choice([n for n, count in writes.items() if count < 2])
                writes[number] += 1
                if number in asks:
                    author, body = ADVISER, ASK % step if number in asking or rng.random() < 0.8 else NOTE % step
                    if body.startswith("Dot"):
                        asking.add(number)
                else:
                    author = HUB
                    body = rng.choice((ANSWER % rng.choice(asks), ANSWER % "the question above", ANSWER % "the question above", NOTE % step))
                hub.write(hub.now, number, body, author=author)
                trail.append((hub.now, number, body[:24]))
                ar.read_pass(full, REPO, hub.fetch, {HUB}, hub.clock)
                if rng.random() < 0.2 or step == 12:
                    ar.read_pass(late, REPO, hub.fetch, {HUB}, hub.clock)
            sql = "SELECT comment_id FROM asks WHERE answer_comment_id IS NOT NULL"
            by_full, by_late = ({n for (n,) in conn.execute(sql)} for conn in (full, late))
            self.assertEqual(by_late - by_full, set(), f"history={history} {trail}")
            closed += len(by_late)
            full.close()
            late.close()
        self.assertGreater(closed, 200)

    def test_answer_that_becomes_an_ask_gives_up_what_it_answered(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(20, self.B, ANSWER % self.A, author=HUB)
        self.read(now=25)
        self.assertEqual(self.open_asks(), [])
        self.hub.write(30, self.B, ASK % "B", author=HUB)
        self.read(now=35)
        self.assertEqual(self.open_asks(), [self.A, self.B])


class WordingTests(unittest.TestCase):
    def test_quoted_text_asks_nothing(self):
        ask = ASK % 1
        for body in ("- > " + ask, "1. > " + ask, "  * > " + ask, "-   - > " + ask, "    > " + ask, "See:\n```\n" + ask + "\n```\nHandled.",
                     "~~~text\n" + ask + "\n~~~"):
            with self.subTest(body):
                self.assertIsNone(ar.advisor_asking(body))
        for body in ("```\nlog\n```\n" + ask, "````\n```\nlog\n````\n" + ask, "```\nnever closed\n" + ask, "```x``` broke. " + ask):
            with self.subTest(body):
                self.assertEqual(ar.advisor_asking(body), "dot")

    def test_bare_receipt_answers_nothing_and_a_plan_that_speaks_of_one_does(self):
        for body, want in (
            ("ACK: Seen.", None), ("ACK: received, thanks!", None), ("ACK: noted", None), ("ACK: OK.", None), ("DISTINGUISH: Noted.", None), ("ACK: \U0001F44D", None),
            ("ACK: Seen. The repair lands by noon.", "ACK"), ("ACK: noted in card X, owner is the hub.", "ACK"),
            ('ACK: I will fix the label "delivery receipt only" by noon.', "ACK"), ("ACK: I will drop `delivery receipt only` by noon.", "ACK"),
            ("ACK: I will remove the delivery receipt only path by noon.", "ACK"), ("ACK: repair by noon.\n> delivery receipt only.", "ACK"),
            ("ACK: forwarded; delivery receipt only.", None), ('ACK: "delivery receipt".', None),
        ):
            with self.subTest(body):
                self.assertEqual(ar.answer_kind(body), want)

    def test_citations_against_the_comments_they_were_built_from(self):
        """Generated answers: a link of this repository cites its comment; a link of another repository cites nothing known here."""
        rng = random.Random(1263)
        known = {100000001, 100000002}
        for _ in range(800):
            parts, want = ["ACK: by noon."], set()
            for _ in range(rng.randint(1, 4)):
                number = rng.choice((100000001, 100000002, 999999999))
                mine = rng.random() < 0.5
                repo = rng.choice((REPO, REPO.upper())) if mine else rng.choice(("other-org/other-repo", REPO + "-fork", "x/" + REPO.split("/")[1]))
                link = rng.choice((f"https://github.com/{repo}/pull/9#issuecomment-{number}", f"https://github.com/{repo}/issues/9#issuecomment-{number}",
                                   f"github.com/{repo}/pull/9#issuecomment-{number}", f"https://api.github.com/repos/{repo}/issues/comments/{number}"))
                written = rng.choice((link, f"[here]({link})", f"<{link}>", f"see {link}."))
                if rng.random() < 0.2:
                    parts.append(rng.choice((f"\n> {written}\n\n", f"\n~~~text\n{written}\n~~~\n", f"https://github.com/{repo}/actions/runs/{number}")))
                    continue
                parts.append(written)
                if mine:
                    want.add(number)
            self.assertEqual(ar.cited_ids(" ".join(parts), known, REPO), want, parts)


class BoundaryTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="advisor-receiver-test-")
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.db = self.dir / "state.sqlite3"

    def run_main(self, *more, db=None, login=HUB):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            try:
                code = ar.main(["--repo", REPO, "--state-db", str(db or self.db), "--answer-login", login, "--start-at", ar.iso(T0), *more])
            except SystemExit as stop:
                code = stop.code
        return code, out.getvalue()

    def test_login_that_no_account_can_have_is_refused(self):
        for login in ("(deleted account)", "", "a b", "-x"):
            with self.subTest(login):
                self.assertEqual(self.run_main(login=login), (2, ""))
        self.assertEqual(list(self.dir.iterdir()), [])

    def test_state_path_that_is_no_file_is_refused(self):
        (self.dir / "folder").mkdir()
        for db in (self.dir.anchor + "x" + os.sep + "..", self.dir / "folder", self.dir / "folder" / ".."):
            with self.subTest(str(db)):
                self.assertEqual(self.run_main(db=db), (2, ""))
        self.assertEqual([p.name for p in self.dir.iterdir()], ["folder"])

    def test_database_that_holds_only_a_view_is_not_taken_over(self):
        import sqlite3
        conn = sqlite3.connect(self.db)
        conn.execute("CREATE VIEW dashboard AS SELECT 1")
        conn.commit()
        conn.close()
        before = self.db.read_bytes()
        self.assertEqual(self.run_main(), (3, "ADVISOR_RECEIVER_REFUSED reason=foreign-state\n"))
        self.assertEqual(self.db.read_bytes(), before)

    def test_lock_that_fails_is_not_taken_for_another_receiver(self):
        if os.name == "nt":
            import msvcrt as module
            name = "locking"
        else:
            import fcntl as module
            name = "flock"
        with mock.patch.object(module, name, side_effect=OSError(errno.ENOLCK, "no locks available")):
            code, out = self.run_main()
        self.assertEqual(code, 20, out)
        self.assertIn("status=unknown reason=state-failed new=UNKNOWN open=UNKNOWN", out)

    def test_state_that_fails_to_close_keeps_the_exit_code_and_frees_the_lock(self):
        real, taken = ar.open_state, []

        class Closing:
            def __init__(self, conn):
                self.conn = conn

            def __getattr__(self, name):
                return getattr(self.conn, name)

            def close(self):
                self.conn.close()
                raise OSError("close failed")

        real_lock = ar.take_lock
        hub = FakeGitHub()
        hub.now = 1000
        with mock.patch.object(ar, "open_state", lambda *a: Closing(real(*a))), mock.patch.object(ar, "gh_fetch", lambda repo: hub.fetch), \
                mock.patch.object(ar, "take_lock", lambda path: taken.append(real_lock(path)) or taken[-1]):
            code, out = self.run_main()
        self.assertEqual(code, 0, out)
        self.assertTrue(taken[0].closed)


class SecondPassTests(ReceiverCase):
    """The findings A1 to A17 of the adversary pass on bbd4d730."""

    A, B = 100000001, 100000002

    def test_asks_far_behind_a_full_second_are_reached_over_several_passes(self):
        for k in range(100):
            self.hub.write(10, 100000000 + k, NOTE % k)
        for n in range(2200):
            self.hub.write(20 + n, 200000001 + n, (ASK if n == 2199 else NOTE) % n)
        for now in (6000, 6020, 8000):
            self.assertEqual(self.report(now=now)[0], 20)
        self.assertEqual(self.asks(), [200002200])
        self.assertEqual(self.place(), ar.iso(at(10)))   # what the full second hides is still not read
        self.hub.write(9000, 100000000, NOTE % "gone from that second")
        for now in (9200, 9220, 9240):
            code, line = self.report(now=now)
        self.assertEqual((code, self.place()), (0, ar.iso(at(9240 - ar.SETTLE_SEC))), line)

    def test_ask_edited_within_the_second_of_its_answer_is_open(self):
        self.hub.write(10, self.A, ASK % "original")
        self.hub.write(10, self.B, ANSWER % self.A, author=HUB)
        self.read(now=100)
        self.assertEqual(self.open_asks(), [])
        self.hub.write(10, self.A, ASK % "changed after the answer")
        self.read(now=101)
        self.assertEqual(self.open_asks(), [self.A])

    def test_comment_first_read_after_an_edit_may_have_been_a_second_ask(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(15, self.B, ASK % "B")
        self.hub.write(16, 100000003, ANSWER % "the question above", author=HUB)
        self.hub.write(17, self.B, NOTE % "no ask now")
        self.read(now=25)
        self.assertEqual(self.open_asks(), [self.A])
        self.hub.write(30, self.B, ASK % "B")
        self.read(now=35)
        self.assertEqual(self.open_asks(), [self.A, self.B])

    def test_clock_of_github_that_steps_back_behind_the_place_takes_the_place_back(self):
        self.report(now=1000)
        self.assertIn("reason=place-in-future", self.report(now=830)[1])
        self.hub.write(850, self.A, ASK % "created just after the rewind")
        self.assertIn("status=complete reason=- new=1 open=1", self.report(now=1000)[1])

    def test_quoted_citation_names_nothing(self):
        for quoted in ("> https://github.com/%s/pull/1#issuecomment-%d", "~~~text\nhttps://github.com/%s/pull/1#issuecomment-%d\n~~~"):
            with self.subTest(quoted[:2]):
                got = ar.cited_ids(f"ACK: answering #issuecomment-{self.A} by noon.\n" + quoted % (REPO, self.B), {self.A, self.B}, REPO)
                self.assertEqual(got, {self.A})

    def test_only_links_to_comments_name_comments(self):
        api = f"https://api.github.com/repos/{REPO}/issues/comments/777"
        for body, want in ((f"ACK: I will inspect https://github.com/{REPO}/actions/runs/41636891010 by noon.", set()),
                           (f"ACK: I will resolve {api} by noon.", {777}), (f"ACK: see https://github.com/{REPO}/pull/1#discussion_r5 by noon.", set())):
            with self.subTest(body):
                self.assertEqual(ar.cited_ids(body, {self.A}, REPO), want)

    def test_receipt_words_alone_answer_nothing(self):
        for body, want in (("ACK: Roger that.", None), ("ACK: I have seen this, thank you.", None), ("ACK: seen %d" % self.A, None),
                           ("ACK: 20261231", "ACK"), ("ACK: will fix that.", "ACK")):
            with self.subTest(body):
                self.assertEqual(ar.answer_kind(body), want)

    def test_other_accounts_to_answer_take_the_stored_status_back(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(20, self.B, ANSWER % self.A, author=HUB)
        self.report(now=1000)
        ar.assign_all(self.conn, REPO, {"new-hub-account"})
        self.assertEqual(self.conn.execute("SELECT last_status FROM places").fetchone(), ("unknown",))

    def test_renamed_account_counts_under_its_new_name(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(20, self.B, ANSWER % self.A, author=HUB)
        self.read(now=90)
        self.hub.events[1] = (20, self.B, 1, "renamed-hub", ANSWER % self.A)
        ar.assign_all(self.conn, REPO, {"renamed-hub"})
        ar.read_pass(self.conn, REPO, self.hub.fetch, {"renamed-hub"}, self.hub.clock)
        self.assertEqual(self.open_asks(), [])
        self.assertEqual(self.conn.execute("SELECT DISTINCT author FROM texts WHERE comment_id = ?", (self.B,)).fetchall(), [("renamed-hub",)])

    def test_heading_is_read_as_it_is_shown(self):
        for body, want in (("## **Grok** CoS ask\n\nReply with a plan by noon.", "grok"), ("### `Grok` CoS asks\n\nBy noon.", "grok"),
                           ("## Grok CoS asks-driven dashboard\n\nWeekly results.", None)):
            with self.subTest(body):
                self.assertEqual(ar.advisor_asking(body), want)

    def test_quoted_text_in_a_list_or_on_a_following_line_asks_nothing(self):
        for body in ("- ~~~text\n  " + ASK % 1 + "\n  ~~~", "> A past request:\n" + ASK % 1):
            with self.subTest(body):
                self.assertIsNone(ar.advisor_asking(body))
        for body in ("> done\n## Dot: ACK required", "> done\n- Dot: ACK required", ">\nDot: ACK required"):
            with self.subTest(body):
                self.assertEqual(ar.advisor_asking(body), "dot")

    def test_version_dropped_in_a_pass_is_not_missed_later_in_it(self):
        self.hub.write(10, self.A, NOTE % "original")
        for k in range(99):
            self.hub.write(11 + k, 200000000 + k, NOTE % k)
        self.hub.now = 1000

        def fetch(since, size):
            self.hub.now = max(self.hub.now, 1001)
            raw = self.hub.fetch(since, size)
            if self.hub.calls == 1:
                self.hub.write(1001, self.A, ASK % "new")
            self.hub.now = 1002
            return raw

        ar.read_pass(self.conn, REPO, fetch, {HUB}, self.hub.clock)
        self.assertEqual(self.ask(self.A)["asked_at"], ar.iso(at(1001)))

    def test_ask_is_stored_long_enough_to_be_read_even_when_it_is_old(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(20, self.B, ANSWER % self.A, author=HUB)
        self.assertIn("new=1 open=0 ", self.report(now=91 * 86400)[1])
        self.assertEqual(self.asks(), [self.A])
        self.report(now=182 * 86400)
        self.assertEqual(self.asks(), [])

    def test_frame_and_times_in_another_spelling(self):
        empty = answer([], at(1000))
        for label, raw in (("a length that is not that of the body", empty.replace(b"\r\n\r\n", b"\r\nContent-Length: 495\r\n\r\n")),
                           ("a header line without a colon", empty.replace(b"\r\n\r\n", b'\r\nLink <https://api.github.com/x>; rel="next"\r\n\r\n'))):
            with self.subTest(label), self.assertRaises(ar.Unknown):
                ar.parse_page(raw, REPO, T0, 100)
        self.assertEqual(ar.parse_page(empty.replace(b"\r\n\r\n", b"\r\nContent-Length: 2\r\n\r\n"), REPO, T0, 100).comments, [])
        with self.assertRaises(ValueError):
            ar.parse_time("2026-12-31t0:1:2z")
        self.assertEqual(ar.iso(dt.datetime(2026, 12, 30, 18, tzinfo=dt.timezone(dt.timedelta(hours=-6)))), "2026-12-31T00:00:00Z")


class PauseTests(unittest.TestCase):
    def test_stop_in_the_pause_keeps_the_result_of_the_pass(self):
        def sleep(seconds):
            raise KeyboardInterrupt

        def failed(since, size):
            raise ar.Unknown("gh-timeout")

        with tempfile.TemporaryDirectory(prefix="advisor-receiver-test-") as tmp, mock.patch.object(ar, "gh_fetch", lambda repo: failed), \
                contextlib.redirect_stdout(io.StringIO()):
            code = ar.main(["--repo", REPO, "--state-db", str(Path(tmp) / "s.sqlite3"), "--answer-login", HUB, "--start-at", ar.iso(T0),
                            "--until-stopped"], sleep=sleep)
        self.assertEqual(code, 20)


class ThirdPassTests(ReceiverCase):
    """The findings of the adversary pass on 4eb94178."""

    A, B, C = 100000001, 100000002, 100000003

    def test_next_page_without_a_row_the_page_before_ended_with_is_unknown(self):
        for k in range(150):
            self.hub.write(10 + k, 200000000 + k, NOTE % k)
        self.hub.spoil[2] = lambda raw: answer([self.hub.comments(1000)[200000098]], at(1000))
        self.assertIn("status=unknown reason=page-missing", self.report(now=1000)[1])
        self.assertEqual(self.place(), ar.iso(at(109)))

    def test_second_full_second_is_read_once_it_has_shrunk(self):
        for k in range(100):
            self.hub.write(10, 100000000 + k, NOTE % k)
            self.hub.write(11, 200000000 + k, NOTE % k)
        self.hub.write(11, 400000000, ASK % "last of its second")
        self.report(now=1000)
        for k in range(100):
            self.hub.write(1100, 200000000 + k, None)
        for now in (1200, 1400, 1600):
            self.report(now=now)
        self.assertEqual(self.asks(), [400000000])

    def test_answered_ask_in_a_full_second_is_not_forgotten_and_found_anew(self):
        self.hub.write(10, self.A, ASK % "A")
        for k in range(99):
            self.hub.write(10, 200000000 + k, NOTE % k)
        self.hub.write(11, self.B, ANSWER % self.A, author=HUB)
        for now in (1000, 91 * 86400, 91 * 86400 + 20):
            line = self.report(now=now)[1]
        self.assertEqual((self.open_asks(), "new=0 " in line), ([], True), line)

    def test_comment_edited_before_the_reading_got_to_it_was_not_read_before(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(20, self.B, ASK % "B")
        self.hub.write(50, self.C, ANSWER % "the question above", author=HUB)
        for k in range(98):
            self.hub.write(51 + k, 200000000 + k, NOTE % k)
        self.hub.write(300, self.B, NOTE % "formerly B")
        self.hub.spoil[2] = lambda raw: b""
        self.report(now=1000)
        self.assertIn("status=complete reason=- new=0 open=1 ", self.report(now=1020)[1])   # B asks no more, A is not answered

    def test_link_cites_only_the_comment_it_leads_to(self):
        for tail in ("actions/runs/42?example=issuecomment-%d", "pull/99#issuecomment-%d", "pull/1#issuecomment-%dgarbage"):
            with self.subTest(tail):
                self.hub = FakeGitHub()
                self.hub.write(10, self.A, ASK % "A")
                self.hub.write(11, self.B, ASK % "B")
                self.hub.write(20, self.C, f"ACK: I will inspect https://github.com/{REPO}/{tail % self.A} by noon.", author=HUB)
                conn = ar.open_state(Path(":memory:"), REPO, T0)
                self.hub.now = 1000
                ar.read_pass(conn, REPO, self.hub.fetch, {HUB}, self.hub.clock)
                self.assertEqual(conn.execute("SELECT COUNT(*) FROM asks WHERE answer_comment_id IS NULL").fetchone()[0], 2)
                conn.close()

    def test_wording(self):
        for body in ("ACK: received. This is only a delivery receipt.", "ACK: taken note, only a delivery receipt."):
            with self.subTest(body):
                self.assertIsNone(ar.answer_kind(body))
        self.assertEqual(ar.advisor_asking("## [Grok](https://example.invalid/) CoS ask"), "grok")
        self.assertIsNone(ar.advisor_asking("<!--\n## Grok CoS ask\n-->\nOrdinary note."))
        self.assertEqual(ar.advisor_asking("> # Handled\nDot: ACK required."), "dot")
        self.assertEqual(ar.answer_kind("ACK:\n> # Earlier\nRepair by noon."), "ACK")
        self.assertEqual(ar.cited_ids("ACK: by noon.\n\n> # Earlier\n#issuecomment-100000001", set(), REPO), {100000001})

    def test_text_left_from_after_a_rewind_does_not_outrank_the_new_one(self):
        self.hub.write(100, self.A, ASK % "A")
        self.report(now=200)
        self.hub.write(1100, self.A, NOTE % "withdrawn")
        self.report(now=1200)
        self.assertIn("reason=place-in-future", self.report(now=900)[1])
        self.hub.events = [e for e in self.hub.events if e[0] == 100]
        self.hub.write(920, self.A, ASK % "reopened")
        self.assertIn("open=1 ", self.report(now=1000)[1])

    def test_host_clock_does_not_decide_what_is_forgotten(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(20, self.B, ANSWER % self.A, author=HUB)
        self.hub.skew_sec = -95 * 86400
        self.report(now=100 * 86400)
        self.hub.skew_sec = 0
        self.report(now=100 * 86400 + 20)
        self.assertEqual(self.asks(), [self.A])

    def test_row_from_after_the_answer_itself_is_unknown(self):
        self.hub.write(10, self.A, ASK % "A")
        self.report(now=100)
        self.hub.spoil[2] = lambda raw: raw.replace(b'"updated_at": "2026-12-31T00:00:10Z"', b'"updated_at": "2026-12-31T01:23:20Z"')
        self.assertIn("status=unknown reason=answer-from-the-future", self.report(now=1000)[1])

    def test_status_line_headers_and_host_are_read_strictly(self):
        empty = answer([], at(1000))
        for raw in (empty.replace(b"HTTP/2.0", b"HTTP/nonsense"), empty.replace(b"200 OK\r\n", b"200 OK\x85")):
            with self.subTest(raw[:30]), self.assertRaises(ar.Unknown):
                ar.parse_page(raw, REPO, T0, 100)
        row = FakeGitHub()
        row.write(10, self.A, ASK % "A")
        raw = answer(list(row.comments(10).values()), at(100)).replace(b"https://github.com/", b"https://g\\u0131thub.com/")
        with self.assertRaises(ar.Unknown):
            ar.parse_page(raw, REPO, T0, 100)


class ForeignLayoutTests(BoundaryTests):
    def test_database_with_the_names_but_another_layout_is_not_taken_over(self):
        import sqlite3
        conn = sqlite3.connect(self.db)
        for statement in ("CREATE TABLE asks (x)", "CREATE TABLE texts (x)", "CREATE TABLE versions (x)",
                          "CREATE TABLE places (repo TEXT PRIMARY KEY, start_at TEXT, read_through TEXT)", f"PRAGMA user_version = {ar.STATE_VERSION}"):
            conn.execute(statement)
        conn.commit()
        conn.close()
        before = self.db.read_bytes()
        self.assertEqual(self.run_main(), (3, "ADVISOR_RECEIVER_REFUSED reason=foreign-state\n"))
        self.assertEqual(self.db.read_bytes(), before)

    def test_stop_while_the_line_is_printed_does_not_leave_complete_stored(self):
        hub = FakeGitHub()
        hub.now = 1000
        real = print

        def stopped(*args, **kwargs):
            if "status=complete" in str(args[0]):
                raise KeyboardInterrupt
            real(*args, **kwargs)

        with mock.patch.object(ar, "gh_fetch", lambda repo: hub.fetch), mock.patch("builtins.print", stopped):
            code, _ = self.run_main()
        conn = ar.sqlite3.connect(self.db)
        self.addCleanup(conn.close)
        self.assertEqual((code, conn.execute("SELECT last_status FROM places").fetchone()), (20, ("unknown",)))

    def test_database_with_the_mark_of_another_application_is_not_taken_over(self):
        import sqlite3
        for label, build in (("empty", lambda: sqlite3.connect(self.db)), ("with this layout", lambda: ar.open_state(self.db, REPO, T0))):
            with self.subTest(label):
                conn = build()
                conn.execute("PRAGMA application_id = 1234")
                conn.close()
                before = self.db.read_bytes()
                self.assertEqual(self.run_main(), (3, "ADVISOR_RECEIVER_REFUSED reason=foreign-state\n"))
                self.assertEqual(self.db.read_bytes(), before)
                self.db.unlink()


class FourthPassTests(ReceiverCase):
    """The findings of the adversary pass on 7ebc83dd: no ask is closed or passed over on something that was not read."""

    A, B, C = 100000001, 100000002, 100000003

    def fresh(self, hub, now):
        """The open asks that a new state finds in the same feed."""
        conn = ar.open_state(Path(":memory:"), REPO, T0)
        self.addCleanup(conn.close)
        hub.now = now
        ar.read_pass(conn, REPO, hub.fetch, {HUB}, hub.clock)
        return {n for (n,) in conn.execute("SELECT comment_id FROM asks WHERE withdrawn_at IS NULL AND answer_comment_id IS NULL")}

    def test_short_next_page_that_keeps_the_last_row_is_unknown(self):
        for k in range(150):
            self.hub.write(10 + k, 200000000 + k, ASK % k)
        self.hub.spoil[2] = lambda raw: answer([self.hub.comments(1000)[200000099]], at(1000))
        self.assertIn("status=unknown reason=page-missing new=100 open=UNKNOWN", self.report(now=1000)[1])
        self.assertEqual(self.place(), ar.iso(at(109)))
        self.assertIn("status=complete reason=- new=50 open=150 ", self.report(now=1020)[1])

    def test_a_next_page_cut_below_what_was_announced_never_moves_the_place_past_an_unread_comment(self):
        """Every cut of every page after the first one, over random feeds. The feed itself says what is still unread, and
        the number of pages how many comments were announced at least; a cut that leaves so many is the named limit."""
        rng, cuts = random.Random(1263), 0
        for case in range(150):
            hub, second = FakeGitHub(since_included=case % 3 != 0), 10
            for k in range(rng.randint(6, 19)):
                second += rng.choice((0, 1, 1, 2)) if sum(e[0] == second for e in hub.events) < 3 else 1
                hub.write(second, 100000000 + k, ASK % k)
            for call, keep in itertools.product((2, 3, 4), range(5)):
                conn = ar.open_state(Path(":memory:"), REPO, T0)
                hub.now, hub.calls = 1000, 0

                pages = {}

                def look(raw):
                    pages["before"] = raw
                    return raw

                def cut(raw):
                    rows = json.loads(raw.partition(b"\r\n\r\n")[2])
                    head, _, body = pages["before"].partition(b"\r\n\r\n")
                    last = re.search(rb'&page=([0-9]+)>; rel="last"', head)
                    announced = (int(last.group(1)) - 2) * 5 + 1 if last else 0
                    shown = [row["id"] for row in json.loads(body)]
                    if len(rows) <= keep or sum(row["id"] not in shown for row in rows[:keep]) >= announced:
                        return raw
                    nonlocal cuts
                    cuts += 1
                    return answer(rows[:keep], at(1000))

                hub.spoil = {call - 1: look, call: cut}
                with contextlib.suppress(ar.Unknown):
                    ar.read_pass(conn, REPO, hub.fetch, {HUB}, hub.clock, per_page=5)
                place = conn.execute("SELECT read_through FROM places").fetchone()[0]
                stored = {n for (n,) in conn.execute("SELECT comment_id FROM asks")}
                passed = {n for n, row in hub.comments(1000).items() if row["updated_at"] < place}
                self.assertEqual(passed - stored, set(), f"case={case} call={call} keep={keep}")
                hub.spoil = {}
                ar.read_pass(conn, REPO, hub.fetch, {HUB}, hub.clock, per_page=5)
                self.assertEqual(conn.execute("SELECT COUNT(*) FROM asks").fetchone()[0], len(hub.events))
                conn.close()
        self.assertGreater(cuts, 500)

    def test_ask_hidden_by_a_full_second_was_not_read_before(self):
        self.hub.write(5, self.A, ASK % "A")
        for k in range(100):
            self.hub.write(10, 200000000 + k, NOTE % k)
        self.hub.write(10, 300000000, ASK % "behind the page")
        self.hub.write(20, self.C, "ACK: Plan by noon.", author=HUB)
        self.assertIn("reason=crowded-second", self.report(now=1000)[1])
        self.hub.write(1010, 300000000, "No request now.")
        self.hub.write(1010, 200000000, None)
        self.assertIn("status=complete reason=- new=0 open=1 ", self.report(now=1200)[1])
        self.assertEqual(self.open_asks(), [self.A])

    def test_ask_hidden_by_a_second_full_second_was_not_read_before(self):
        self.hub.write(5, self.A, ASK % "A")
        for k in range(100):
            self.hub.write(10, 200000000 + k, NOTE % k)
            self.hub.write(50, 210000000 + k, NOTE % k)
        self.hub.write(50, 300000000, ASK % "behind the second page")
        self.hub.write(60, self.C, "ACK: Plan by noon.", author=HUB)
        for k in range(50):
            self.hub.write(61 + k, 220000000 + k, NOTE % k)
        self.report(now=1000)
        for k in range(100):   # both seconds are empty now, and the pass stops before its end
            self.hub.write(1100, 200000000 + k, None)
            self.hub.write(1100, 210000000 + k, None)
        for k in range(100):
            self.hub.write(1101 + k, 230000000 + k, NOTE % k)
        self.hub.write(1300, 300000000, "No request now.")
        self.hub.spoil[self.hub.calls + 2] = lambda raw: b""
        self.report(now=1500)
        self.report(now=1520)
        self.assertIn("status=complete", self.report(now=1540)[1])
        self.assertEqual(self.open_asks(), [self.A])

    def test_answer_and_withdrawal_from_before_a_rewind_are_gone(self):
        for label, event in (("answer", (self.B, ANSWER % self.A, HUB)), ("withdrawal", (self.A, "withdrawn", ADVISER))):
            for skew in (0, -400):   # a host clock that runs behind holds the place back
                with self.subTest(label, skew=skew):
                    self.hub = FakeGitHub(skew_sec=skew)
                    for table in ("asks", "texts", "versions", "places"):
                        self.conn.execute(f"DELETE FROM {table}")
                    self.reopen()
                    self.hub.write(100, self.A, ASK % "A")
                    self.report(now=200)
                    self.hub.write(1100, event[0], event[1], author=event[2])
                    self.assertIn("open=0 ", self.report(now=1200)[1])
                    self.hub.events = self.hub.events[:1]
                    self.assertIn("status=unknown reason=place-in-future", self.report(now=1000)[1])
                    self.assertIn("status=complete reason=- new=1 open=1 ", self.report(now=1000)[1])

    def test_a_rewind_of_any_length_ends_with_what_is_in_the_feed(self):
        """Steps back from 0 to 600 s in steps of 10, on both sides of SETTLE_SEC. Left out is the named limit: a row that
        went with a step of SETTLE_SEC or less."""
        for back, skew in itertools.product(range(0, 601, 10), (0, -400)):
            with self.subTest(back=back, skew=skew):
                hub, conn = FakeGitHub(skew_sec=skew), ar.open_state(Path(":memory:"), REPO, T0)
                hub.write(100, self.A, ASK % "A")
                hub.write(300, self.B, ASK % "B")
                hub.write(650, 100000004, ANSWER % self.B, author=HUB)
                hub.write(1100, self.C, ANSWER % self.A, author=HUB)
                hub.now = 1200
                ar.read_pass(conn, REPO, hub.fetch, {HUB}, hub.clock)
                now = 1200 - back
                hub.events = [e for e in hub.events if e[0] <= now]
                if back <= ar.SETTLE_SEC and len(hub.events) == 3:
                    conn.close()
                    continue
                for _ in range(2):
                    hub.now = now
                    with contextlib.suppress(ar.Unknown):
                        ar.read_pass(conn, REPO, hub.fetch, {HUB}, hub.clock)
                got = {n for (n,) in conn.execute("SELECT comment_id FROM asks WHERE answer_comment_id IS NULL")}
                self.assertEqual(got, self.fresh(hub, now))
                conn.close()

    def test_which_asks_an_answer_with_links_closes(self):
        here = f"https://github.com/{REPO}/pull/1#issuecomment-"
        for reply, still_open in (
            (f"ACK: Plan by noon for [issuecomment-{self.A}]({here}{self.B}).", [self.A]),
            (f"ACK: Plan by noon for [issuecomment-{self.A}]({here}{self.B} \"{self.A}\").", [self.A]),
            (f"ACK: Plan by noon for [the ask [{self.A}]]({here}{self.B}).", [self.A]),
            (f"ACK: Plan by noon for [issuecomment-{self.A}](https://example.invalid/).", [self.A, self.B]),
            (f"ACK: Plan by noon for #issuecomment-{self.A}. <!-- #issuecomment-{self.B} -->", [self.B]),
            (f"ACK: Plan by noon for [issuecomment-{self.A}][x]\n\n[x]: {here}{self.B}", [self.A, self.B]),
            (f"ACK: Plan by noon for <a href=\"{here}{self.B}\">issuecomment-{self.A}</a>.", [self.A, self.B]),
            (f"ACK: Plan by noon for [this]({here}{self.A}) and [that]({here}{self.B}).", []),
            (f"ACK: Plan by noon for issuecomment&#45;{self.A}.", [self.B]),
        ):
            with self.subTest(reply):
                hub = FakeGitHub()
                hub.write(10, self.A, ASK % "A")
                hub.write(11, self.B, ASK % "B")
                hub.write(20, self.C, reply, author=HUB)
                self.assertEqual(sorted(self.fresh(hub, 1000)), still_open)

    def test_receipt_stays_one_whatever_is_around_its_words(self):
        for body in ("ACK: Seen.", "ACK: [Seen](https://example.invalid/).", "ACK: Seen. <!-- forwarded -->", "ACK: _Seen_.", "ACK: **Seen**, `ok`.",
                     "ACK: <b>Seen</b>.", "ACK: Seen.&nbsp;", "ACK: Seen https://example.invalid/forwarded", "ACK: this is a **delivery receipt** for the owner.",
                     "ACK: ![forwarded](https://example.invalid/x.png) Seen.", "ACK: Seen.\r> The repair lands by noon."):
            with self.subTest(body):
                self.assertIsNone(ar.answer_kind(body))
        self.assertEqual(ar.answer_kind("ACK: [the repair](https://example.invalid/) lands by noon."), "ACK")

    def test_ask_is_found_as_it_is_shown(self):
        for body, want in (
            ("Notes\r## Grok CoS ask\r", "grok"), ("## Gro&#107; CoS ask", "grok"), ("> > ## Handled\nDot: ACK required.", "dot"),
            ("## Grok CoS ask&#x2011;response\n", None), ("**ACK** required. Dot", "dot"), ("_Dot_: please<br>ack", "dot"),
            ("**ACK**/**DISTINGUISH** by noon. Dot", "dot"), ("Dot `ACK`&nbsp;required", "dot"), ("Dot: <b>ACK</b> <b>required</b>", "dot"),
            ("> done\n---\nDot: ACK required", "dot"), ("> ```\n> log\nDot: ACK required", "dot"), ("> - # Done\nDot: ACK required", "dot"),
            ("<!--\n```\n-->\nDot: ACK required\n```\nlog\n```", "dot"), ("An open <!-- mark\n\nDot: ACK required\n\nand --> its end", "dot"),
            ("[note](Dot: ACK required by noon)", "dot"), ("<!--> Dot: ACK required", "dot"),
            ("Dot: no ACK required.", "dot"),   # the named limit: it only shows too much
        ):
            with self.subTest(body):
                self.assertEqual(ar.advisor_asking(body), want)

    def test_generated_comments_against_the_blocks_they_were_built_from(self):
        """An ask counts exactly when one of the shown blocks asks, however it is marked up; hidden blocks change nothing."""
        rng, asks = random.Random(1263), 0
        words = ("Dot:", "ACK", "required", "by", "noon.")
        wraps = ("%s", "%s", "**%s**", "_%s_", "`%s`", "<b>%s</b>", "[%s](https://example.invalid/a_(b))", '<span title="x">%s</span>')
        hidden = ("> %s", "> > # Old\n> %s", "- > %s", "```text\n%s\n```", "~~~\n> %s\n~~~", "<!-- %s -->", "<!--\n```\n> %s\n-->", "A word <!-- %s --> in between.")
        ask = " ".join(words)
        for case in range(3000):
            blocks, shown = [], False
            for _ in range(rng.randint(1, 5)):
                kind = rng.random()
                if kind < 0.25:
                    marked = [rng.choice(wraps) % word for word in words]
                    marked[1] = marked[1].replace("ACK", rng.choice(("ACK", "A&#67;K", "&#x41;CK")))
                    blocks.append(rng.choice((" ", "&nbsp;", "\n")).join(marked))
                    shown = True
                elif kind < 0.8:
                    blocks.append(rng.choice(hidden) % ask)
                else:
                    blocks.append(rng.choice(("Dot wrote a note.", "---", "## Results", "```\nnever asked\n```", "* a\n* b")))
            body = "\n\n".join(blocks).replace("\n", rng.choice(("\n", "\r\n", "\r")))
            self.assertEqual(ar.advisor_asking(body), "dot" if shown else None, f"case={case} {body!r}")
            asks += shown
            extra = (rng.choice(hidden[:-1]) % "The repair lands by noon.").replace("\n", rng.choice(("\n", "\r\n", "\r")))
            self.assertIsNone(ar.answer_kind("ACK: Seen.\n\n" + extra), extra)
            self.assertEqual(ar.answer_kind("ACK: The repair lands.\n\n" + extra), "ACK", extra)
        self.assertGreater(asks, 1000)

    def test_changed_text_of_the_same_second_has_its_own_times(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(11, self.B, ASK % "B")
        self.hub.write(20, self.C, ANSWER % self.A, author=HUB)
        self.read(now=100)
        self.hub.write(20, self.C, ANSWER % self.B, author=HUB)
        self.read(now=101)
        self.assertEqual((self.open_asks(), self.ask(self.B)["answer_seen_at"]), ([self.A], ar.iso(at(101))))

    def test_changed_text_of_the_same_second_is_kept_for_its_own_90_days(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(20, self.B, ANSWER % self.A, author=HUB)
        self.read(now=25)
        self.hub.write(20, self.B, ANSWER % self.A + " Changed.", author=HUB)
        self.read(now=100)
        self.read(now=ar.KEEP_DAYS * 86400 + 50)
        self.assertEqual(self.asks(), [self.A])
        self.read(now=ar.KEEP_DAYS * 86400 + 400)
        self.assertEqual(self.asks(), [])


class FifthPassTests(ReceiverCase):
    """The findings of the adversary pass on 78bc12b9."""

    A, B, C, D = 100000001, 100000002, 100000003, 100000004

    def closed_by(self, body):
        """Whether this reply closes the only ask of its thread."""
        hub, conn = FakeGitHub(), ar.open_state(Path(":memory:"), REPO, T0)
        self.addCleanup(conn.close)
        hub.write(10, self.A, ASK % "A")
        hub.write(20, self.C, body, author=HUB)
        hub.now = 1000
        ar.read_pass(conn, REPO, hub.fetch, {HUB}, hub.clock)
        return conn.execute("SELECT answer_comment_id FROM asks").fetchall() == [(self.C,)]

    def test_pages_from_copies_of_different_age_close_nothing(self):
        self.hub.write(5, self.A, ASK % "A")
        self.hub.write(20, self.B, ASK % "B")
        self.hub.write(40, self.C, "ACK: Plan by noon.", author=HUB)
        for k in range(98):
            self.hub.write(21 + k // 2, 200000000 + k, NOTE % k)
        self.hub.write(70, 300000000, NOTE % "last")
        self.hub.write(150, self.B, "No request now.")
        lags = iter((0, 120))
        self.hub.lag = lambda: next(lags, 0)
        for now in (200, 220):
            self.report(now=now)
            self.assertIn(self.A, self.open_asks())

    def test_answer_beside_an_ask_that_a_full_second_hides_closes_nothing(self):
        self.hub.write(5, self.A, ASK % "A")
        for k in range(100):
            self.hub.write(10, 200000000 + k, NOTE % k)
        self.hub.write(10, 300000000, ASK % "hidden")
        self.hub.write(20, self.C, "ACK: Plan by noon.", author=HUB)
        self.assertIn("reason=crowded-second", self.report(now=1000)[1])
        self.assertEqual(self.open_asks(), [self.A])

    def test_row_of_the_page_before_with_a_new_time_is_no_new_row(self):
        for label, moved in (("the anchor", (200000099,)), ("an earlier row", (200000099, 200000005))):
            with self.subTest(label):
                self.hub = FakeGitHub()
                conn = ar.open_state(Path(":memory:"), REPO, T0)
                self.addCleanup(conn.close)
                for k in range(100):
                    self.hub.write(10 + k, 200000000 + k, ASK % k)
                self.hub.write(110, self.B, ASK % "on the second page")

                def second(raw, moved=moved):
                    rows = [dict(self.hub.comments(1000)[n]) for n in moved]
                    rows[-1]["updated_at"] = ar.iso(at(111))
                    return answer(rows, at(1000))

                self.hub.spoil[2] = second
                self.hub.now = 1000
                with self.assertRaises(ar.Unknown) as caught:
                    ar.read_pass(conn, REPO, self.hub.fetch, {HUB}, self.hub.clock)
                self.assertEqual(caught.exception.reason, "page-missing")
                self.hub.now = 1020
                ar.read_pass(conn, REPO, self.hub.fetch, {HUB}, self.hub.clock)
                self.assertEqual(conn.execute("SELECT COUNT(*) FROM asks WHERE comment_id = ?", (self.B,)).fetchone(), (1,))

    def test_note_that_becomes_an_ask_in_the_second_of_an_answer_is_open(self):
        for reply in ("ACK: Plan by noon.", ANSWER % self.A):
            with self.subTest(reply):
                hub, conn = FakeGitHub(), ar.open_state(Path(":memory:"), REPO, T0)
                self.addCleanup(conn.close)
                hub.write(10, self.A, "Status only.")
                hub.write(10, self.C, reply, author=HUB)
                for now in (10, 11):
                    hub.now = now
                    ar.read_pass(conn, REPO, hub.fetch, {HUB}, hub.clock)
                    hub.write(10, self.A, "Dot: ACK required. Plan by noon.")
                self.assertEqual(conn.execute("SELECT answer_comment_id FROM asks").fetchall(), [(None,)])

    def test_edit_of_one_answer_does_not_move_another_one(self):
        self.hub.write(10, self.A, ASK % "A")
        self.hub.write(11, self.B, ASK % "B")
        self.hub.write(20, self.C, f"ACK: Plan for {self.A} by noon.", author=HUB)
        self.hub.write(20, self.D, "ACK: Plan for the other item by noon.", author=HUB)
        self.read(now=20)
        self.hub.write(20, self.C, f"ACK: Plan for {self.B} by noon.", author=HUB)
        self.read(now=21)
        self.assertEqual((self.open_asks(), self.ask(self.B)["answer_comment_id"]), ([self.A], self.C))

    def test_which_replies_close_the_only_ask(self):
        there = f"https://github.com/{REPO}/pull/1#issuecomment-{self.A}"
        for body, closes in (
            (f"ACK: Plan for [the inline review](/{REPO}/pull/1#discussion_r1234567890) by noon.", False),
            (f"ACK: Plan for [the other thread](/{REPO}/pull/2#issuecomment-{self.A}) by noon.", False),
            (f"ACK: Plan for [the other thread](../pull/2#issuecomment-{self.A}) by noon.", False),
            (f"ACK: Plan for /{REPO}/pull/2#issuecomment-{self.A} by noon.", False),
            (f"ACK: Plan for [the item][x] by noon.\n\n- Another note.\n\n    [x]: {there}", False),
            (f"    ACK: Plan for #issuecomment-{self.A} by noon.", False),
            (f"ACK: Received and forwarded. Details pending. #issuecomment-{self.A}", False),
            (f"ACK: Received {self.A}. :thumbsup:", False),
            (f"ACK: Plan by noon.\n\n<!-- mlvapp-cos-reply:v1 ask={self.A} -->", False),   # named limit
            ("ACK: Plan by noon.", False),                                                 # named limit
            (f"ACK: Plan for [this](/{REPO}/pull/1#issuecomment-{self.A}) by noon.", True),
            (f"ACK: Plan for [this](#issuecomment-{self.A}) by noon.", True), (f"ACK: Plan for {there} by noon.", True),
            (f"\r\n  ACK: Plan for #issuecomment-{self.A} by noon.", True),
            (f"ACK: Plan for #issuecomment-{self.A} by noon.\n\n<!--\n[x]: {there}\n-->", True),
        ):
            with self.subTest(body):
                self.assertEqual(self.closed_by(body), closes)

    def test_ask_between_marks_that_are_no_fence_and_with_unseen_characters(self):
        for body, want in (
            ("    ```\n\nDot: ACK required. Plan by noon.\n\n    ```", "dot"), ("- ```\n  log\nDot: ACK required\n```\nlog\n```", "dot"),
            ("    > done\nDot: ACK required", "dot"), ("```\nlog\n    ```\nDot: ACK required\n```", None),
            ("    ```\n\nDot: ACK required\n\n```\nlog\n```", "dot"),
            ("## Gr\u200bok CoS ask", "grok"), ("## Gr&#8203;ok CoS ask", "grok"), ("## Grok CoS asks\uff0dtracker", None),
        ):
            with self.subTest(body):
                self.assertEqual(ar.advisor_asking(body), want)

    def test_ask_that_comes_back_asks_since_then(self):
        for when, body in ((10, "Dot: ACK required. Original request."), (30, "No request now."), (50, "Dot: ACK required. New request.")):
            self.hub.write(when, self.A, body)
            self.report(now=when)
        self.assertEqual((self.ask(self.A)["asked_at"], self.open_asks()), (ar.iso(at(50)), [self.A]))

    def test_passes_go_on_when_nobody_reads_the_output(self):
        class Gone(io.StringIO):
            def flush(self):
                raise BrokenPipeError(32, "pipe closed")

        for more, passes in (((), 1), (("--until-stopped",), 3)):
            with self.subTest(more):
                hub, pauses, out = FakeGitHub(), [], Gone()
                hub.now = 1000

                def sleep(seconds, pauses=pauses):
                    pauses.append(seconds)
                    if len(pauses) == 3:
                        raise KeyboardInterrupt

                with tempfile.TemporaryDirectory(prefix="advisor-receiver-test-") as tmp, mock.patch.object(ar, "gh_fetch", lambda repo: hub.fetch), \
                        contextlib.redirect_stdout(out):
                    code = ar.main(["--repo", REPO, "--state-db", str(Path(tmp) / "s.sqlite3"), "--answer-login", HUB, "--start-at", ar.iso(T0), *more], sleep=sleep)
                self.assertEqual((code, hub.calls, out.getvalue().count("status=")), (20, passes, 1))

    def test_stop_right_after_a_transaction_has_begun_leaves_none_open(self):
        class Stopping:
            def __init__(self, conn):
                self.conn = conn

            def __getattr__(self, name):
                return getattr(self.conn, name)

            def execute(self, sql, *more):
                done = self.conn.execute(sql, *more)
                if sql.startswith("BEGIN"):
                    raise KeyboardInterrupt
                return done

        with self.assertRaises(KeyboardInterrupt), ar.transaction(Stopping(self.conn)):
            self.fail("not reached")
        self.assertFalse(self.conn.in_transaction)


class SixthPassTests(ReceiverCase):
    """The two blockers of the review on fb9dd577: time on hostile bodies, and an ask behind a block that its container ended."""

    A, B = 100000001, 100000002

    def test_ask_after_a_block_that_its_container_ended_is_found(self):
        for body in (
            "- Evidence:\n  ```\n  log\nDot: ACK required. Plan by noon.\n\n```\nmore log\n```",
            "- ```\n  log\n Dot: ACK required\n```\nlog\n```",
            "- Evidence:\n  ```\n  log\n```\nin a fence\n```\nDot: ACK required\n```\nlog\n```",
            "- Evidence:\n  <!-- x\nDot: ACK required. Plan by noon.",
            "<details>\n```\n</details>\nDot: ACK required\n\n```\nlog\n```",
            "<pre>\n\n```\n</pre>\nDot: ACK required\n\n```\nlog\n```",
            "<x-note>\n```\n</x-note>\nDot: ACK required\n\n```\nlog\n```",
        ):
            with self.subTest(body):
                self.assertEqual(ar.advisor_asking(body), "dot")

    def test_generated_list_items_and_fences_against_how_they_were_built(self):
        """A fence on a continuation line of a list item ends with the item; so the ask after it is shown, and one inside is not."""
        rng, ask = random.Random(1263), "Dot: ACK required"
        for case in range(1500):
            item = rng.choice(("- ", "* ", "1. "))   # a fence stands at most three spaces in
            inside = rng.choice((" " * len(item), " " * (len(item) + 1)))[:3]
            mark = rng.choice(("```", "~~~", "````"))
            opened = [item + "Evidence:", inside + mark] + [inside + "log"] * rng.randint(0, 3)
            after = [mark, "more", mark] * rng.randint(0, 2)
            end = rng.choice(("\n", "\r\n", "\r"))
            shown = end.join(opened + [ask] + [""] + after)
            self.assertEqual(ar.advisor_asking(shown), "dot", f"case={case} {shown!r}")
            quoted = end.join(opened + [inside + ask, inside + mark, "", "Done."] + after)
            self.assertIsNone(ar.advisor_asking(quoted), f"case={case} {quoted!r}")

    def test_number_that_only_one_reading_shows_names_no_ask(self):
        for body in (f"ACK: Plan by noon.\n\n- a\n  ```\n  log\n```\n{self.A}\n```",
                     f"ACK: Plan by noon.\n\n- a\n  ```\n  log\n{self.A}\n\n```\nx\n```",
                     f"ACK: Plan by noon.\n\n  ```\nlog {self.A}\n  ```"):
            with self.subTest(body):
                self.assertEqual(ar.cited_ids(body, {self.A}, REPO), set())
        # the item ends before the second mark, so GitHub shows these words as code
        self.assertIsNone(ar.answer_kind("ACK: Seen.\n\n- ok\n  ```\n  log\n```\nThe repair lands by noon.\n```"))

    def test_number_in_an_indented_code_block_names_no_ask(self):
        for body in (f"ACK: Plan by noon.\n\n    {self.A}", f"ACK: Plan by noon.\r\n\r\n\t#issuecomment-{self.A}\r\n",
                     f"ACK: Plan by noon.\n \n    log\n\n    see {self.A}"):
            with self.subTest(body):
                self.assertEqual(ar.cited_ids(body, {self.A}, REPO), set())
        # the closing mark of a list item's fence can stand this far in; without it the fence would read as never closed
        self.assertEqual(ar.cited_ids(f"ACK: Plan by noon.\n\n- ```\n  {self.A}\n\n    ```", {self.A}, REPO), set())
        for body in (f"ACK: Plan for\n    {self.A} by noon.", f"ACK: Plan by noon.\n\n    log\n\nFor {self.A}."):
            with self.subTest(body):   # a line that runs on from its paragraph is shown as text
                self.assertEqual(ar.cited_ids(body, {self.A}, REPO), {self.A})

    def test_long_character_reference_neither_stops_the_reading_nor_hides_an_ask(self):
        self.hub.write(10, self.A, "A note &#%s;" % ("1" * 5000))
        self.hub.write(20, self.B, ASK % "B")
        code, line = self.report(now=1000)
        self.assertEqual((code, self.open_asks()), (0, [self.B]), line)
        self.assertEqual(ar.cited_ids("ACK: [x](&#%s;) #issuecomment-%d" % ("1" * 5000, self.B), {self.B}, REPO), {self.B})

    def test_character_references_are_spelled_out_as_without_a_limit_on_digits(self):
        limit = sys.get_int_max_str_digits()
        rng = random.Random(1263)
        texts = ["".join(rng.choice(("&#", "&#x", "0", "0" * 4400, "1", "6", "5", "9" * 8, ";", "a", "&", "#", "amp;", " ")) for _ in range(rng.randint(1, 8)))
                 for _ in range(1500)]
        sys.set_int_max_str_digits(0)
        try:
            want = [ar.UNSEEN_RE.sub("", html.unescape(t)) for t in texts]
        finally:
            sys.set_int_max_str_digits(limit)
        self.assertEqual([ar.spelled_out(t) for t in texts], want)

    def test_links_are_found_as_by_the_pattern_without_the_limits_on_white_space(self):
        """The oracle is the earlier pattern: right on short texts, and quadratic on long runs of white space."""
        oracle = re.compile(
            r"(?P<image>!?)\[(?P<label>(?:[^\[\]]|\[[^\[\]]*\])*)\]"
            r"\(\s*(?P<address><[^<>\n]*>|(?:[^()\s]|\([^()\s]*\))*)(?:\s+(?:\"[^\"]*\"|'[^']*'|\([^()]*\)))?\s*\)")
        rng, links = random.Random(1263), 0

        def found(pattern, text):
            return [(m.span(), m["image"], m["label"], m["address"] or "") for m in pattern.finditer(text)]

        for case in range(20000):
            text = "".join(rng.choice(("[a](", ")", "(", " ", "  ", "\n", '"', "'", "<", ">", "x", "!", "[", "]")) for _ in range(rng.randint(1, 12)))
            self.assertEqual(found(ar.LINK_RE, text), found(oracle, text), f"case={case} {text!r}")
            links += bool(oracle.search(text))
        self.assertGreater(links, 1000)

    def test_time_of_the_text_functions_grows_with_the_length_only(self):
        """Each class at n, 2n and 4n. Four times the length may cost eight times the time; quadratic costs sixteen.

        Under FLOOR seconds nothing is judged: there the clock measures its own noise.
        """
        n, floor = 4000, 0.4

        def seconds(text):
            best = None
            for _ in range(3):
                begun = time.perf_counter()
                ar.answer_kind(text), ar.cited_ids(text, set(), REPO, 1), ar.advisor_asking("Dot " + text), ar.advisor_asking(text[5:])
                spent = time.perf_counter() - begun
                best = spent if best is None else min(best, spent)
                if best < floor / 4 or best > 2:
                    break
            return best

        for opener, unit in (("[a](", " "), ("[a](", "\t"), ("[a](", "\n"), ("[a](", " \n"), ("[a](x", " "), ('[a](x "t"', " "), ("[a](b \"", "x"),
                             ("[", "["), ("[", "[a]"), ("[a](", "[a]("), ("", "\u201c"), ("", "\u201c\u201c "), ("", '"'), ("", "`"), ("", "[\n"),
                             ("<a", " "), ("<a ", "x='<a' "), ("<!--", "<!-- x "), ("<", "a"), ("<x", " "), ("- ", "- "), ("> ", "> "),
                             ("```", "`"), ("ack", " "), ("starting with", " "), ("delivery", " "), ("github.com/", "a"), ("&#", "0"), ("&#", "1")):
            with self.subTest(opener=opener, unit=unit):
                times = [seconds("ACK: " + opener + unit * (size // len(unit)) + "x") for size in (n, 2 * n, 4 * n)]
                self.assertLess(times[2], max(8 * times[0], floor), times)


if __name__ == "__main__":
    unittest.main()
