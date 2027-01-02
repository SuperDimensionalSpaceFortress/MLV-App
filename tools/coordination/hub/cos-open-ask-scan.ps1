# cos-open-ask-scan.ps1 - COS-OPEN-ASK-SCAN-1: make the CoS response duty mechanical.
# TRACKED HOME (HUB-TOOLS-TRACKED-1): this is the tracked, profile-driven copy; the live .claude-state\fleet-runs\hub-tools path holds its own copy until cutover. Unbound profile-backed parameters take hub-profile.json.
# COS-SCAN-GROK-ASK-HEADER-R17-FIXTURES-1: a top-level `## Grok CoS ask` / `### Grok CoS ask` heading is an ask too (explicit; never inside a code block, quote, list item or HTML block). See HasAskText.
#   pwsh -NoProfile -File cos-open-ask-scan.ps1 [-BusRoot <clone>] [-Ref origin/master] [-Repo owner/name] [-OutFile <md>] [-FixtureDir <dir>] [-RepoAlias <former repo name>] [-PrStateFile <json>]
# COS-SCAN-NO-HEADER-ADVISORY-PARSE-1 r2 (2026-11-04: 7 bus files UNKNOWN reason=no-header, PRs 742 717 743 744 746 747 447): Dot's advisory records have no `key: value` header. Parse-AdvisoryRecord reads both shapes
#   (bus H1 `# <repo> PR #<n> / <sha> / ADVISORY` + `Primary dot | <utc> |`, and the PR-comment form `ADVISORY[ follow-up] / #<pr> / <sha> / primary dot`); verdict = advisory, ask_utc = the Primary dot time, else the oldest owner
#   advisory comment, else the bus commit time. A follow-up comment that names a disposition target or asks for ACK / DISTINGUISH is an ask (Test-FollowUpAsk). A record that looks like an advisory but fits neither form is
#   `NEEDS-READ pr=<n> ref=<file|comment-id>` (printed, counted as needs_read=<k> on the SCAN header when > 0); its PR row is UNKNOWN reason=needs-read (counted in unknown=, exit 20) so the footer and the gate's row accounting stay consistent.
# COS-SCAN-DOT-BUS-FORMS-2 r1 (2026-12-15: two record shapes Dot publishes were UNKNOWN): Form C `# ADVISORY: [<owner>/]<repo> #<n>` + `Head: `<sha>`` + `Base: `<sha>`` lines (bus pr-847.md) and
#   Form D `# CURRENT HEAD REVIEW <U+2014> <short sha>` (bus pr-838.md; PR number from the file name, head bound by prefix to the PR's current head from data the scan already reads, else
#   `UNKNOWN pr=<n> reason=advisory-head-unbound why=<no-listed-head|prefix-mismatch>`). Both are dated ONLY by the newest bus commit of the file (ask_src=bus-commit; Dot rewrites
#   them per review, so an older owner advisory comment never dates them), else NEEDS-READ. Seam: <N>.head.txt (-FixtureDir / -GhDataDir). See Parse-AdvisoryRecord.
# COS-SCAN-OPEN-PR-NEEDS-READ-IS-UNANSWERED-1 r1 (2026-12-19: Dot's bus records `# MLV-App #<n> | ADVISORY` + `- Reviewed head:` bullets fit no form, so #1139 #1140 #1123 #1102 #1099 were
#   NEEDS-READ + UNKNOWN reason=needs-read, exit 20, and no tick answered them; the thread pass also skipped every PR whose bus row was UNKNOWN, so #1123's Grok CoS asks were never rowed):
#   1. On an OPEN PR a bus record the scan routes to NEEDS-READ (no form fits, or a Form A / C / D record no time can date) is an ask nobody has read. The PR's state, comments and reviews
#      are read as for any ask, the NEEDS-READ line is still printed (needs_read=), and the PR row is
#      `UNANSWERED pr=<n> head=<h8|unknown> ask_utc=<t|UNKNOWN> deadline=<t+24h|UNKNOWN> ref=<record> ask=<the ACK sentence as one token | unread-record> ask_src=needs-read`, unless an
#      OWNER-account comment starting `ACK:` / `DISTINGUISH:` is strictly newer than the record time:
#      `ANSWERED pr=<n> by=<id> <utc> author=<login> kind=<ACK|DISTINGUISH> ref=<record> ask_src=needs-read`. The record time is the newest bus commit of the file (fixture:
#      <N>.latest-committed.txt, else <N>.committed.txt), raised to any newer owner comment / review that asks; a time that cannot be read is UNKNOWN and is NEVER answered (fail closed).
#      Such a record is never counted in unknown= (exit 10, not the blind 20). The ask= token is printable ASCII with no space and no '=' (ask_src stays the LAST field: merge-enqueue
#      anchors it at the end).
#   2. The thread pass no longer loses a needs-read PR (its bus row is no longer UNKNOWN, and its comments are cached), and a thread comment that says `Please ACK` or holds the bus
#      pass's explicit request wording (HasAskText -ExplicitOnly: ACK required / requested, ACK: <plan, starting with ACK) is a thread ask (Test-ThreadAskText).
#   3. Unchanged: on a CLOSED / MERGED PR (state list, fixture state or the live read) and whenever the state or comments cannot be read, the old rows stand
#      (NEEDS-READ + UNKNOWN reason=needs-read, or the read's own UNKNOWN); a record that could not be read at all (bus-blob-read-failed, bus-share-exhausted, non-regular-entry) stays UNKNOWN.
# COS-SCAN-LATEST-ASK-1 r1 (three defects seen 2026-10-16; every false NOASK / false ANSWERED lets a PR with an open CoS ask be enqueued):
#   1. the NEWEST ask counts, not the first: ask_utc is the newest of the bus header time, a stamped bus section that holds an ACK request (heading with a UTC stamp, e.g. `## Iverson ... (2026-10-16T15:49Z ...)`)
#      and an owner-account PR comment that holds one; an ACK answers it only when it is newer (strictly newer than a section / comment ask). An owner comment that itself starts with ACK: / DISTINGUISH: is never an ask.
#   2. an ACK request in the bus text OR in an owner-account PR comment newer than the bus header is an ask whatever the header verdict says (OPEN PRs; CLOSED / MERGED keep the -ExplicitOnly rule).
#      A green-header file with no ask text is therefore probed (`gh pr view`) when its PR is OPEN; the PR states come from ONE `gh pr list --state all` call (a failed call = UNKNOWN pr=- reason=pr-state-list-failed, exit 20).
#   3. bus headers naming the repo's former name (-RepoAlias, taken from the profile's repoAliases) are scanned normally; a truly foreign repo header stays UNKNOWN + exit 20.
#   UNANSWERED and ANSWERED rows end with ` ask_src=<header|bus-commit|section|comment|bus-commit-latest>` (where the ask time came from).
# COS-SCAN-UNDATED-ASK-1 r1b (sol SG-08): a follow-up ask appended to a bus file under an UNSTAMPED heading has no time of its own, so an older ACK looked like an answer to it. The commit time of the NEWEST bus commit that
#   changed the file (`git log -1 --format=%cI <ref> -- <file>`) is now one more ask-time candidate (ask_src=bus-commit-latest): it applies when the file's text holds an ACK request (same HasAskText rule as the file, -ExplicitOnly on
#   CLOSED / MERGED) and no stamped section already dates an ask at or after that commit; like a section / comment ask it is answered only by an ACK strictly newer than it. A commit time that cannot be read is
#   UNKNOWN pr=<N> reason=latest-commit-time-unreadable (never ANSWERED). Cost: any CoS edit to a PR file that carries an ask text re-opens the ask until a newer ACK (the intended fail-closed direction).
#   Fixture seam: <N>.latest-committed.txt (absent = not exercised; present but not a time = unreadable).
# COS-SCAN-REST-BUDGET-1 r1 (2026-10-17 03:38Z: the shared machine token's REST core budget hit 0/5000, the live path made 2-3 REST calls per PR, and the scan was blind for ~45 min):
#   1. The live path reads GitHub through GraphQL ONLY: per PR, `comments` (with the PR state; issue comments, lastEditedAt), `reviews`, `reviewThreads` (their comments), each connection paginated by
#      endCursor. It builds the same data the -GhDataDir seam files carry (view / api / reviews text) and then runs the existing parser UNCHANGED. A failed call, a connection that still says hasNextPage
#      with no further page (cursor missing or not advancing) or more than -MaxGqlPages pages is UNKNOWN for THAT PR only (reason=gh-failed comments|reviews ..., or gh-truncated <kind> ...), never ANSWERED / NOASK.
#      (lane-HUB-TICK-20261017T0400Z\gql-ghdata.ps1 was the hub's by-hand version of this; same queries, same fail-closed rule.) Zero REST core calls: the REST core budget no longer matters to this scan.
#      COS-SCAN-ASK-EDIT-HISTORY-2 r4 (key sol r3 S1 / S2): an incomplete answer is UNKNOWN too: a pageInfo without a JSON boolean hasNextPage (gh-truncated ... pageInfo.hasNextPage missing or not
#      a boolean), and a node that lacks a field its query selects or carries a time field that is neither null nor a non-empty string (gh-failed ... node-field-missing <f> | node-field-not-a-time <f>).
#      Only a JSON null lastEditedAt means "never edited". The same rule holds for the GraphQL-shaped <N>.reviews.json seam file (comments-unparsable).
#   2. `gh api rate_limit` (free, one call) runs once per live scan. Below the floor the scan refuses BEFORE any per-PR call: `UNKNOWN pr=- reason=rate-limit graphql_remaining=<n> floor=<n> ...`, every PR that
#      needs a live read gets `UNKNOWN pr=<N> reason=rate-limit`, exit 20 (via the unknown count). FLOOR (-GraphqlFloor, 0 = computed) = max(100, 2 x (3 x L + 1)) where L = the PRs that need a live read (not known CLOSED / MERGED per the PR-state list, or CLOSED / MERGED with an explicit ACK
#      request in the bus text; NOT the bus file count: the live bus holds ~185 files, ~25 of them live). A full scan costs 3 GraphQL calls per live PR (comments, reviews, reviewThreads; ~1 point each) plus the one
#      PR-state list; twice that leaves room for follow-up pages and for the next consumer of the shared token (25 live PRs -> 152; 76 calls were measured for 25). While the PR-state list itself is fetched the floor is 100.
#      The check runs lazily, at the first live read: a run that needs none (every PR resolved from -PrStateFile) is never refused. An unreadable rate_limit answer does not refuse (the per-PR calls still fail closed on their own).
#   3. The SCAN header carries the budget and the scan's own API cost INSIDE the at= token: `at=<utc>;rest_core=<rem>/<lim>;graphql=<rem>/<lim>;floor=<n>;calls_rest_core=0;calls_graphql=<n>;calls_by_kind=...;calls_rate_limit=<n>`.
#      Why inside at=: merge-gate-tip-legs.ps1 Get-MergeGateScanDigest strips exactly `\sat=\S+` before comparing two scans, and these numbers change on every run; a separate header field or an extra output line would make every
#      merge REFUSED_STALE_EVALUATION. Fixture runs (no gh) keep the old header byte for byte.
# COS-SCAN-REST-BUDGET-1 r2 (2026-12-14: four HUB-TICKs saw NO output; a full live run took ~1082 s and 1334 GraphQL calls because the GraphQL PR list answered [] and every bus PR was read):
#   1. BUDGET: -BudgetSec (default 180) bounds the whole run; every gh / git call's timeout is capped by what is left (Exec kills a timed-out call's process tree). When it is spent the scan
#      stops reading; the PR it was on gets no row; it adds `UNKNOWN pr=- reason=scan-budget-exhausted read=<n> of=<m> budget_s=<b>` and prints ONE `COS_SCAN_PARTIAL read=<n> of=<m>
#      budget_s=<b>` line; exit 20 (a budget overrun is blind, never "no asks"). SCAN files= then counts the per-PR rows printed.
#   2. STREAM: a live run prints each PR's rows as soon as the PR is finished, and the SCAN header and the footer LAST (seam runs keep the old order; -OutFile keeps the old order).
#   3. CACHE: -CacheFile (automatic for a live run with the real gh) keeps each complete, non-empty live read keyed by the PR's REST updated_at (one paginated REST listing per run) and
#      serves it while that updated_at is unchanged and the read is younger than -CacheMaxAgeMin (360; x4 when CLOSED / MERGED). Hits are served first, misses read after, the most
#      recently updated PR first (a spent budget leaves the least active PRs unread). The served
#      text goes through the same parser as a live answer, so the ask rules are unchanged on every PR the scan reads. The floor counts only the misses.
#      COS-SCAN-CACHE-HIT-TRUST-1 r4: a read is kept (and an entry served) only when the read BEGAN at least 301 s (1 s timestamp precision + the 5 min clock budget) after the updated_at
#      it is keyed on, so no change in that same second can be missing from it; a read inside that window is not kept, and the next run reads the PR live (,unsettled:<n>).
#      COS-SCAN-CACHE-HIT-TRUST-2 r1: the same 301 s must also hold on GITHUB's clock: the run's REST listing must hold a row (any PR) at least 301 s newer than the updated_at, stored
#      as settled_by; an entry without one (any earlier entry) is never served. A local clock that runs ahead of GitHub's can no longer make an unsettled read look settled.
#   4. EMPTY LIST: a live `gh pr list` that answers zero PRs while the bus holds records is `UNKNOWN pr=- reason=pr-state-list-failed list-empty bus_files=<n>` (exit 20), the map is dropped.
#      r3 (keys fable r2 B2 + opus r2): NOT when GH-PR-LIST-GRAPHQL-EMPTY-FAILCLOSED-1's guard returned a REST-confirmed EMPTY; that trusted empty list keeps its applied contract (no row, not blind).
# COS-SCAN-REST-BUDGET-1 r3 (keys luna r2 + fable r2 B1: an outage read with an EMPTY comments connection was still trusted, NOASK, and one with a review was even cached):
#   5. TRUST: before a live GraphQL read is used or cached, (a) every issuecomment- / pullrequestreview- id the bus record cites for THIS PR (`/pull/<N>#...`, `/issues/<N>#...`) must be in it,
#      else `UNKNOWN pr=<N> reason=graphql-cited-missing <kind>-<id>`; (b) a read whose comments connection is empty is cross-checked ONCE against REST (`issues/<N>/comments`, kind rest_check,
#      under the budget): REST rows GraphQL did not return -> `UNKNOWN pr=<N> reason=graphql-comments-empty rest_comments=<n>`, an unreadable REST answer -> `... rest=failed <why>`.
#      Neither is cached, neither is ever NOASK / ANSWERED / UNANSWERED. See the block "an empty or citation-missing GraphQL read is not trusted" below.
# COS-HEADER-AHEAD-OF-ASK-COMMENT-1 r2: a bus header dated AFTER the owner ask comment it names (`asks: .../pull/<N>#issuecomment-<id>`) used to make an ACK posted in between read as older than the ask (false UNANSWERED on #468 r10, #465 r7, #470).
#   When that comment resolves to an owner-account comment of the same PR, ask_utc = min(header reviewed_utc, its created_at); ask_src stays `header`. A future-dated header, an outsider / other-PR / absent comment and `asks: none` keep the old behaviour.
# COS-SCAN-THREAD-ONLY-ASK-PR-ENUM-1 (2026-11-10: a CoS ask posted only on the PR thread, with no bus record, was invisible; cos-thread-ask-census.ps1 was the interim by-hand check):
#   Thread pass: every OPEN PR is enumerated from the OPEN entries of the same `gh pr list --state all` call (no new gh call). A PR with no bus record has its issue comments read (one GraphQL `comments` connection live);
#   a bus PR reuses the comments the bus pass already read. The newest thread ask (Test-ThreadAsk: heading with "CoS ask", ACK REQUIRED, Please ACK or DISTINGUISH, Grok G<n> ask header, Dot ADVISORY ask) is answered only by a
#   strictly newer OWNER-account `ACK:` / `DISTINGUISH:` comment. A lane's own publication comment (`## Adversary verdict, pass <n>` / `## <card> r<k>: head ...`) is never an ask.
#   Rows end ` ask_src=thread` and carry no verdict= field (merge-gate-tip-legs reads verdict= as Dot's verdict): `UNANSWERED pr=<N> head=unknown ask_utc= deadline= ask_comment=<id> ask_src=thread`, `ANSWERED pr=<N> by= <utc> author= kind= ask_src=thread`.
#   A thread-only PR with no ask adds no row. A bus PR gets a thread row only when its thread ask is newer than the ask its bus row dated. SCAN files= counts the per-PR rows (bus files + thread rows).
#   Fixture seam: <FixtureDir>\open-prs.json (array of PR numbers); absent = thread pass off. Footer fields and exit codes are unchanged.
# COS-READERS-ALL-ADVISORS-1 r1 (PR 1224 comment 8170312604: the newest ask of a PR was the only one, so any later reply cleared every earlier ask; a merged PR's thread was read by nobody):
#   RULE - ONE ASK, ONE ANSWER. Two or more asks of one PR (comment and review asks) are each open until answered. Only an OWNER-account comment starting `ACK:` / `DISTINGUISH:` answers.
#     a. A reply that NAMES an ask (its link: issuecomment-<id>, discussion_r<id>, pullrequestreview-<id>; or the bare id of 8 or more digits, outside `>` quoted lines) answers the asks it names,
#        and no other, whether it starts with ACK: or DISTINGUISH:. A reply that names two asks answers both.
#     b. A reply that names no ask answers an ask only when exactly ONE ask was open at the time of the reply (so the replies of a one-ask PR keep their meaning).
#     c. Either way the reply must be strictly newer than the ask's newest meaningful edit (the edit rule below).
#     d. The row names the newest open ask. A bus record's own ask (header, stamped section, commit time) has no id and keeps the newest-ask rule.
#     e. An `ADVISORY follow-up` comment reminds of an ask made before it: it is not a second ask.
#   MERGED PRs: a PR merged in the last 14 days with no bus record is read by the thread pass too (explicit asks only), from the mergedAt of the same `gh pr list` call. A list at its 5000 limit, or a
#     merged entry with no readable merge time, is UNKNOWN pr=- reason=merged-list-cut | merged-list-unreadable, never clean. Fixture seam: <FixtureDir>\merged-prs.json ([{number, mergedAt}]); absent = none.
# COS-READERS-ALL-ADVISORS-1 r2 (a live run with the real gh, or -AskListFile): AN OPEN ASK OUTLIVES THE WINDOW. The 14 days limit only where NEW asks are looked for. Every open ask that has an id is
#     kept in a list (CosAskList.ps1: <state folder>\cos-open-ask-list.json) and read again on every run until a reply that fits rule a or b is on its thread. A list that is missing after it once
#     existed, cut, unreadable, locked or not writable is UNKNOWN pr=- reason=ask-list-<what>, exit 20. Merged PRs older than the window are read once each, -RecoveryPerRun per run, from the list's
#     marker on; until the end is reached the scan prints UNKNOWN pr=<next> reason=recovery-incomplete left=<k> header_pr=<next>. The new lines are described at the list pass.
#   Rules made strict in r2: a link counts only on this repository and PR; a reply whose links all go to something else answers nothing here (rule b does not apply to it), nor the record's own ask
#     unless the record cites that comment or the reply names the record's file.
#   -AsksOfPr <n> [-ReplyFile <file>]: the open asks of one PR by the same rules, for Post-CosReply.ps1 (ASKS_OF_PR / OPEN_ASK ... closes=yes|no; exit 0, or 20 when something could not be read).
# COS-SCAN-ASK-EDIT-HISTORY-1 r2 (HUB RULING COS-SCAN-PER-ASK-ROWS-2 r1, 2026-11-22; r2 = keys fable + sol r1 and the hub design of HUB-TICK 20261202T0623Z): a comment ask is dated by its newest edit
#   (SG-10), so an INVISIBLE edit made after the owner's ACK re-opened an answered ask (a false UNANSWERED the hub had to answer or explain every tick).
#   RULE (inverted in r2): every edit still dates the ask, exactly as before, UNLESS it is PROVABLY formatting-only. For an ask comment (bus pass: owner comment; thread pass: any Test-ThreadAsk comment)
#   whose edit is the ONLY thing that makes an owner ACK: / DISTINGUISH: answer look older (an answer created after the comment and at or before its lastEditedAt), the scan reads that comment's edit
#   history ONCE (Resolve-AskEditTime) and dates the ask by the newest version that is NOT formatting-only against the version before it; the created time only when every edit is formatting-only.
#   r6 (keys sol + fable r5, hub ruling): a history that was NEEDED and could not be read or trusted makes the row UNKNOWN reason=edit-history-unreadable comment=<id> why=<reason> (Resolve-AskEditTime lo / hi),
#   never UNANSWERED by default and never ANSWERED; wherever FAIL-CLOSED below says "dated by the edit", read "UNKNOWN when the verdict hangs on it" (-MaxEditHistoryCalls 0 alone still dates by the edit).
#   A lone CR ends a line; asks are detected on the folded text too (Get-AskProbes). Exit codes are unchanged: UNKNOWN (20) wins over 10 (r7; see Exit below).
#   COS-SCAN-ASK-EDIT-HISTORY-2 r3 (ROUND-TAIL, smallest fail-closed subset): formatting-only now means CRLF vs LF ONLY (Test-EditFormatOnly). The whitespace forgiveness described next is
#   RETIRED (a two-space hard break, adversary e4b4624d A2, was the last of a series) and re-filed as COS-SCAN-ASK-EDIT-HISTORY-3; read the next lines as history.
#   Formatting-only (r2, retired) (Test-EditFormatOnly; ordinal compare after ConvertTo-EditWsNorm, which forgives ONLY): CRLF vs LF; spaces / tabs at the end of a line; a run of spaces / tabs of another length
#   BETWEEN two characters of one line; blank lines at the end of the body. Everything else counts, compared byte for byte: every word, case, identifier (safe_mode vs safemode), `~ > # * _`,
#   `<!-- -->`, list markers, code spans, and also indentation, line breaks and blank lines inside the body. Those last three are stricter than "collapse every whitespace run" on purpose: in
#   Markdown a blank line or an indent alone can hide or show text (a link reference definition after a blank line renders nothing; 4 spaces of indent make a code block), so such an
#   edit is not provably formatting-only (guard rows w4 / w5). r1's "the edit ADDED request words" test (substring containment, markdown stripping) is gone: a reworded, re-keyed, un-struck,
#   un-hidden or extended request now dates by its edit by construction.
#   FAIL-CLOSED (dated by the edit, exactly as before): the read fails or has GraphQL errors, an incomplete or malformed shape (hasNextPage true, missing or not a boolean; totalCount missing,
#   not an integer or != the node count; pageInfo / nodes / a version field missing), a history of more than 20 or fewer than 2 versions, a deleted or non-string diff, versions out of order,
#   an oldest version not at createdAt, a newest version not equal (ordinal) to the body / lastEditedAt the scan dated, a comment with no node id, the per-scan cap reached, or an earlier
#   edits read in this scan failed (circuit breaker: one failed call stops the rest, so a hung gh costs at most one -GhTimeoutSec).
#   r8 (key opus r7): (1) each version text is normalised ONCE, by ConvertTo-EditWsNorm (r7 also turned CRLF into LF while reading it, so CR CR LF, two line endings, lost one and an edit that
#   removed a blank line was formatting-only); (2) an answer whose GraphQL errors are all NOT_FOUND is this comment's own failure (why=node-not-found) and does not trip the breaker;
#   (3) the bus pass's UNKNOWN row of an unread history always ends header_pr=<its PR>, as the thread row does, also when the bus header has no pr: line.
#   Query (live): ONE GraphQL call per such comment, node(id) ... on IssueComment userContentEdits(first:20) (diff = the full body of each version, newest first; verified on PR 470 / 789 comments),
#   kind `edits`; zero REST core calls. Budget per scan: at most -MaxEditHistoryCalls (default 10; 0 = off) such calls, so a live scan makes at most 1 (list) + 3 x L (comments, reviews, threads) +
#   follow-up pages + 10 GraphQL calls; one comment is read at most once (cached across the bus and thread passes). The comments query also selects the comment node id (no extra call).
#   Header: calls_graphql counts the edits calls; calls_by_kind gains `,edits:<n>` only when n > 0 and `,edits_skipped:<n>` (comments left dated by their edit because the cap or the breaker
#   refused the read) only when n > 0, so a scan without either keeps its header byte for byte. Rows, footer and exit codes are unchanged.
#   Reviews and review-thread comments keep the SG-10 edit dating (not read here; successor card COS-SCAN-REVIEW-EDIT-HISTORY-1).
#   Seam: -FixtureDir / -GhDataDir <comment id>.edits.json = the GraphQL answer ({"data":{"node":{...}}}); text FAIL = a failed call; absent = no history (fail-closed, today's behaviour).
# COS-SCAN-BUS-PHASE-BUDGET-1 r1 (2026-12-18: HUB-TICKs 1350Z / 1423Z / 1459Z: the bus read took 122-176 s of the 180 s budget, so the PR list was refused at 0 s left and the duty was blind):
#   MEASURED: the hot loop is the per-record `git show <ref>:<path>` (one git process per bus record, ~330 ms each on the hub VM, 502 records = ~165 s); see the bus read below.
#   1. SHARE: the bus read of the records (the `git show` loop) may use at most -BusSharePct (default 40; r2 H5: 100 when the caller passes -BudgetSec) percent of -BudgetSec, measured on the run clock; each `git show` is also capped by
#      what is left of that share. The rest of the budget is kept for the PR list, the bus pass and the thread pass, which therefore always start while budget remains. A record the share
#      left unread is NEVER "no ask": its PR gets `UNKNOWN pr=<N> reason=bus-share-exhausted share_s=<s>` (exit 20), its thread is not judged (the PR is blind through that row), and the
#      run prints the typed `COS_SCAN_PARTIAL read=<n> of=<m> budget_s=<b>` line (read= keeps its meaning, the per-PR rows printed, pinned by Test-CosScanBudget a4; the SCAN header
#      counts the unread records as `;bus_unread=<k>` inside the at= token). The scan-level `UNKNOWN pr=- reason=scan-budget-exhausted` row is still
#      written only when the WHOLE budget ran out (as before). The misses are read newest PR first, so a share that runs out leaves the oldest records unread. -BusSharePct 100 = r0.
#   2. CACHE: -BusCacheFile ('' = automatic, hub-tools\cos-scan-bus-cache.json beside this script, for a live run with the real gh and no -PrStateFile, as -CacheFile; 'off' = off; any
#      other value = that file) keeps every record text read, keyed on the FULL bus commit sha (rev-parse of -Ref), this script's own sha256 and -FeedbackPath. A hit costs no git call and
#      yields the same text a `git show` of that commit gives (stored as base64 of its UTF-8 bytes, bound to its git blob id since r2 B3, decoded strictly), so the rows are byte-identical to a cold read.
#      A missing file is `cold`; a file of another commit / scan version / feedback path is `other-commit` / `other-version` / `other-path`; a truncated, corrupt, non-strict or
#      hash-mismatched file is `unreadable`: each of these is a MISS for every record (never a hit, never a crash). The file is rewritten (temp + rename) right after the bus read.
#   3. SCAN header (inside the at= token, which the merge gate strips): `;bus_cache=<state>,hit:<n>,miss:<n>,stored:<n>[,save:failed]` when the bus cache is on, and the phase clock gains
#      `busread:<ms>` (the end of the record read) and `;bus_share_pct=<p>` after budget_s=. Rows, footer and exit codes are otherwise unchanged.
# COS-SCAN-BUS-PHASE-BUDGET-1 r2 (keys luna / fable / opus key3 on pkg-r1 36715ada, all CHANGES_REQUESTED):
#   B1: every map that keys a record path (the cache file's entries, this run's texts, the hit test) is an ORDINAL dictionary. Git paths are case-sensitive, so a/pr-7.md and A/pr-7.md
#       (or pr-7.md and pr-7.MD) are two records with two texts; r1's PowerShell @{} ignored case and a warm run served one record's text for the other (same class as the :782 fix).
#   B2: the records are listed with `ls-tree -r -z` (paths are never quoted, so a path git would quote, e.g. a non-ASCII folder, is listed and read; r0 / r1 dropped it with no row). A
#       record whose number is not ASCII digits within Int32 (pr-99999999999.md) gets `UNKNOWN pr=- reason=bus-record-pr-unparseable path=<path>` (exit 20); r1 dropped it with no row,
#       r0 read it under a stale number. Every record ls-tree lists ends in a row: read, UNKNOWN with a reason, or (the whole budget spent) the partial row.
#   B3: a cache entry is bound to the git blob id that the pinned commit's ls-tree lists for that exact path. A hit is served only when the entry's oid AND the git blob hash of the
#       stored text both equal the listed blob id; anything else is a per-record miss (counted ,oid_mismatch:<n>). Schema cos-scan-bus-cache.v2, entries {path, pr, oid, b64}. A fresh
#       read is stored only when its text hashes to the listed blob id (else ,not_stored:<n>: that record is read live every run). The file key (bus commit, scan sha256,
#       -FeedbackPath) is unchanged, so another commit is still a whole-file miss (carrying entries across commits is not built here).
#   H2: the typed partial line names the unread records as its own field: `COS_SCAN_PARTIAL read=<n> of=<m> budget_s=<b> bus_unread=<k>` (the field only when k > 0).
#   H3: committed= and the per-record commit-time reads (Get-FeedbackCommitTime, Get-FeedbackLatestCommitTime) use the same pinned full sha as ls-tree and show ($script:busPin).
#   H4: a temp file a killed scan left beside the cache (<cache leaf>.tmp-<pid> of a pid that is not running, or older than 1 h) is deleted on the next run with the cache on
#       (,tmp_cleaned:<n>); a temp file is never read. The cache stays in hub-tools: the r1 contract allows a fleet-runs-local path or hub-tools only, and the PR cache's
#       hub-autopilot folder is neither.
#   H5: -BusSharePct not passed = 40 when -BudgetSec is not passed either (the hub tick's A0 call), 100 (r0) when the caller passes -BudgetSec (merge-enqueue's final freshness scan,
#       -BudgetSec 840, keeps the whole budget for the bus read). An explicit -BusSharePct always wins. The SCAN header's bus_share_pct= is the share in force.
# COS-SCAN-BUS-PHASE-BUDGET-1 r3 (keys luna r2 B4 and opus key3 r2 B5 on pkg-r2 d50a6d2e, CHANGES_REQUESTED; fable r2 APPROVE with 3 hardenings). Defect class: the bytes git
#   lists are not the text the scan parses. A lenient UTF-8 decode turned an invalid byte into U+FFFD, in a record's text (B4) and in a record's path (B5), and a record was read by
#   that decoded path, so two paths that decode alike were both served the first one's text.
#   B4: a record is read BY ITS LISTED BLOB ID (`git cat-file blob <oid>`) as raw bytes. Those bytes must hash, as a git blob, to that oid (else `UNKNOWN pr=<n>
#       reason=bus-record-blob-mismatch`) and decode as STRICT UTF-8, a leading UTF-8 BOM dropped as the old read did (else `UNKNOWN pr=<n> reason=bus-record-not-utf8`). Never a
#       U+FFFD text, never NOASK. A listed entry that is not a blob (a submodule) is `UNKNOWN pr=<n> reason=bus-record-not-blob`; a failed read is `reason=bus-blob-read-failed <err>`.
#   B5: the ls-tree -z answer is read as raw bytes and each entry is decoded STRICTLY. An entry that is not well-formed UTF-8 is `UNKNOWN pr=- reason=bus-record-path-undecodable
#       path=<path>` (exit 20) and is never read, so every path the scan keys is the exact image of its bytes and no two listed records share a key. The cache holds each blob's
#       BYTES; a hit needs those bytes to hash to the listed blob id, and the text served is decoded exactly as a live read (so a BOM record is cached too).
#   Siblings: the commit-time reads (git log -- <path>) name the path as a :(literal) pathspec; every row field built from a bus path or a git error text is printable ASCII
#       (fable r2 hardening 1: a path holding a newline forged whole output lines).
#   H6: -BusReadDelayMs <ms> is a TEST SEAM, honoured only on a seam run (-FixtureDir, -GhDataDir, -PrStateFile, or a -GhExe other than gh): it sleeps before each record read, on
#       the run clock, so a test exhausts the bus share on any host. A live run (the hub's calls) ignores it.
#   H7: COS_SCAN_PARTIAL read= no longer counts a record the share left unread (bus_unread=<k> counts those; every r0-shaped partial line is unchanged), and stored: counts only a
#       record Save-BusCache writes (a fresh read it cannot cache, e.g. pr-7.MD, is ,not_stored:<n>, so a warm run no longer rewrites the file).
# COS-SCAN-BUS-PHASE-BUDGET-1 r4 (key luna r3 B1 on pkg-r3-2 e32cfac5, CHANGES_REQUESTED; opus key3 and fable r3 APPROVE). A bus record is a REGULAR FILE: its ls-tree entry has
#   mode 100644 or 100755 AND type blob. Any other entry on a record path (a 120000 symlink, whose blob holds the link target; a 160000 gitlink; any other mode) is never read,
#   cached or parsed: its PR's row is `UNKNOWN pr=<n> reason=non-regular-entry mode=<mode> type=<type>` (exit 20). This replaces r3's `bus-record-not-blob`, which caught the
#   gitlink but read a symlink's target bytes as a feedback record (a green target text gave NOASK with a clean exit). fable r3 hardening 3: the -BusReadDelayMs seam sleep is
#   clamped to the bus share left, so it can no longer outrun the share or the budget.
# Duty (owner ruling 2026-10-15 07:11:50Z): every Chief-of-Staff review ask is answered on the PR thread within 24 h, starting
# `ACK: <plan or ETA>` or `DISTINGUISH: <reason>`, before any merge or enqueue of that PR.
#
# Input : <FeedbackPath>/pr-<N>.md (Dot) and <FeedbackPath>/pr-<N>-<agent>.md (agent = lowercase letters, digits, hyphens) on the bus ref (read with `git ls-tree` and, r3, `git cat-file blob <listed oid>`; was `git show`: no checkout, no fetch, no write to the bus).
#         A header block of `key: value` lines (schema, project, repo, pr, head, reviewed_utc, event, verdict), then markdown.
# ASK   : verdict is not merge-when-ci-green, OR any text carries an ACK request: `ACK required` (bold or not), `ACK: <plan` /
#         `starting with ACK:`, or any line holding both ACK and DISTINGUISH (case-insensitive, whole words).
#         Known false-positive direction (deliberate): a line such as "no ACK required" counts as an ask; a spurious ACK is cheap, a missed ask is not.
#         MERGE-GATE-TIP-LEGS-1 r2: on a CLOSED / MERGED PR the verdict alone is NOT an ask and the loose 'ACK and DISTINGUISH on one line' rule does not apply; only an explicit ACK
#         request counts (HasAskText -ExplicitOnly), else the row is `NOASK pr=<N> verdict=<v> state=<CLOSED|MERGED>`. A header with no reviewed_utc takes the file's bus commit time
#         (git log -1 --format=%cI on the bus ref) as ask_utc and the UNANSWERED row ends with ` ask_src=bus-commit`; fixture seam: <N>.committed.txt.
# ANSWER: an issue comment on the PR created at or after reviewed_utc whose body starts (after whitespace) with `ACK:` or `DISTINGUISH:` (case-sensitive) AND is authored by the OWNER
#         account (-OwnerLogin, default layibabalola; the hub posts under it). MERGE-GATE-TIP-LEGS-1 r3 (MG-R2-05): an answer from any other account is ignored. CLOSED / MERGED PRs carrying an ask are scanned exactly like OPEN ones (MERGE-GATE-TIP-LEGS-1; they used to be
#         SKIP, which hid the post-merge asks on #448 #451 #454): their own row says UNANSWERED or ANSWERED, never SKIP.
# Output: one line per file on stdout and in OutFile (self-dating markdown):
#   SCAN bus_ref=<ref> bus_commit=<sha8> committed=<utc> at=<utc> files=<n>
#   UNANSWERED pr=<N> head=<sha8> ask_utc=<reviewed_utc> deadline=<+24h> verdict=<v> [state=<CLOSED|MERGED>]
#   ANSWERED pr=<N> by=<comment id> <utc> author=<login> kind=<ACK|DISTINGUISH> [state=<CLOSED|MERGED>]
#     (the trailing state= field is its own field and is written only when the PR is not OPEN; no state= means OPEN)
#   NOASK pr=<N> verdict=<v>
#   UNKNOWN pr=<N|-> reason=<why> [header_pr=<n>]     (r3: header_pr=<n> is written on EVERY UNKNOWN row whose header names a PR, parse failures included)
#   COS_OPEN_ASKS unanswered=<n> answered=<n> skipped=<n> unknown=<n>      (skipped is kept for format compatibility and is always 0 now)
# Rows of a pr-<N>-<agent>.md file carry ' agent=<agent> source=<file>' before ask_src (else at the end); rows from pr-<N>.md are unchanged.
# Exit : 0 = no UNANSWERED and no UNKNOWN; 10 = at least one UNANSWERED (and nothing UNKNOWN);
#        20 = anything UNKNOWN (bus ref missing, no feedback files, gh failure, unparsable header, unread edit history). UNKNOWN wins over 10 because a blind
#        scan must never read as a clean one; the UNANSWERED lines are still printed and the hub still answers each of them.
# -FixtureDir test seam: pr-*.md are read from the folder; PR comments come from <N>.comments.json (array; gh `pr view` or REST shape)
#   and PR state from <N>.state.txt (OPEN|CLOSED|MERGED) instead of gh. Only PRs that carry an ask need those two files.
# Every external call is bounded by a timeout and fails to UNKNOWN. ASCII only, PowerShell 7.
param(
    [string]$BusRoot,
    [string]$Ref,
    [string]$Repo,
    [string]$OwnerLogin,
    [string]$OutFile,
    [string]$FixtureDir = '',
    [string]$FeedbackPath,
    # COS-SCAN-LATEST-ASK-1 r1: repo names a bus header may carry for THIS repo (the repo's pre-transfer name, listed in the profile's repoAliases; GitHub redirects it, PR numbers are unchanged). Passing -RepoAlias REPLACES the list.
    [string[]]$RepoAlias,
    # test seam: a JSON array of { number, state } read instead of `gh pr list --state all` (the scan asks GitHub for every PR's state once)
    [string]$PrStateFile = '',
    # COS-SCAN-EDITED-COMMENT-ASK-1 (sol SG-10) test seam for the live path: <N>.view.json stands for `gh pr view --json state`,
    # <N>.api.json for `gh api repos/<repo>/issues/<N>/comments --paginate --slurp`; a file whose text is FAIL is a failed call.
    [string]$GhDataDir = '',
    [int]$GhTimeoutSec = 60,
    # sol gate key r16 SG-17 test seam: the gh executable the live path runs (a fake .cmd in the tests); default gh.
    [string]$GhExe = 'gh',
    [int]$GitTimeoutSec = 60,
    # COS-SCAN-REST-BUDGET-1: refuse a live scan (exit 20, reason=rate-limit) when the GraphQL budget left is below this; 0 = computed max(100, 2 x (3 x files + 1)).
    [int]$GraphqlFloor = 0,
    # COS-SCAN-REST-BUDGET-1: pages of 100 followed per GraphQL connection before it counts as truncated (UNKNOWN for that PR).
    [int]$MaxGqlPages = 20,
    # COS-SCAN-ASK-EDIT-HISTORY-1: edit-history reads per scan (one GraphQL call each); past the cap an edited ask stays dated by its edit (fail-closed; counted as edits_skipped). 0 = off.
    # r8 (adversary pass afee60b1 A1): a negative value is refused at binding (pwsh exits 1 before any row, which every reader treats as blind); r7 read it as 0 = off and dated whitespace-only edits.
    # r8b (adversary pass 12ac4bd3 A1): an [int] parameter converts BEFORE it validates, so -0.1 / -0.5 / 0.4 bound as 0 (= off) and 1.5 as 2. The value is now taken as written: a string of
    # 1 to 9 ASCII digits (pwsh -File passes strings) or an integer-typed number (int / long) in 0..[int]::MaxValue; anything else (a sign, a fraction, an exponent, hex, spaces) is refused at binding.
    [ValidateScript({ ($_ -is [string] -and $_ -cmatch '\A[0-9]{1,9}\z') -or (($_ -is [int] -or $_ -is [long]) -and $_ -ge 0 -and $_ -le [int]::MaxValue) })]
    #   was: $MaxEditHistoryCalls = 10   (last parameter; r2 adds the three below)
    $MaxEditHistoryCalls = 10,
    # COS-SCAN-REST-BUDGET-1 r2: the wall-clock budget of the WHOLE run, in seconds (default 180; the hub gives the process 240). Every gh / git call is bounded by what is left of it;
    # when it is spent the scan stops reading, prints the rows of every PR it finished, `UNKNOWN pr=- reason=scan-budget-exhausted ...`, ONE `COS_SCAN_PARTIAL read=<n> of=<m> budget_s=<b>`
    # line, and exits 20 (blind), never 0.
    [ValidateRange(1, 86400)]
    [int]$BudgetSec = 180,
    # COS-SCAN-REST-BUDGET-1 r2: the per-PR read cache (state, not output). '' = automatic: <board>\.claude-state\hub-autopilot\cos-scan-cache.json (two levels above this file's folder)
    # for a live run with the real gh (-GhExe gh, no -PrStateFile); OFF for every seam run (-FixtureDir, -GhDataDir, a fake -GhExe, -PrStateFile). 'off' = off. Any other value = that file.
    [string]$CacheFile = '',
    # COS-SCAN-REST-BUDGET-1 r2: a cached read of an OPEN PR is served for at most this many minutes, a CLOSED / MERGED one for 4 x this (bounds an edit GitHub does not show in updated_at). 0 = cache off.
    [ValidateRange(0, 100000)]
    [int]$CacheMaxAgeMin = 360,
    # COS-SCAN-BUS-PHASE-BUDGET-1 r1: the bus record read's share of -BudgetSec, in percent (1..100; 100 = the whole budget, as before r1).
    [ValidateRange(1, 100)]
    [int]$BusSharePct = 40,
    # COS-SCAN-BUS-PHASE-BUDGET-1 r1: the bus read cache (keyed on the bus commit, this script's sha256 and -FeedbackPath). '' = automatic (live run with the real gh only), 'off' = off.
    [string]$BusCacheFile = '',
    # COS-SCAN-BUS-PHASE-BUDGET-1 r3 (H6): TEST SEAM. Milliseconds slept before each bus record read, honoured only on a seam run (see the header note); a live run ignores it.
    [ValidateRange(0, 60000)]
    [int]$BusReadDelayMs = 0,
    # HUB-TOOLS-TRACKED-1: the profile that backs BusRoot, Ref, Repo, OwnerLogin, OutFile, FeedbackPath and RepoAlias when they are not passed.
    [string]$ProfilePath = (Join-Path $PSScriptRoot 'hub-profile.json'),
    # COS-READERS-ALL-ADVISORS-1 r2: the list of open asks kept between runs (state, not output; see CosAskList.ps1). '' = automatic: cos-open-ask-list.json beside the PR cache for a live run with the
    # real gh, OFF for every seam run. 'off' = off. Any other value = that file, on a seam run too.
    [string]$AskListFile = '',
    # r2: merged PRs older than the window read per run by the recovery pass. 0 = none. Not passed = 0 when the caller passes its own -BudgetSec (merge-enqueue's freshness scan).
    [ValidateRange(0, 5000)]
    [int]$RecoveryPerRun = 25,
    # r2: PRs with no bus record whose reviews are read per run; the others are printed as COS_SCAN_NOT_COVERED.
    [ValidateRange(0, 5000)]
    [int]$ReviewReadMax = 60,
    # r2: TEST SEAM, honoured only on a seam run: the clock of the 14-day window (ISO UTC).
    [string]$NowUtc = '',
    # r2: single-PR mode for Post-CosReply.ps1: print the open asks (comments and reviews) of this PR and stop. -ReplyFile: say which of them a reply with this text would close.
    [ValidateRange(0, [int]::MaxValue)]
    [int]$AsksOfPr = 0,
    [string]$ReplyFile = ''
)
# r8b (adversary pass 3c003dc2 A1): ValidateScript checks each ELEMENT of a collection, so @(0), @() and @(1,2) passed it; only ONE string or ONE int / long is taken. Anything else exits 1 before any row or call.
if (-not ($MaxEditHistoryCalls -is [string] -or $MaxEditHistoryCalls -is [int] -or $MaxEditHistoryCalls -is [long])) {
    [Console]::Error.WriteLine("cos-open-ask-scan: -MaxEditHistoryCalls must be ONE whole number 0..$([int]::MaxValue) (got $(if ($null -eq $MaxEditHistoryCalls) { 'null' } else { $MaxEditHistoryCalls.GetType().Name }))"); exit 1
}
$MaxEditHistoryCalls = [int]$MaxEditHistoryCalls   # r8b: validated above, so this conversion is exact
# HUB-TOOLS-TRACKED-1: resolve the profile-backed parameters. Bound vs unbound is decided by $PSBoundParameters, never by emptiness: a BOUND -OutFile '' stays '' (no file; merge-enqueue.ps1's call shape).
# The profile is loaded only when at least one of them is unbound. A profile that cannot be used is a blind scan: UNKNOWN pr=-, no file, exit 20.
$profileBacked = @('BusRoot', 'Ref', 'Repo', 'OwnerLogin', 'OutFile', 'FeedbackPath', 'RepoAlias')
if (@($profileBacked | Where-Object { -not $PSBoundParameters.ContainsKey($_) }).Count -gt 0) {
    $profileFail = ''
    try {
        Import-Module (Join-Path $PSScriptRoot 'HubProfile.psm1') -Force -ErrorAction Stop
        $hubProfile = Get-HubProfile -Path $ProfilePath
    } catch {
        $profileFail = if ($_.Exception.GetType().Name -eq 'HubProfileMissingKeyException') { "hub-profile-missing-key key=$($_.Exception.Key)" } else { "hub-profile-unreadable path=$ProfilePath" }
    }
    if ($profileFail) {
        Write-Output "UNKNOWN pr=- reason=$profileFail"
        Write-Output 'COS_OPEN_ASKS unanswered=0 answered=0 skipped=0 unknown=1'
        exit 20
    }
    if (-not $PSBoundParameters.ContainsKey('BusRoot')) { $BusRoot = [string]$hubProfile.busRoot }
    if (-not $PSBoundParameters.ContainsKey('Ref')) { $Ref = [string]$hubProfile.busRef }
    if (-not $PSBoundParameters.ContainsKey('Repo')) { $Repo = [string]$hubProfile.repoSlug }
    if (-not $PSBoundParameters.ContainsKey('OwnerLogin')) { $OwnerLogin = [string]$hubProfile.ownerLogin }
    if (-not $PSBoundParameters.ContainsKey('OutFile')) { $OutFile = Join-Path ([string]$hubProfile.boardRoot) ([string]$hubProfile.cosOpenAsksOutFile) }
    if (-not $PSBoundParameters.ContainsKey('FeedbackPath')) { $FeedbackPath = [string]$hubProfile.cosFeedbackPath }
    if (-not $PSBoundParameters.ContainsKey('RepoAlias')) { $RepoAlias = [string[]]@($hubProfile.repoAliases) }
}
$ErrorActionPreference = 'Continue'
$inv = [Globalization.CultureInfo]::InvariantCulture
# GH-PR-LIST-GRAPHQL-EMPTY-FAILCLOSED-1 r1: the shared empty-list guard (GhPrListGuard.ps1 beside this file). Missing or broken = the PR-state list fails closed when it is empty.
$cosGuardPath = Join-Path $PSScriptRoot 'GhPrListGuard.ps1'
if (Test-Path -LiteralPath $cosGuardPath) { try { . $cosGuardPath } catch { } }
# ---------------------------------------------------------------- COS-SCAN-REST-BUDGET-1 r2: the run's wall-clock budget
# Measured 2026-12-14 (lane run dir measure.md): a full live run took ~1082 s, 1334 GraphQL calls (3 per PR for 445 PRs, ~0.6-0.8 s each, ~95% of the time), because the GraphQL PR list
# answered [] and every bus PR was read live; the hub tick (35 min) saw NO output, since everything printed at the end. Now: ONE clock from the start; every call's timeout is capped by
# what is left (a call refused at 0 s left is never started; a timed-out call has its process tree killed by Exec); a reserve (the smaller of 5 s and a quarter of the budget) is kept for the final
# output and the cache write. Rows are streamed as each PR finishes (live runs; see Send-NewRows), so even a run killed from outside leaves every finished PR's rows on stdout.
$script:runClock = [Diagnostics.Stopwatch]::StartNew()
$script:budgetReserveSec = [Math]::Min(5.0, [double]$BudgetSec * 0.25)
$script:partial = $false   # set once the budget is spent: no further PR is read
function Get-BudgetLeftSec { return ([double]$BudgetSec - $script:budgetReserveSec - $script:runClock.Elapsed.TotalSeconds) }
function Test-BudgetSpent { return ((Get-BudgetLeftSec) -le 0) }
# The timeout one call may use: its own limit, or the seconds left of the budget rounded UP when fewer (0 = Exec refuses it before the child starts). Rounded up on purpose: a call the
# budget cuts short ends AT or after the budget point, so the caller sees a spent budget and stops (a partial run, no row for that PR) instead of printing a gh-failed TIMEOUT row with a
# fraction of a second still on the clock. The overrun is under 1 s, inside the reserve.
function Get-CallTimeoutSec([int]$Want) { $left = [Math]::Ceiling((Get-BudgetLeftSec)); if ($left -lt $Want) { return [int][Math]::Max(0, $left) }; return $Want }
# COS-SCAN-BUS-PHASE-BUDGET-1 r1: the bus record read's share, on the same run clock. A `git show` of a record is capped by what is left of the share as well as of the budget (rounded up,
# as above, so a call the share cuts short ends at or after the share point and the caller sees the share spent); a record not read before the share is spent is typed UNKNOWN.
# COS-SCAN-BUS-PHASE-BUDGET-1 r2 (H5, key opus r1 H2): the 40 % default is the hub tick's (A0 runs the scan with no -BudgetSec). A caller that passes its own -BudgetSec (merge-enqueue's
# final freshness scan, -BudgetSec 840) keeps the whole budget for the bus read, as r0 did, unless it also passes -BusSharePct.
if (-not $PSBoundParameters.ContainsKey('BusSharePct') -and $PSBoundParameters.ContainsKey('BudgetSec')) { $BusSharePct = 100 }
$script:busShareSec = [double]$BudgetSec * [double]$BusSharePct / 100.0
$script:busShareUnread = 0
function Test-BusShareSpent { return (($script:busShareSec - $script:runClock.Elapsed.TotalSeconds) -le 0) }
function Get-BusShowTimeoutSec { $t = Get-CallTimeoutSec $GitTimeoutSec; $s = [Math]::Ceiling($script:busShareSec - $script:runClock.Elapsed.TotalSeconds); if ($s -lt $t) { return [int][Math]::Max(0, $s) }; return $t }

#   was: function Exec([string]$Exe, [string[]]$ExeArgs, [int]$TimeoutSec) {
# COS-SCAN-ASK-EDIT-HISTORY-2 r2 (adversary pass a40ab9b5 A11, introduced major): -OutEncoding decodes stdout (default: UTF-8 that replaces an invalid byte with U+FFFD, as before). An edit-history
# call passes a THROWING UTF-8 decoder, so an invalid byte on gh stdout is a failed call (EXEC_ERROR, the breaker trips), never a U+FFFD that compares equal to a real one.
#   was (r2): function Exec([string]$Exe, [string[]]$ExeArgs, [int]$TimeoutSec, [Text.Encoding]$OutEncoding = $null, [switch]$RawUtf8) {
# COS-SCAN-BUS-PHASE-BUDGET-1 r3 (B4 / B5): -RawBytes returns stdout as the BYTES read from the pipe (property bytes; out = ''), with no decoder of any kind; the caller checks them.
function Exec([string]$Exe, [string[]]$ExeArgs, [int]$TimeoutSec, [Text.Encoding]$OutEncoding = $null, [switch]$RawUtf8, [switch]$RawBytes) {
    try {
        $psi = [Diagnostics.ProcessStartInfo]::new($Exe)
        foreach ($a in $ExeArgs) { $psi.ArgumentList.Add($a) }
        $psi.RedirectStandardOutput = $true; $psi.RedirectStandardError = $true; $psi.UseShellExecute = $false
        #   was: $psi.StandardOutputEncoding = [Text.Encoding]::UTF8; $psi.StandardErrorEncoding = [Text.Encoding]::UTF8
        $psi.StandardOutputEncoding = $(if ($null -ne $OutEncoding) { $OutEncoding } else { [Text.Encoding]::UTF8 }); $psi.StandardErrorEncoding = [Text.Encoding]::UTF8
        # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1 (adversary pass 2c363d1d A4, introduced major): the ONE stopwatch starts BEFORE the child does (it started after Process.Start and the pipe setup, so a
        # thread descheduled there let a late answer pass every wait), and the deadline is checked again after the answer is decoded (below).
        # r1 fix 1 (adversary pass 17ba8fb6 A7, introduced major): every wait is bound to ONE ABSOLUTE deadline, a CancellationTokenSource timer armed here, before the child starts (was: each wait got a
        # milliseconds-left snapshot, so a thread descheduled between the snapshot and the wait started a fresh wait after the deadline). A wait begun after the timer fired returns at once.
        #   was (r1 fix 1 .. r2 fix 2): the timer was armed FIRST (for the full -TimeoutSec) and the stopwatch started a moment AFTER it, on the next lines.
        # r3 (key sol r2 B2, blocker): two clocks with two origins. With the stopwatch started after the timer, a thread descheduled between the two made the stopwatch read less than the time
        # since the timer was armed; a timer callback delivered late (thread-pool delay) then left $cts not yet cancelled, and a late check could pass an answer decoded after the deadline
        # (ok=$true, ANSWERED). Now the stopwatch starts FIRST and the timer is armed AFTER it for what is left of the same budget, so the stopwatch is the clock that started earliest: it
        # always reads at least the time since the timer was armed, and every late check below refuses an answer once IT says the deadline passed, whether or not the timer callback has run.
        $deadline = [Diagnostics.Stopwatch]::StartNew()
        $cts = [Threading.CancellationTokenSource]::new([int][Math]::Max(0, [Math]::Min([long]$TimeoutSec * 1000 - $deadline.ElapsedMilliseconds, [long][int]::MaxValue - 1)))
        #   was (r3 head 5d709d03): $waitOn = { param($t) try { $t.Wait($cts.Token); return $true } catch { return $false } }
        # r3 fix 1 (adversary pass 5d709d03 A3, introduced major): the timer's budget is computed and THEN the timer is constructed, so a thread descheduled between the two armed it late
        # (budget 1000 ms sampled at t=0, armed at t=800, firing at t=1800) and a wait on $cts alone could block past the stopwatch deadline. Each wait now re-reads the stopwatch at least
        # every 100 ms and gives up once IT says the deadline passed (or the timer fired, whichever is first), so no wait outlives the one deadline by more than one 100 ms slice.
        $waitOn = { param($t) try { while (-not $t.IsCompleted) { $left = [long]$TimeoutSec * 1000 - $deadline.ElapsedMilliseconds; if ($left -le 0 -or $cts.IsCancellationRequested) { return $false }; [void]$t.Wait([int][Math]::Min(100, $left)) }; $t.Wait(); return $true } catch { return $false } }   # $false = the deadline passed (or the task faulted / was cancelled): a failed call
        # r2 fix 2 (adversary pass 2a6f3782 A2, introduced major): the timer ($cts, armed first) is the earlier clock, so every late check below asks it too ($cts.IsCancellationRequested -or
        # the stopwatch): an answer completed or decoded after the timer fired is refused even when the stopwatch, started a moment later, still reads under the deadline.
        # (r3: that order is reversed above; the stopwatch now starts first, so it alone already refuses every late answer, and each check still asks both clocks.)
        # r2 fix 1 (adversary pass 4defc525 A2, introduced major): no child is started once the one deadline is spent: a timeout below 1 s (-GhTimeoutSec 0 / -GitTimeoutSec 0, or a negative
        # value) or a timer that already fired fails the call here, before Process.Start (was: the child was launched unconditionally and the first deadline check came after it).
        if ([long]$TimeoutSec -lt 1 -or $cts.IsCancellationRequested -or $deadline.ElapsedMilliseconds -ge [long]$TimeoutSec * 1000) { return [pscustomobject]@{ ok = $false; out = ''; err = "TIMEOUT ${TimeoutSec}s (the deadline passed before the child started)"; started = $false } }
        $p = [Diagnostics.Process]::Start($psi)
        #   was: $out = $p.StandardOutput.ReadToEndAsync(); $err = $p.StandardError.ReadToEndAsync()
        # r2 fix 1 (adversary pass e7c12180 A1, introduced blocker): -OutEncoding alone was not strict: the StreamReader's byte-order-mark detection REPLACES the given decoder (a UTF-8 BOM
        # switched back to the lenient UTF-8, so BOM + FF decoded to U+FFFD; a UTF-16 BOM switched to UTF-16). With -RawUtf8 the stdout BYTES are copied from the pipe (no StreamReader)
        # and decoded by ConvertFrom-Utf8Strict; bytes that are not well-formed UTF-8 make the call fail (err stdout-not-strict-utf8), so the edit-history read trips the breaker.
        $ms = $null
        if ($RawUtf8 -or $RawBytes) { $ms = [IO.MemoryStream]::new(); $out = $p.StandardOutput.BaseStream.CopyToAsync($ms) } else { $out = $p.StandardOutput.ReadToEndAsync() }   # r3: -RawBytes reads the bytes too
        $err = $p.StandardError.ReadToEndAsync()
        # COS-SCAN-ASK-EDIT-HISTORY-2 r3 (adversary pass e4b4624d A4, introduced major): ONE deadline for the whole call. The exit wait and both post-exit pipe waits share the -TimeoutSec
        # budget (r2 gave each post-exit wait a fresh -TimeoutSec, so one call could take 3x it and a late history was still trusted).
        #   was (r4): $deadline = [Diagnostics.Stopwatch]::StartNew()   (here, after Process.Start: A4; it now starts above)
        $msLeft ={ return [int][Math]::Max(0, [long]$TimeoutSec * 1000 - $deadline.ElapsedMilliseconds) }
        #   was (r4 e2278511): if (-not $p.WaitForExit($TimeoutSec * 1000)) {   r4 fix 1 (adversary e90e2e80 A5): the exit wait spends the same one deadline
        #   was (r4..r1 17ba8fb6): if (-not $p.WaitForExit((& $msLeft))) {
        if (-not (& $waitOn $p.WaitForExitAsync($cts.Token))) {   # r1 fix 1 (A7): the absolute deadline
            try { $p.Kill($true) } catch {}
            return [pscustomobject]@{ ok = $false; out = ''; err = "TIMEOUT ${TimeoutSec}s" }
        }
        $p.WaitForExit()
        # r2 fix 2 (adversary pass 28253086 A5, introduced major): a descendant that inherited the stdout / stderr pipe can keep it open after the child exits; the reads are bounded by the same
        # timeout (was: an unbounded $out.Wait() / .Result), so a hung history call fails (TIMEOUT, the breaker trips) instead of waiting for the descendant.
        #   was (r2): if (-not $out.Wait($TimeoutSec * 1000) -or -not $err.Wait($TimeoutSec * 1000)) { return ... }
        #   was (r3): if (-not $out.Wait((& $msLeft)) -or -not $err.Wait((& $msLeft))) { return [pscustomobject]@{ ok = $false; out = ''; err = "TIMEOUT ${TimeoutSec}s (output pipe still open after exit)" } }
        # COS-SCAN-ASK-EDIT-HISTORY-2 r4 (key opus r3 O1, hardening): this timeout kills the process tree too, as the exit-wait timeout does, so the descendant that holds the pipe
        # does not outlive the call (suite row x4).
        #   was (r4..r1 17ba8fb6): if (-not $out.Wait((& $msLeft)) -or -not $err.Wait((& $msLeft))) { ... }
        if (-not (& $waitOn $out) -or -not (& $waitOn $err)) { try { $p.Kill($true) } catch {}; return [pscustomobject]@{ ok = $false; out = ''; err = "TIMEOUT ${TimeoutSec}s (output pipe still open after exit)" } }
        # r4 fix 1 (adversary e90e2e80 A5, introduced major): a Wait(0) on an already-completed task returns true, so an answer that completed while this thread was not running could pass
        # after the deadline. Whatever the waits returned, an answer is used only when the whole call ended inside the one deadline.
        # (adversary e90e2e80 A4, DISTINGUISHED: Kill($true) reaches live parent links only; a grandchild whose parent already exited survives it. The verdict is TIMEOUT either way (the breaker
        # trips); a Job Object kill is successor COS-SCAN-EXEC-JOB-OBJECT-KILL-1.)
        if ($cts.IsCancellationRequested -or $deadline.ElapsedMilliseconds -ge [long]$TimeoutSec * 1000) { try { $p.Kill($true) } catch {}; return [pscustomobject]@{ ok = $false; out = ''; err = "TIMEOUT ${TimeoutSec}s (the answer completed after the deadline)" } }
        # r3 (B4 / B5): -RawBytes shares this branch and its ONE late deadline check (Test-CosOpenAskScan w11 / w13 pin three late checks in Exec): the bytes as read, no decoder.
        #   was (r2): if ($RawUtf8) { $out.Wait(); $txt = ConvertFrom-Utf8Strict $ms.ToArray(); ...
        if ($RawUtf8 -or $RawBytes) {
            $out.Wait()
            $raw = $ms.ToArray(); $txt = $(if ($RawBytes) { '' } else { ConvertFrom-Utf8Strict $raw })
            if ($null -eq $txt) { return [pscustomobject]@{ ok = $false; out = ''; err = 'stdout-not-strict-utf8' } }
            #   was (r4): return [pscustomobject]@{ ok = ($p.ExitCode -eq 0); out = $txt; err = $err.Result }
            $etx = $err.Result
            if ($cts.IsCancellationRequested -or $deadline.ElapsedMilliseconds -ge [long]$TimeoutSec * 1000) { return [pscustomobject]@{ ok = $false; out = ''; err = "TIMEOUT ${TimeoutSec}s (the answer was decoded after the deadline)" } }   # A4
            if ($RawBytes) { return [pscustomobject]@{ ok = ($p.ExitCode -eq 0); out = ''; bytes = $raw; err = $etx } }   # r3: the bytes, after the same late check
            return [pscustomobject]@{ ok = ($p.ExitCode -eq 0); out = $txt; err = $etx }
        }
        #   was (r4): return [pscustomobject]@{ ok = ($p.ExitCode -eq 0); out = $out.Result; err = $err.Result }
        $otx = $out.Result; $etx = $err.Result
        if ($cts.IsCancellationRequested -or $deadline.ElapsedMilliseconds -ge [long]$TimeoutSec * 1000) { return [pscustomobject]@{ ok = $false; out = ''; err = "TIMEOUT ${TimeoutSec}s (the answer was decoded after the deadline)" } }   # A4 (the same check on the text path)
        return [pscustomobject]@{ ok = ($p.ExitCode -eq 0); out = $otx; err = $etx }
    } catch { return [pscustomobject]@{ ok = $false; out = ''; err = "EXEC_ERROR $($_.Exception.Message)" } }
}
#   was: function BusGit([string[]]$GitArgs) { Exec 'git' (@('-C', $BusRoot) + $GitArgs) $GitTimeoutSec }
function BusGit([string[]]$GitArgs) { Exec 'git' (@('-C', $BusRoot) + $GitArgs) (Get-CallTimeoutSec $GitTimeoutSec) }   # COS-SCAN-REST-BUDGET-1 r2: bounded by the run budget too
# COS-SCAN-BUS-PHASE-BUDGET-1 r1: a bus record read, bounded by the bus share too (see Get-BusShowTimeoutSec). $script:busGitShows counts the `git show` processes started (R2 counts them).
$script:busGitShows = 0
#   was (r1 / r2): function BusGitShow([string]$Spec) { $r = Exec 'git' @('-C', $BusRoot, 'show', $Spec) (Get-BusShowTimeoutSec); <count>; return $r }
#   (a record was read by its DECODED path, through the lenient decoder: keys luna r2 B4, opus r2 B5)
# r3 (B4 / B5): a record is read by its listed blob id as raw bytes; ConvertFrom-BusBlob checks and decodes them. $script:busGitShows counts the reads started (name kept).
# H6: on a seam run only, -BusReadDelayMs sleeps before each read; the sleep is spent on the run clock, so the share and the budget bound it like a slow read.
$script:busReadDelayMs = $(if ($BusReadDelayMs -gt 0 -and ($FixtureDir -or $GhDataDir -or $PrStateFile -or $GhExe -cne 'gh')) { $BusReadDelayMs } else { 0 })
function BusCatBlob([string]$Oid) {
    #   was (r3): if ($script:busReadDelayMs -gt 0) { Start-Sleep -Milliseconds $script:busReadDelayMs }   (not bounded: -BusReadDelayMs 60000 -BudgetSec 30 slept 60 s; fable r3 H3)
    if ($script:busReadDelayMs -gt 0) { Start-Sleep -Milliseconds ([int][Math]::Max(0, [Math]::Min([double]$script:busReadDelayMs, ($script:busShareSec - $script:runClock.Elapsed.TotalSeconds) * 1000))) }   # r4: never past the share
    $r = Exec 'git' @('-C', $BusRoot, 'cat-file', 'blob', $Oid) (Get-BusShowTimeoutSec) -RawBytes
    if (-not ($r.PSObject.Properties['started'] -and -not $r.started)) { $script:busGitShows++ }; return $r
}
# r3 (B5): a bus git read whose answer is kept as bytes (the ls-tree -z listing), bounded as BusGit.
function BusGitBytes([string[]]$GitArgs) { Exec 'git' (@('-C', $BusRoot) + $GitArgs) (Get-CallTimeoutSec $GitTimeoutSec) -RawBytes }
# r3 (fable r2 hardening 1 and its siblings): a bus path as ONE printable-ASCII token, a git error text as ONE printable-ASCII line (a newline can never start a forged row).
function Format-BusTok([string]$S) { return (([string]$S) -replace '[^\x21-\x7E]', '_') }
function Format-BusErr([string]$S) { return ((([string]$S).Trim() -replace '\s+', ' ') -replace '[^\x20-\x7E]', '_') }

# ---------------------------------------------------------------- COS-SCAN-REST-BUDGET-1: GitHub reads (GraphQL only) and their cost
# Every gh call the scan makes goes through GhCall, which counts it by kind. The scan makes NO REST core call (`gh api rate_limit` is free and counted on its own).
#   was: $script:apiCalls = [ordered]@{ rate_limit = 0; list = 0; comments = 0; reviews = 0; threads = 0; pages = 0; edits = 0 }
$script:apiCalls = [ordered]@{ rate_limit = 0; list = 0; comments = 0; reviews = 0; threads = 0; pages = 0; edits = 0; rest_list = 0 }   # edits: COS-SCAN-ASK-EDIT-HISTORY-1; rest_list: COS-SCAN-REST-BUDGET-1 r2 (the cache key listing, REST core, cache on only)
$script:budget = @{ attempted = $false; read = $false; restRem = $null; restLim = $null; gqlRem = $null; gqlLim = $null; floor = 0; rowAdded = $false }
function GhCall([string]$Kind, [string[]]$GhArgs) {
    $script:apiCalls[$Kind] = 1 + [int]$script:apiCalls[$Kind]
    #   was: return (Exec $GhExe $GhArgs $GhTimeoutSec)
    $outEnc = if ($Kind -ceq 'edits') { [Text.UTF8Encoding]::new($false, $true) } else { $null }   # r2 (A11): an edit-history answer must be valid UTF-8 byte for byte
    #   was (r2 pkg-r2): return (Exec $GhExe $GhArgs $GhTimeoutSec $outEnc)   (the StreamReader's BOM detection overrode $outEnc: adversary e7c12180 A1)
    #   was (r2 fix 1 .. COS-SCAN-GQL-RESPONSE-SCHEMA-1 r2 4defc525): return (Exec $GhExe $GhArgs $GhTimeoutSec $outEnc -RawUtf8:($Kind -ceq 'edits'))   (only an edit-history answer was strict)
    # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r2 fix 1 (adversary pass 4defc525 A1, introduced major): EVERY gh answer is read as raw bytes and decoded as STRICT UTF-8 before the strict schema sees it
    # (was: a comments / reviews / threads answer went through the lenient StreamReader, so a byte FF became U+FFFD, "ACK REQUIRE<FF>" became a valid string that names no ask, and the
    # strict schema passed it). A byte sequence that is not well-formed UTF-8 fails the call (stdout-not-strict-utf8): UNKNOWN for that PR, never ANSWERED.
    #   was (r2 fix 1 2a6f3782): return (Exec $GhExe $GhArgs $GhTimeoutSec $outEnc -RawUtf8)   (every kind strict, the counter raised before the launch)
    # r2 fix 2 (adversary pass 2a6f3782 A1, introduced major): strict UTF-8 applies to the ANSWER kinds the strict schema reads (comments, reviews, threads, pages, edits). The rate_limit and
    # PR-list answers keep the base decoding: a stray byte in them must not turn a readable below-floor budget into "unreadable, go on" (the base refused that scan, exit 20).
    # r2 fix 2 (adversary pass 2a6f3782 A3, introduced major): a call Exec refused before Process.Start (started = $false) is not counted, so the SCAN header reports the calls actually made.
    $strictKind = ($Kind -cne 'rate_limit' -and $Kind -cne 'list')
    #   was: $res = Exec $GhExe $GhArgs $GhTimeoutSec $outEnc -RawUtf8:$strictKind
    $res = Exec $GhExe $GhArgs (Get-CallTimeoutSec $GhTimeoutSec) $outEnc -RawUtf8:$strictKind   # COS-SCAN-REST-BUDGET-1 r2: never past the run budget (Exec kills the timed-out process tree)
    if ($res.PSObject.Properties['started'] -and -not $res.started) { $script:apiCalls[$Kind] = [int]$script:apiCalls[$Kind] - 1 }
    return $res
}
# One live read per PR is three connections; the floor is twice that per PR that needs a live read plus the PR-state list, and never below 100 (see the header note).
# $LiveCount is NOT the number of bus files (the live bus holds ~185 files, ~25 of them open PRs): it is set once the PR-state list is known (0 before that, so the floor is 100 when the list itself is fetched).
function Get-GraphqlFloor([int]$LiveCount) {
    if ($GraphqlFloor -gt 0) { return $GraphqlFloor }
    return [Math]::Max(100, 2 * (3 * $LiveCount + 1))
}
# $true = a live read may run. $false = the budget is read and below the floor: the scan-level row is written ONCE and the caller writes its own per-PR rate-limit row without calling gh.
function Test-LiveBudget {
    if (-not $script:budget.read) { return $true }   # unreadable budget: go on, every per-PR failure still fails closed
    if ($script:budget.gqlRem -ge $script:budget.floor) { return $true }
    if (-not $script:budget.rowAdded) {
        $script:budget.rowAdded = $true
        $script:out.Add("UNKNOWN pr=- reason=rate-limit graphql_remaining=$($script:budget.gqlRem) floor=$($script:budget.floor) rest_core_remaining=$($script:budget.restRem)"); $script:counts.unknown++
    }
    return $false
}
#   was: $script:GqlQComments = 'query($o:String!,$r:String!,$n:Int!,$c:String){repository(owner:$o,name:$r){pullRequest(number:$n){state comments(first:100,after:$c){pageInfo{hasNextPage endCursor} nodes{databaseId author{login} createdAt lastEditedAt body}}}}}'
# COS-SCAN-ASK-EDIT-HISTORY-1: `id` (the comment's node id) is selected too, so an edit-history read needs no lookup call.
#   was (ASK-EDIT-HISTORY-1): $script:GqlQComments = 'query($o:String!,$r:String!,$n:Int!,$c:String){repository(owner:$o,name:$r){pullRequest(number:$n){state comments(first:100,after:$c){pageInfo{hasNextPage endCursor} nodes{id databaseId author{login} createdAt lastEditedAt body}}}}}'
# COS-SCAN-CACHE-NEVER-STORES-1 r2: GitHub GraphQL PullRequest.comments answers totalCount 0 / no nodes for every PR (measured 2026-12-14 and 2026-12-15 12:5xZ / 13:18Z: #467, #698,
# #1073, #1102) while the SAME query's timelineItems(itemTypes:[ISSUE_COMMENT]) and REST issues/<N>/comments hold the comments (#1102: 4 = 4 ids; #698: 100 + 2 paged = REST 102). Every
# live read was therefore empty, Test-LiveReadTrust refused it (graphql-cited-missing / graphql-comments-empty), nothing was ever cached and A0 stayed blind. The issue comments are now
# read from timelineItems filtered to ISSUE_COMMENT: the SAME node fields, the SAME first:100 / after:$c paging. The trust rule is unchanged, so if this connection also goes empty the read
# fails closed again (UNKNOWN), never NOASK. A node that is not an IssueComment would arrive as {} and fail the strict schema (node-field-missing), never as a row.
$script:GqlQComments = 'query($o:String!,$r:String!,$n:Int!,$c:String){repository(owner:$o,name:$r){pullRequest(number:$n){state timelineItems(first:100,after:$c,itemTypes:[ISSUE_COMMENT]){pageInfo{hasNextPage endCursor} nodes{... on IssueComment{id databaseId author{login} createdAt lastEditedAt body}}}}}}'
# COS-SCAN-ASK-EDIT-HISTORY-1: one bounded read of one issue comment's edit history (first:20; a longer history is truncated = fail-closed).
#   was: $script:GqlQEdits = 'query($id:ID!){node(id:$id){... on IssueComment{databaseId createdAt lastEditedAt body userContentEdits(first:20){totalCount pageInfo{hasNextPage} nodes{editedAt deletedAt diff}}}}}'
# COS-SCAN-ASK-EDIT-HISTORY-2 r2 (adversary pass a40ab9b5 A6): `id` is selected too, so a comment whose databaseId is null is bound to its history by the node id.
$script:GqlQEdits = 'query($id:ID!){node(id:$id){... on IssueComment{id databaseId createdAt lastEditedAt body userContentEdits(first:20){totalCount pageInfo{hasNextPage} nodes{editedAt deletedAt diff}}}}}'
$script:GqlQReviews = 'query($o:String!,$r:String!,$n:Int!,$c:String){repository(owner:$o,name:$r){pullRequest(number:$n){reviews(first:100,after:$c){pageInfo{hasNextPage endCursor} nodes{databaseId author{login} state submittedAt lastEditedAt body}}}}}'
$script:GqlQThreads = 'query($o:String!,$r:String!,$n:Int!,$c:String){repository(owner:$o,name:$r){pullRequest(number:$n){reviewThreads(first:100,after:$c){pageInfo{hasNextPage endCursor} nodes{id comments(first:100){pageInfo{hasNextPage endCursor} nodes{databaseId author{login} createdAt lastEditedAt body}}}}}}}'
$script:GqlQThreadNode = 'query($id:ID!,$c:String){node(id:$id){... on PullRequestReviewThread{comments(first:100,after:$c){pageInfo{hasNextPage endCursor} nodes{databaseId author{login} createdAt lastEditedAt body}}}}}}'
# One GraphQL call. Returns @{ ok; err; data }. A non-zero exit (empty stderr included), unparsable JSON, an `errors` array or a missing `data` is not ok.
function Invoke-Gql([string]$Kind, [string]$Query, [hashtable]$Vars) {
    $a = @('api', 'graphql', '-f', "query=$Query")
    foreach ($k in $Vars.Keys) { if ($Vars[$k] -is [int]) { $a += @('-F', "$k=$($Vars[$k])") } else { $a += @('-f', "$k=$($Vars[$k])") } }
    # COS-READERS-ALL-ADVISORS-1 r2: a first page that a many-PR call already brought (Read-ThreadsAhead) is used once instead of a call; every check below reads it like a call's answer
    $ahead = ''; if (-not $Vars.ContainsKey('c') -and $Vars.ContainsKey('n')) { $ahead = if ($Query -ceq $script:GqlQComments) { "comments $($Vars['n'])" } elseif ($Query -ceq $script:GqlQRevBoth) { "revboth $($Vars['n'])" } else { '' } }
    if ($ahead -and $null -ne $script:gqlAhead -and $script:gqlAhead.ContainsKey($ahead)) { $r = [pscustomobject]@{ ok = $true; out = $script:gqlAhead[$ahead]; err = '' }; $script:gqlAhead.Remove($ahead) }
    else { $r = GhCall $Kind $a }
    if (-not $r.ok) {
        $e = (([string]$r.err).Trim() -replace '\s+', ' ')
        if (-not $e) { $e = 'no-diagnostic (non-zero exit, empty stderr)' }
        return @{ ok = $false; err = $e; raw = [string]$r.out }   # r8: raw = what gh printed on stdout (an errors answer may come with a non-zero exit); read only by Test-GqlNodeNotFound
    }
    if ($Kind -ceq 'edits') { return @{ ok = $true; raw = [string]$r.out } }   # r8b (adversary 12ac4bd3 A2): an edit-history answer is parsed only by ConvertFrom-GqlEditAnswer, strictly
    # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1 (adversary pass 2c363d1d A1 / A3, introduced blockers): EVERY connection answer passes the ONE strict schema of its query BEFORE any field is read (was:
    # ConvertFrom-Json unwrapped a root array, read errors [null] as no errors, found "Comments" by a case-insensitive lookup, and took any review state). The schema is chosen by the exact
    # query text, so a page of a connection is checked like its first page. A fault fails the read (UNKNOWN for that PR); a hasNextPage fault is a truncation, as in the walker.
    $gqlSchema = if ($Query -ceq $script:GqlQComments) { 'comments' } elseif ($Query -ceq $script:GqlQReviews) { 'reviews' } elseif ($Query -ceq $script:GqlQThreads) { 'threads' } elseif ($Query -ceq $script:GqlQThreadNode) { 'threadnode' } elseif ($Query -ceq $script:GqlQRevBoth) { 'revboth' } else { '' }
    if (-not $gqlSchema) { return @{ ok = $false; err = 'graphql-schema-unknown-query' } }
    $why = ''
    if (-not (Test-StrictGqlJson ([string]$r.out) $gqlSchema ([ref]$why))) {
        if (-not $why) { return @{ ok = $false; err = 'graphql-json-not-strict' } }
        return @{ ok = $false; err = $why; trunc = ($why -clike 'pageInfo.hasNextPage *') }
    }
    $j = $null
    try { $j = ConvertFrom-Json -InputObject $r.out -DateKind String } catch { return @{ ok = $false; err = 'graphql-json-unparsable' } }
    if ($null -eq $j) { return @{ ok = $false; err = 'graphql-json-unparsable' } }
    #   was: if ($j.PSObject.Properties['errors'] -and $j.errors) { return @{ ok = $false; err = ('graphql-errors ' + (($j.errors | ForEach-Object { [string]$_.message }) -join '; ')); raw = [string]$r.out } }
    # r1 fix 1 (adversary pass 17ba8fb6 A2 sibling): an error message is answer text; a control or line-separator character in it is a space, so it cannot split the UNKNOWN row it is printed in
    if ($j.PSObject.Properties['errors'] -and $j.errors) { return @{ ok = $false; err = ('graphql-errors ' + ([regex]::Replace((($j.errors | ForEach-Object { [string]$_.message }) -join '; '), ('[\p{C}' + [char]0x2028 + [char]0x2029 + ']'), ' '))); raw = [string]$r.out } }
    if ($null -eq $j.data) { return @{ ok = $false; err = 'graphql-no-data' } }
    # COS-SCAN-ASK-EDIT-HISTORY-2 r4 fix 1 (adversary pass e90e2e80 A1, introduced blocker): ConvertFrom-Json keeps the LAST of two equal names ("lastEditedAt":"<t>","lastEditedAt":null read as
    # unedited; "hasNextPage":true,"hasNextPage":false as a final page). A connection answer must pass the same STRICT check as an edit-history answer (no duplicate or case-variant name,
    # no comment, no trailing comma); else the read fails (UNKNOWN for that PR).
    if (-not (Test-StrictGqlJson ([string]$r.out))) { return @{ ok = $false; err = 'graphql-json-not-strict' } }
    return @{ ok = $true; data = $j.data }
}
# Follows a connection from its first page: while hasNextPage the next page is read with the endCursor. hasNextPage with no cursor, a cursor that does not advance, or more than -MaxGqlPages pages is truncated (ok = $false, trunc = $true).
# $Pick maps a response's data to the connection. Returns @{ ok; trunc; err; nodes }.
# COS-SCAN-ASK-EDIT-HISTORY-2 r4 (key sol r3 S1 + S2, blockers; one defect class: a field the query selects that is missing or of the wrong JSON type was coerced to a permissive
# default): pageInfo must carry a JSON boolean hasNextPage (was: [bool] of it, so an omitted / null / 0 hasNextPage read as the final page and the next page, which can hold a newer
# ask, was never read: ANSWERED, exit 0), else the connection is truncated (UNKNOWN for that PR). -Fields names the node fields the query selects; a node that is not an object, lacks
# one of them, or carries a time field (createdAt / submittedAt / lastEditedAt) that is neither null nor a non-empty string fails the read (was: an omitted lastEditedAt read as
# "never edited", so an ask edited after the ACK was answered by it; an omitted body / author hid the ask). A comment's `id` is not required: without it the edit history cannot be
# read, which is already UNKNOWN why=no-node-id when the verdict hangs on it.
$script:GqlFieldsComment = @('databaseId', 'author', 'createdAt', 'lastEditedAt', 'body')
$script:GqlFieldsReview = @('databaseId', 'author', 'state', 'submittedAt', 'lastEditedAt', 'body')
$script:GqlFieldsThread = @('id', 'comments')
$script:GqlTimeFields = @('createdAt', 'submittedAt', 'lastEditedAt')
#   was (r3): function Walk-GqlConn($Conn, [string]$Query, [hashtable]$Vars, [scriptblock]$Pick) {
function Walk-GqlConn($Conn, [string]$Query, [hashtable]$Vars, [scriptblock]$Pick, [string[]]$Fields = @()) {
    $nodes = [Collections.Generic.List[object]]::new(); $seen = @{}; $pages = 0
    while ($true) {
        if ($null -eq $Conn -or $null -eq $Conn.pageInfo -or $null -eq $Conn.nodes) { return @{ ok = $false; trunc = $false; err = 'connection-missing' } }
        # r4 fix 1 (adversary e90e2e80 A2): nodes must be a JSON array and pageInfo an object (a singleton nodes object was read as a one-node page)
        if ($Fields.Count -gt 0 -and ($Conn.nodes -isnot [array] -or $Conn.pageInfo -isnot [System.Management.Automation.PSCustomObject])) { return @{ ok = $false; trunc = $false; err = 'connection-shape' } }
        foreach ($nd in @($Conn.nodes)) {
            if ($null -eq $nd) { return @{ ok = $false; trunc = $false; err = 'null-node' } }
            if ($Fields.Count -gt 0) {
                if ($nd -isnot [System.Management.Automation.PSCustomObject]) { return @{ ok = $false; trunc = $false; err = 'node-not-an-object' } }
                # r4 fix 1 (adversary e90e2e80 A1 / A2 / A3, introduced blockers): each field by its EXACT name (PSObject lookup ignores case: "LastEditedAt":null read as lastEditedAt) and of its
                # JSON type: author null or an object with a non-empty string login (author {} or an array lost or forged the owner); body / state / id strings (a null body hid the ask);
                # databaseId null or an integer; comments an object; a time a strict ISO-8601 UTC string (a date-only value read as midnight); and an edit not before the create.
                foreach ($f in $Fields) {
                    $fp = $nd.PSObject.Properties[$f]
                    if ($null -eq $fp -or $fp.Name -cne $f) { return @{ ok = $false; trunc = $false; err = "node-field-missing $f" } }
                    $fv = $fp.Value
                    $wrongType = switch -CaseSensitive ($f) {
                        'author' { -not ($null -eq $fv -or ($fv -is [System.Management.Automation.PSCustomObject] -and $null -ne $fv.PSObject.Properties['login'] -and $fv.PSObject.Properties['login'].Name -ceq 'login' -and $fv.login -is [string] -and $fv.login -ne '')) }
                        'body' { $fv -isnot [string] }
                        'state' { $fv -isnot [string] }
                        'id' { $fv -isnot [string] }
                        'databaseId' { -not ($null -eq $fv -or $fv -is [int] -or $fv -is [long]) }
                        'comments' { $fv -isnot [System.Management.Automation.PSCustomObject] }
                        default { $false }
                    }
                    if ($wrongType) { return @{ ok = $false; trunc = $false; err = "node-field-wrong-type $f" } }
                    if ($script:GqlTimeFields -ccontains $f -and $fv -is [string] -and $fv -cnotmatch '\A\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(\.\d{1,7})?Z\z') { return @{ ok = $false; trunc = $false; err = "node-field-not-a-time $f" } }
                    if ($script:GqlTimeFields -ccontains $f) {
                        $fv = $nd.$f
                        # (a seam file is parsed without -DateKind String, so ConvertFrom-Json may already have made the time a [datetime]; the live path keeps strings)
                        if ($null -ne $fv -and -not (($fv -is [string] -and $fv.Trim() -ne '') -or $fv -is [datetime] -or $fv -is [datetimeoffset])) { return @{ ok = $false; trunc = $false; err = "node-field-not-a-time $f" } }
                    }
                }
                # r4 fix 1 (adversary e90e2e80 A3): an edit time before the create (or submit) time is contradictory metadata; it was silently replaced by the create time (bad = false)
                if ($Fields -ccontains 'lastEditedAt' -and $null -ne $nd.lastEditedAt) {
                    $t0 = $null; if ($Fields -ccontains 'createdAt' -and $null -ne $nd.createdAt) { $t0 = ToUtc $nd.createdAt } elseif ($Fields -ccontains 'submittedAt' -and $null -ne $nd.submittedAt) { $t0 = ToUtc $nd.submittedAt }
                    $t1 = ToUtc $nd.lastEditedAt
                    if ($null -eq $t1 -or ($null -ne $t0 -and $t1 -lt $t0)) { return @{ ok = $false; trunc = $false; err = 'node-edit-before-create' } }
                }
            }
            $nodes.Add($nd)
        }
        #   was (r3): if (-not [bool]$Conn.pageInfo.hasNextPage) { return @{ ok = $true; trunc = $false; err = ''; nodes = $nodes } }
        $pgi = $Conn.pageInfo
        #   was (r4 e2278511): if (-not $pgi.PSObject.Properties['hasNextPage'] -or $pgi.hasNextPage -isnot [bool]) { ... }   r4 fix 1 (A1): the EXACT name ("HasNextPage" was read as hasNextPage)
        $hnp = $pgi.PSObject.Properties['hasNextPage']
        if ($null -eq $hnp -or $hnp.Name -cne 'hasNextPage' -or $hnp.Value -isnot [bool]) { return @{ ok = $false; trunc = $true; err = 'pageInfo.hasNextPage missing or not a boolean' } }
        if (-not $pgi.hasNextPage) { return @{ ok = $true; trunc = $false; err = ''; nodes = $nodes } }
        $nx = [string]$Conn.pageInfo.endCursor
        #   was: if (-not $nx -or $seen.ContainsKey($nx)) { return @{ ok = $false; trunc = $true; err = "hasNextPage but no further page (cursor '$nx')" } }
        if (-not $nx -or $seen.ContainsKey($nx)) { return @{ ok = $false; trunc = $true; err = "hasNextPage but no further page (cursor '$([regex]::Replace($nx, '[^\x21-\x7E]', '?'))')" } }   # r1 fix 1 (A2 sibling): the cursor is answer text
        $seen[$nx] = $true; $pages++
        if ($pages -ge $MaxGqlPages) { return @{ ok = $false; trunc = $true; err = "more than $MaxGqlPages pages" } }
        $v = $Vars.Clone(); $v['c'] = $nx
        $res = Invoke-Gql 'pages' $Query $v
        #   was: if (-not $res.ok) { return @{ ok = $false; trunc = $false; err = $res.err } }
        if (-not $res.ok) { return @{ ok = $false; trunc = [bool]$res.trunc; err = $res.err } }   # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1: a schema hasNextPage fault is a truncation
        $Conn = & $Pick $res.data
    }
}
# First page + the walk. Returns @{ ok; trunc; err; nodes; state } (state = the PR state when the query asks for it).
#   was (r3): function Read-GqlConn([string]$Kind, [string]$Query, [hashtable]$Vars, [scriptblock]$Pick) {
function Read-GqlConn([string]$Kind, [string]$Query, [hashtable]$Vars, [scriptblock]$Pick, [string[]]$Fields = @()) {
    $res = Invoke-Gql $Kind $Query $Vars
    #   was: if (-not $res.ok) { return @{ ok = $false; trunc = $false; err = $res.err } }
    if (-not $res.ok) { return @{ ok = $false; trunc = [bool]$res.trunc; err = $res.err } }   # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1: a schema hasNextPage fault is a truncation
    $prn = $null
    try { $prn = $res.data.repository.pullRequest } catch { $prn = $null }
    if ($null -eq $prn) { return @{ ok = $false; trunc = $false; err = 'no pullRequest node' } }
    #   was (r3): $w = Walk-GqlConn (& $Pick $res.data) $Query $Vars $Pick
    $w = Walk-GqlConn (& $Pick $res.data) $Query $Vars $Pick $Fields   # r4 (sol S2): the node fields this query selects
    $w.state = if ($prn.PSObject.Properties['state']) { [string]$prn.state } else { '' }
    return $w
}
function GqlLogin($Nd) { if ($Nd.author -and $Nd.author.login) { return [string]$Nd.author.login }; return '' }
function GqlStr($V) { if ($null -ne $V) { return [string]$V }; return '' }
# GraphQL issue-comment nodes -> the REST-shaped rows the parser reads (COS-SCAN-THREAD-ONLY-ASK-PR-ENUM-1: shared by Read-PrLive and the thread pass; it was inline in Read-PrLive).
function ConvertTo-LiveCommentRows($Nodes) {
    $rows = [Collections.Generic.List[object]]::new()
    foreach ($nd in $Nodes) {
        #   was (r3): $upd = if ($nd.lastEditedAt) { $nd.lastEditedAt } else { $nd.createdAt }
        $upd = if ($null -ne $nd.lastEditedAt) { $nd.lastEditedAt } else { $nd.createdAt }   # r4 (sol S2): only a JSON null is "never edited" (Walk-GqlConn -Fields has refused a missing one)
        #   was (r1 patch, wrong: NormalizeComments reads PSObject.Properties, which an ordered dictionary does not have, so every live row read as `bad`): $rows.Add([ordered]@{ id = ...; user = [ordered]@{ login = ... }; ... })
        $rows.Add([pscustomobject]@{ id = $nd.databaseId; node_id = $(if ($nd.id -is [string]) { $nd.id } else { '' });   # r2 fix 2 (adversary 28253086 A4): only a JSON string is a node id (was GqlStr: ["IC_x"] became IC_x)
 user = [pscustomobject]@{ login = (GqlLogin $nd) }; created_at = $nd.createdAt; updated_at = $upd; body = (GqlStr $nd.body) })   # node_id: COS-SCAN-ASK-EDIT-HISTORY-1
    }
    return , $rows
}
# The whole live read of one PR. Returns @{ ok; kind; trunc; err; vt; at; rt }: vt / at / rt are the SAME texts the -GhDataDir seam files hold (<N>.view.json, <N>.api.json, <N>.reviews.json),
# so the existing parser runs on them unchanged. kind says which read failed (comments | reviews); on a reviews failure vt / at are still set (the comments were read).
function Read-PrLive([int]$N) {
    $own, $nm = $Repo -split '/', 2
    $base = @{ o = $own; r = $nm; n = $N }
    #   was (r3): $c = Read-GqlConn 'comments' $script:GqlQComments $base { param($d) $d.repository.pullRequest.comments }
    #   was (r4): $c = Read-GqlConn 'comments' $script:GqlQComments $base { param($d) $d.repository.pullRequest.comments } $script:GqlFieldsComment   # r4 (sol S2)
    $c = Read-GqlConn 'comments' $script:GqlQComments $base { param($d) $d.repository.pullRequest.timelineItems } $script:GqlFieldsComment   # CACHE-NEVER-STORES-1 r2: the issue comments come from timelineItems
    if (-not $c.ok) { return @{ ok = $false; kind = 'comments'; trunc = $c.trunc; err = $c.err } }
    $rows = [Collections.Generic.List[object]]::new()
    foreach ($nd in $c.nodes) {
        #   was (r3): $upd = if ($nd.lastEditedAt) { $nd.lastEditedAt } else { $nd.createdAt }
        $upd = if ($null -ne $nd.lastEditedAt) { $nd.lastEditedAt } else { $nd.createdAt }   # r4 (sol S2): only a JSON null is "never edited"
        $rows.Add([ordered]@{ id = $nd.databaseId; node_id = $(if ($nd.id -is [string]) { $nd.id } else { '' });   # r2 fix 2 (adversary 28253086 A4): only a JSON string is a node id
 user = [ordered]@{ login = (GqlLogin $nd) }; created_at = $nd.createdAt; updated_at = $upd; body = (GqlStr $nd.body) })   # node_id: COS-SCAN-ASK-EDIT-HISTORY-1
    }
    $res = @{ ok = $true; kind = ''; trunc = $false; err = ''; vt = (@{ state = $c.state } | ConvertTo-Json -Compress); at = (ConvertTo-Json -InputObject @(, @($rows.ToArray())) -Depth 6 -Compress); rt = '' }
    #   was (r3): $rv = Read-GqlConn 'reviews' $script:GqlQReviews $base { param($d) $d.repository.pullRequest.reviews }
    $rv = Read-GqlConn 'reviews' $script:GqlQReviews $base { param($d) $d.repository.pullRequest.reviews } $script:GqlFieldsReview   # r4 (sol S2 sibling)
    if (-not $rv.ok) { $res.ok = $false; $res.kind = 'reviews'; $res.trunc = $rv.trunc; $res.err = "reviews: $($rv.err)"; return $res }
    #   was (r3): $th = Read-GqlConn 'threads' $script:GqlQThreads $base { param($d) $d.repository.pullRequest.reviewThreads }
    $th = Read-GqlConn 'threads' $script:GqlQThreads $base { param($d) $d.repository.pullRequest.reviewThreads } $script:GqlFieldsThread   # r4 (sol S2 sibling)
    if (-not $th.ok) { $res.ok = $false; $res.kind = 'reviews'; $res.trunc = $th.trunc; $res.err = "reviewThreads: $($th.err)"; return $res }
    $rr = [Collections.Generic.List[object]]::new()
    foreach ($v in $rv.nodes) {
        $o = [ordered]@{ id = $v.databaseId; user = [ordered]@{ login = (GqlLogin $v) }; state = (GqlStr $v.state); body = (GqlStr $v.body) }
        #   was (r3): if ($v.submittedAt) { $o.submitted_at = $v.submittedAt; $o.updated_at = $(if ($v.lastEditedAt) { $v.lastEditedAt } else { $v.submittedAt }) }
        if ($v.submittedAt) { $o.submitted_at = $v.submittedAt; $o.updated_at = $(if ($null -ne $v.lastEditedAt) { $v.lastEditedAt } else { $v.submittedAt }) }   # r4 (sol S2 sibling)
        $rr.Add($o)
    }
    foreach ($t in $th.nodes) {
        #   was (r3): $tc = Walk-GqlConn $t.comments $script:GqlQThreadNode @{ id = [string]$t.id } { param($d) $d.node.comments }
        $tc = Walk-GqlConn $t.comments $script:GqlQThreadNode @{ id = [string]$t.id } { param($d) $d.node.comments } $script:GqlFieldsComment   # r4 (sol S2 sibling)
        if (-not $tc.ok) { $res.ok = $false; $res.kind = 'reviews'; $res.trunc = $tc.trunc; $res.err = "thread comments: $($tc.err)"; return $res }
        foreach ($cm in $tc.nodes) {
            #   was (r3): $rr.Add([ordered]@{ id = $cm.databaseId; user = [ordered]@{ login = (GqlLogin $cm) }; created_at = $cm.createdAt; updated_at = $(if ($cm.lastEditedAt) { $cm.lastEditedAt } else { $cm.createdAt }); body = (GqlStr $cm.body) })
            $rr.Add([ordered]@{ id = $cm.databaseId; user = [ordered]@{ login = (GqlLogin $cm) }; created_at = $cm.createdAt; updated_at = $(if ($null -ne $cm.lastEditedAt) { $cm.lastEditedAt } else { $cm.createdAt }); body = (GqlStr $cm.body) })   # r4 (sol S2 sibling)
        }
    }
    $res.rt = ConvertTo-Json -InputObject @($rr.ToArray()) -Depth 6 -Compress
    return $res
}

function ToUtc($v) {
    # Returns a DateTimeOffset in UTC or $null. ConvertFrom-Json may already have turned an ISO string into a DateTime.
    if ($null -eq $v) { return $null }
    try {
        if ($v -is [datetimeoffset]) { return $v.ToUniversalTime() }
        if ($v -is [datetime]) { return [datetimeoffset]::new($v.ToUniversalTime(), [timespan]::Zero) }
        $s = ([string]$v).Trim().Trim('"').Trim("'")
        if ($s -eq '') { return $null }
        $styles = [Globalization.DateTimeStyles]::AssumeUniversal -bor [Globalization.DateTimeStyles]::AdjustToUniversal
        return [datetimeoffset]::Parse($s, $inv, $styles)
    } catch { return $null }
}
function Fmt($d) { if ($null -eq $d) { 'UNKNOWN' } else { $d.UtcDateTime.ToString("yyyy-MM-dd'T'HH:mm:ss'Z'", $inv) } }

# COS-SCAN-GROK-ASK-HEADER-R17-FIXTURES-1 (adversary 3db707c6:A5): an ask time with no representable +24 h prints deadline=UNKNOWN; the row stays UNANSWERED.
function Get-AskDeadline($When) { if ($null -eq $When) { return 'UNKNOWN' }; try { return (Fmt $When.AddHours(24)) } catch { return 'UNKNOWN' } }

# Advisory agents: <FeedbackPath>/pr-<N>.md (Dot) and pr-<N>-<agent>.md (agent = lowercase letters, digits, hyphens). $Prefix is '^' for a file name, '/' for a path.
# num is the digits as written (the caller checks they fit an int); agent is '' for pr-<N>.md. $null = not a feedback record.
function Get-FeedbackFileId([string]$Text, [string]$Prefix) {
    if ($Text -match ($Prefix + 'pr-(\d+)\.md$')) { return @{ num = [string]$Matches[1]; agent = '' } }
    if ($Text -cmatch ($Prefix + 'pr-([0-9]+)-([a-z0-9-]+)\.md$')) { return @{ num = [string]$Matches[1]; agent = [string]$Matches[2] } }
    return $null
}
# Rows of a pr-<N>-<agent>.md file carry ' agent=<agent> source=<file>' just BEFORE ask_src (merge-enqueue anchors ask_src at the END of a row), or at the end of a row with no ask_src.
function Add-RowAgentFields([int]$From, [int]$Pr, [string]$Fields) {
    if (-not $Fields) { return }
    for ($oi = $From; $oi -lt $out.Count; $oi++) {
        if ($out[$oi] -notmatch "^(NEEDS-READ|UNANSWERED|ANSWERED|NOASK|UNKNOWN) pr=$Pr(?!\d)") { continue }
        $at = $out[$oi].LastIndexOf(' ask_src=', [StringComparison]::Ordinal)
        $out[$oi] = if ($at -ge 0) { $out[$oi].Substring(0, $at) + $Fields + $out[$oi].Substring($at) } else { $out[$oi] + $Fields }
    }
}
# One PR may have several records (one per advisor): the thread pass compares with the NEWEST ask any of its rows dated.
function Set-BusAsk([int]$Pr, $When) {
    if (-not $busAsk.ContainsKey($Pr) -or $null -eq $busAsk[$Pr] -or $When -gt $busAsk[$Pr]) { $busAsk[$Pr] = $When }
}

function HeaderPrField($H) {
    # ' header_pr=<n>' (digits only, the first number in the header's pr value) or '' when the header is absent or names no PR.
    if ($null -ne $H -and $H.ContainsKey('pr') -and ([string]$H['pr']) -match '(\d+)') { return " header_pr=$($Matches[1])" }
    return ''
}

# COS-SCAN-NO-HEADER-ADVISORY-PARSE-1 r2: Dot's advisory records carry no `key: value` header. Two shapes, both read here (a header is never invented from anything else):
#   Form A (PR comment text, also possible in a bus file): the first paragraph opens with `ADVISORY` or `ADVISORY follow-up` and holds `#<pr>`, a hex head sha and `primary dot`
#           (observed: `ADVISORY follow-up / #742 / <sha> / primary dot` on one line; separate lines work too). No time of its own.
#   Form B (bus file): H1 `# <owner/repo> PR #<n> / <head sha> / ADVISORY[ follow-up]`, then within the next lines `Primary dot | <UTC time> | ...`.
# Parse-AdvisoryLead returns $null when the text does not open with ADVISORY at all, else @{ ok; pr; head; follow } (ok = $false when pr / sha / `primary dot` is missing).
function Parse-AdvisoryLead([string]$Text) {
    $lines = @($Text -split "\r?\n")
    $i = 0
    while ($i -lt $lines.Count -and $lines[$i].Trim() -eq '') { $i++ }
    if ($i -ge $lines.Count -or $lines[$i] -cnotmatch '^\s*ADVISORY(\s+follow-up)?\b') { return $null }
    $follow = ($lines[$i] -cmatch '^\s*ADVISORY\s+follow-up\b')
    $para = [Collections.Generic.List[string]]::new()
    while ($i -lt $lines.Count -and $lines[$i].Trim() -ne '' -and $para.Count -lt 6) { $para.Add($lines[$i].Trim()); $i++ }
    $flat = $para -join ' '
    $pm = [regex]::Match($flat, '#(\d+)\b')
    $sm = [regex]::Match(($flat -replace '#\d+', ' '), '(?i)\b([0-9a-f]{7,40})\b')
    $dot = ($flat -match '(?i)\bprimary\s+dot\b')
    if (-not $pm.Success -or -not $sm.Success -or -not $dot) { return @{ ok = $false; pr = $(if ($pm.Success) { [int]$pm.Groups[1].Value } else { 0 }); head = ''; follow = $follow } }
    return @{ ok = $true; pr = [int]$pm.Groups[1].Value; head = $sm.Groups[1].Value.ToLowerInvariant(); follow = $follow }
}
# A follow-up ask in an owner comment: opens with `ADVISORY follow-up` and names a disposition target or asks for ACK / DISTINGUISH. Counts as an ask on OPEN and CLOSED / MERGED PRs alike (its own opening is the explicit request).
function Test-FollowUpAsk([string]$Body) {
    if ($Body -cnotmatch '^\s*ADVISORY\s+follow-up\b') { return $false }
    if ($Body -match '(?i)\bdisposition\s+target\b') { return $true }
    if ($Body -match '(?i)\bPlease\s+ACK\b') { return $true }
    return [bool](($Body -match '(?i)\bACK\b') -and ($Body -match '(?i)\bDISTINGUISH\b'))
}
# Returns @{ kind = 'none' | 'unparsed' | 'ok'; h; when } for a record with no key:value header. unparsed = it LOOKS like an advisory record (H1 naming ADVISORY, or opens with ADVISORY) but no form fits (NEEDS-READ).
function Parse-AdvisoryRecord([string]$Text) {
    $lines = @($Text -split "\r?\n")
    $i = 0
    while ($i -lt $lines.Count -and $lines[$i].Trim() -eq '') { $i++ }
    if ($i -ge $lines.Count) { return @{ kind = 'none' } }
    $first = $lines[$i]
    $b = [regex]::Match($first, '^#\s+(\S+/\S+)\s+PR\s+#(\d+)\s*/\s*([0-9A-Fa-f]{7,40})\s*/\s*ADVISORY(\s+follow-up)?\s*$')
    if ($b.Success) {
        $h = @{ repo = $b.Groups[1].Value; pr = $b.Groups[2].Value; head = $b.Groups[3].Value.ToLowerInvariant(); verdict = 'advisory' }
        $when = $null
        for ($j = $i + 1; $j -lt [Math]::Min($lines.Count, $i + 12); $j++) {
            $dm = [regex]::Match($lines[$j], '^\s*Primary\s+dot\s*\|\s*(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}(?::\d{2})?(?:\.\d+)?Z)\s*(\||$)')
            if ($dm.Success) { $when = ToUtc $dm.Groups[1].Value; if ($null -ne $when) { $h['reviewed_utc'] = $dm.Groups[1].Value }; break }
        }
        return @{ kind = 'ok'; h = $h; when = $when }
    }
    # COS-SCAN-DOT-BUS-FORMS-2 r1: two more shapes Dot publishes on the bus (bus pr-847.md was UNKNOWN reason=needs-read, pr-838.md UNKNOWN reason=no-header). Neither has a time of its own
    # (kind ok, when $null, h['dbf.busDated']: the caller dates it by the NEWEST bus commit of its file only, else NEEDS-READ; never by an owner advisory comment, since Dot rewrites these files).
    #   Form C: H1 `# ADVISORY: [<owner>/]<repo> #<n>`, then the next two non-blank lines `Head: `<40 hex>`` and `Base: `<40 hex>`` (lowercase hex, backticked). The head is the record's own
    #           full sha, as in Form B. A repo with no owner is h['dbf.repoName'] (the caller checks it against the name part of -Repo / -RepoAlias). Any other Head / Base line fits no form: the
    #           H1 names ADVISORY, so the record falls through to NEEDS-READ below (UNKNOWN), never read by guess.
    #   Form D: H1 `# CURRENT HEAD REVIEW <U+2014> <short sha>` (an em dash, U+2014). It names no PR (the caller has the number from the file name pr-<n>.md only) and only a PREFIX of the
    #           head: h['dbf.headPrefix'] is set and the caller binds it to the PR's current head (Resolve-AdvisoryShapeHead) or makes the row UNKNOWN reason=advisory-head-unbound. The short sha
    #           is never written as a full head. A Form D H1 that does not fit exactly (a hyphen for the em dash, a non-hex sha) stays UNKNOWN reason=no-header, as before.
    $c = [regex]::Match($first, '^#[ \t]+ADVISORY:[ \t]+(?:([A-Za-z0-9._-]+)/)?([A-Za-z0-9._-]+)[ \t]+#([1-9][0-9]{0,8})[ \t]*$')   # (adversary pass A3) no leading zero: a row must name the PR as the gate matches it (header_pr=<n>)
    if ($c.Success) {
        $cj = $i + 1; while ($cj -lt $lines.Count -and $lines[$cj].Trim() -eq '') { $cj++ }
        $ck = $cj + 1; while ($ck -lt $lines.Count -and $lines[$ck].Trim() -eq '') { $ck++ }
        $chd = if ($cj -lt $lines.Count) { [regex]::Match($lines[$cj], '^Head:[ \t]+`([0-9a-f]{40})`[ \t]*$') } else { $null }
        $cbs = if ($ck -lt $lines.Count) { [regex]::Match($lines[$ck], '^Base:[ \t]+`([0-9a-f]{40})`[ \t]*$') } else { $null }
        if ($null -ne $chd -and $chd.Success -and $null -ne $cbs -and $cbs.Success) {
            # (adversary pass A2) the internal keys hold a '.', which no `key: value` header line can produce (ParseFeedback keys are [A-Za-z][A-Za-z0-9_-]*; this hashtable ignores case),
            # so a cos-feedback.v1 record that carries a `repo_name:` / `headprefix:` / `busdated:` line keeps its old outcome.
            $h = @{ pr = $c.Groups[3].Value; head = $chd.Groups[1].Value; verdict = 'advisory'; 'dbf.busDated' = $true }
            if ($c.Groups[1].Success) { $h['repo'] = $c.Groups[1].Value + '/' + $c.Groups[2].Value } else { $h['dbf.repoName'] = $c.Groups[2].Value }
            return @{ kind = 'ok'; h = $h; when = $null }
        }
    }
    $d = [regex]::Match($first, ('^#[ \t]+CURRENT HEAD REVIEW[ \t]+' + [string][char]0x2014 + '[ \t]+([0-9a-f]{7,40})[ \t]*$'))   # the em dash is built here so this file stays ASCII only
    if ($d.Success) { return @{ kind = 'ok'; h = @{ head = $d.Groups[1].Value; 'dbf.headPrefix' = $true; verdict = 'advisory'; 'dbf.busDated' = $true }; when = $null } }
    $a = Parse-AdvisoryLead $Text
    if ($null -ne $a) {
        if (-not $a.ok) { return @{ kind = 'unparsed' } }
        return @{ kind = 'ok'; h = @{ pr = [string]$a.pr; head = $a.head; verdict = 'advisory' }; when = $null }
    }
    if ($first -cmatch '^#\s.*\bADVISORY\b') { return @{ kind = 'unparsed' } }
    return @{ kind = 'none' }
}
# COS-SCAN-DOT-BUS-FORMS-2 r1: bind a Form D short sha to PR <N>'s CURRENT head. Returns @{ ok; head; why }. The current head comes from data the scan already has (no new call):
#   live: the head column of this run's ONE REST listing ($script:prHead, read when the cache is on; '' for a PR whose listing rows conflict); seam runs: <N>.head.txt in -FixtureDir
#   (else -GhDataDir), strict UTF-8, one lowercase 40 / 64 hex sha. ok only when that head is well formed AND starts with the short sha (ordinal); anything else is not bound:
#   why=no-listed-head (no listing, a PR it does not name, a conflicted or malformed head, no / unreadable seam file) or why=prefix-mismatch (the PR's head is another commit).
function Resolve-AdvisoryShapeHead([int]$N, [string]$Prefix) {
    $cur = ''
    $seamDir = if ($FixtureDir) { $FixtureDir } elseif ($GhDataDir) { $GhDataDir } else { '' }
    if ($seamDir) {
        $hf = Join-Path $seamDir "$N.head.txt"
        if (Test-Path -LiteralPath $hf -PathType Leaf) { $hx = Read-SeamUtf8 $hf; if ($null -ne $hx) { $cur = $hx.Trim() } }
    } elseif ($null -ne $script:prHead -and $script:prHead.ContainsKey($N)) { $cur = [string]$script:prHead[$N] }
    if ($cur -cnotmatch '\A[0-9a-f]{40}(?:[0-9a-f]{24})?\z') { return @{ ok = $false; head = ''; why = 'no-listed-head' } }
    if ($Prefix -cnotmatch '\A[0-9a-f]{7,40}\z' -or -not $cur.StartsWith($Prefix, [StringComparison]::Ordinal)) { return @{ ok = $false; head = ''; why = 'prefix-mismatch' } }
    return @{ ok = $true; head = $cur; why = '' }
}

function ParseFeedback([string]$Text, $FallbackWhen = $null) {
    # Header = leading run of `key: value` lines (optionally inside a `---` fence). Returns @{ ok; err; h; body; when; src }.
    # MERGE-GATE-TIP-LEGS-1 r2: a header with NO reviewed_utc uses $FallbackWhen (the file's bus commit time) when the caller has one; src='bus-commit' then. A PRESENT but unparsable value stays an error.
    $lines = $Text -split "\r?\n"
    $i = 0
    while ($i -lt $lines.Count -and $lines[$i].Trim() -eq '') { $i++ }
    $fenced = $false
    if ($i -lt $lines.Count -and $lines[$i].Trim() -eq '---') { $fenced = $true; $i++ }
    $h = @{}
    while ($i -lt $lines.Count) {
        $m = [regex]::Match($lines[$i], '^\s*([A-Za-z][A-Za-z0-9_\-]*)\s*:\s*(.*?)\s*$')
        if (-not $m.Success) { break }
        $k = $m.Groups[1].Value.ToLowerInvariant()
        if (-not $h.ContainsKey($k)) { $h[$k] = $m.Groups[2].Value.Trim().Trim('"').Trim("'") }
        $i++
    }
    $body = if ($i -lt $lines.Count) { ($lines[$i..($lines.Count - 1)] -join "`n") } else { '' }
    if ($h.Count -eq 0) {
        # COS-SCAN-NO-HEADER-ADVISORY-PARSE-1 r2: before giving up, try Dot's header-less advisory forms (Form A / Form B above).
        $adv = Parse-AdvisoryRecord $Text
        if ($adv.kind -eq 'unparsed') { return @{ ok = $false; err = 'no-header'; needsRead = $true } }
        if ($adv.kind -ne 'ok') { return @{ ok = $false; err = 'no-header' } }
        if ($null -ne $adv.when) { return @{ ok = $true; err = ''; h = $adv.h; body = $Text; when = $adv.when; src = 'header' } }
        return @{ ok = $true; err = ''; h = $adv.h; body = $Text; when = $null; src = 'advisory-pending' }   # no time of its own: the caller dates it from the oldest owner advisory comment, else the bus commit time
    }
    $noWhen = (-not $h.ContainsKey('reviewed_utc')) -or [string]::IsNullOrWhiteSpace($h['reviewed_utc'])
    foreach ($req in @('reviewed_utc', 'verdict')) {
        if (-not $h.ContainsKey($req) -or [string]::IsNullOrWhiteSpace($h[$req])) {
            if ($req -eq 'reviewed_utc' -and $null -ne $FallbackWhen) { continue }
            return @{ ok = $false; err = "header-missing-$req"; h = $h }
        }
    }
    if ($noWhen) { return @{ ok = $true; err = ''; h = $h; body = $body; when = $FallbackWhen; src = 'bus-commit' } }
    $when = ToUtc $h['reviewed_utc']
    if ($null -eq $when) { return @{ ok = $false; err = "header-unparsable-reviewed_utc"; h = $h } }
    return @{ ok = $true; err = ''; h = $h; body = $body; when = $when; src = 'header' }
}

# The ask test. Default = the three patterns below (deliberately wide: a spurious ACK is cheap, a missed ask is not).
# -ExplicitOnly = the first two only (an explicit ACK request); used for CLOSED / MERGED PRs, where a line that merely mentions ACK and DISTINGUISH together is prose about the duty, not an ask.
# merge-gate-tip-legs.ps1 carries a copy of this function (Test-MergeGateAskText); Test-MergeGateTipLegs.ps1 row W9 fails if the two drift apart.
#   COS-SCAN-GROK-ASK-HEADER-R17-FIXTURES-1: a top-level ATX heading `## Grok CoS ask` / `### Grok CoS ask` is an ask too (the three text patterns are unchanged; the Grok rule sits outside them).
#   Headings come from a CommonMark parse of the WHOLE document (Markdig, which PowerShell 7 ships for ConvertFrom-Markdown): a heading in a fenced or indented code block, an HTML
#   comment or block, a quote or a list item is not one.
#   Self-contained on purpose: Post-CosReply.ps1 loads this function ALONE (AST extract).
#   -HeadingsOnly returns the document's top-level ATX headings instead, a list of @{ line (0-based, lines split on CR LF / CR / LF); level; text; grok (a Grok ask) }, or $null when the
#   parser refuses the document (Markdig: nested deeper than 128). The scanner reads that list once per document and hands it back with -Headings, so nothing is parsed twice; `-Headings @()`
#   = the text rules alone, for a section of a document (a section is never parsed on its own: its headings may use links defined elsewhere). A refused document has no known headings:
#   the scanner reports it UNKNOWN, and this function alone answers $true (no ask cannot be shown).
#   History: r1 tracked fences line by line (adversary 6cc2fac5:A1-A4); r1b matched raw heading lines and turned lone CRs into spaces (adversary 3db707c6:A1-A4); r1c looked for the raw
#   word Grok before parsing and parsed each section on its own (adversary 414aa1cd:A1-A2); r2 accepted literal prefixes and read a refused document line by line (adversary 0799ec51:A1-A5);
#   r2c never parsed a document with no '#' (adversary b83666c0:A3).
function HasAskText([string]$Text, [switch]$ExplicitOnly, [switch]$HeadingsOnly, $Headings = $null) {
    if (-not $HeadingsOnly) {
        foreach ($line in ($Text -split "\r?\n")) {
            if ($line -match '(?i)\bACK\s+(required|requested|request)\b') { return $true }
            if ($line -match '(?i)\bACK\s*:\s*(<\s*[A-Za-z]|plan)' -or $line -match '(?i)starting\s+with\s+\W{0,4}ACK\b') { return $true }   # 'ACK: <plan or ETA>' and any other 'ACK: <placeholder>' (pr-409: 'Reply ACK: <owner-decision link ...>')
            if (-not $ExplicitOnly -and $line -match '(?i)\bACK\b' -and $line -match '(?i)\bDISTINGUISH\b') { return $true }
        }
    }
    if ($null -eq $Headings) {
        $Headings = [Collections.Generic.List[object]]::new()
        # every document goes through the parser, one with no '#' too: only the parser can say that it refuses it (adversary b83666c0:A3)
        try {
            foreach ($b in [Markdig.Markdown]::Parse(($Text -replace '\r\n|\r', "`n"))) {
                if ($b -isnot [Markdig.Syntax.HeadingBlock] -or $b.IsSetext) { continue }
                $sb = [Text.StringBuilder]::new()
                if ($null -ne $b.Inline) {
                    $todo = [Collections.Generic.Stack[object]]::new(); $todo.Push($b.Inline)
                    while ($todo.Count -gt 0) {   # document order, each container before its children; an image shows no text (its children are the alt text)
                        $x = $todo.Pop()
                        if ($x -is [Markdig.Syntax.Inlines.LiteralInline]) { [void]$sb.Append($x.Content.ToString()) }
                        elseif ($x -is [Markdig.Syntax.Inlines.CodeInline]) { [void]$sb.Append([string]$x.Content) }
                        elseif ($x -is [Markdig.Syntax.Inlines.HtmlEntityInline]) { [void]$sb.Append($x.Transcoded.ToString()) }
                        elseif ($x -is [Markdig.Syntax.Inlines.AutolinkInline]) { [void]$sb.Append([string]$x.Url) }
                        elseif ($x -is [Markdig.Syntax.Inlines.LineBreakInline]) { [void]$sb.Append(' ') }
                        elseif ($x -is [Markdig.Syntax.Inlines.HtmlInline]) { if ([string]$x.Tag -match '^<br(?=[\s/>])') { [void]$sb.Append(' ') } }
                        elseif ($x -is [Markdig.Syntax.Inlines.DelimiterInline]) { [void]$sb.Append($x.ToLiteral()) }   # a '[' that opens no link renders as '['
                        if ($x -is [Markdig.Syntax.Inlines.ContainerInline] -and -not ($x -is [Markdig.Syntax.Inlines.LinkInline] -and $x.IsImage)) {
                            for ($kid = $x.LastChild; $null -ne $kid; $kid = $kid.PreviousSibling) { $todo.Push($kid) }
                        }
                    }
                }
                # .NET regexes see a character beyond U+FFFF as two non-word halves: a letter, mark or digit there is written 'xx', so it stays part of its word (an emoji stays as it is)
                # Format characters (Cf: soft hyphen, zero-width space) show nothing and are dropped, on either side of U+FFFF, except the ones that do show: Unicode's
                # Prepended_Concatenation_Mark characters, for example U+06DD (adversary 56a75683:A2).
                $t = $sb.ToString() -replace '[\p{Cf}-[\u0600-\u0605\u06DD\u070F\u0890\u0891\u08E2]]', ''
                $t = [regex]::Replace($t, '[\uD800-\uDBFF][\uDC00-\uDFFF]', {
                        param($pair)
                        $cp = [char]::ConvertToUtf32($pair.Value, 0); $cat = [Globalization.CharUnicodeInfo]::GetUnicodeCategory($cp)
                        if ([int]$cat -le 8) { 'xx' } elseif ($cat -eq 'Format' -and $cp -notin 0x110BD, 0x110CD) { '' } else { $pair.Value }
                    }).Trim()
                # whole words: not followed by a word character, a mark or a hyphen (ASCII, U+2010, U+2011, small and full-width forms)
                $grok = ($b.Level -in 2, 3 -and $t -match '^Grok\s+CoS\s+asks?(?![\w\p{M}\-\u2010\u2011\uFE63\uFF0D])')
                $Headings.Add([pscustomobject]@{ line = [int]$b.Line; level = [int]$b.Level; text = $t; grok = $grok })
            }
        } catch { if ($HeadingsOnly) { return $null } else { return $true } }
    }
    if ($HeadingsOnly) { return , $Headings }
    foreach ($hd in $Headings) { if ($hd.grok) { return $true } }
    return $false
}

# An owner comment / review body: $true = an ask, $false = none, $null = no text rule applies and the parser refuses the body, so its headings are unknown.
function Test-OwnerAsk([string]$Body, [bool]$ExplicitOnly) {
    if (HasAskText $Body -ExplicitOnly:$ExplicitOnly -Headings @()) { return $true }
    if (-not $Body.Contains('#')) { return $false }   # no ATX heading without a raw '#', so a refusal would hide none (its WORDS may be spelled with entities: never tested raw)
    $hd = HasAskText $Body -HeadingsOnly
    if ($null -eq $hd) { return $null }
    return (@($hd | Where-Object { $_.grok }).Count -gt 0)
}

# COS-SCAN-OPEN-PR-NEEDS-READ-IS-UNANSWERED-1 r1: the ask text of a needs-read record as ONE printable token: the first sentence holding ACK on the first line that asks (HasAskText, or
# `Please ACK`), whitespace runs as '_', every char outside [A-Za-z0-9._,:;!?()/#'-] as '_' (so no '=' and no space: it cannot forge a field), at most 160 chars; none = unread-record.
function Get-NeedsReadAskTok([string]$Text) {
    foreach ($line in (([string]$Text) -split "\r?\n")) {
        if (-not (HasAskText $line) -and $line -notmatch '(?i)\bPlease\s+ACK\b') { continue }
        $sent = @([regex]::Split($line, '(?<=[.!?])\s+') | Where-Object { $_ -match '(?i)\bACK\b' } | Select-Object -First 1)
        $s = if ($sent.Count -gt 0) { [string]$sent[0] } else { $line }
        $tok = (($s.Trim() -replace '\s+', '_') -creplace "[^A-Za-z0-9._,:;!?()/#'-]", '_')
        if ($tok.Length -gt 160) { $tok = $tok.Substring(0, 160) }
        if ($tok) { return $tok }
    }
    return 'unread-record'
}

# COS-SCAN-THREAD-ONLY-ASK-PR-ENUM-1: classifiers for the thread pass (every OPEN PR, bus record or not).
# Reuses the census markers (cos-thread-ask-census.ps1: a heading with "CoS ask", or "ACK REQUIRED"; an answer starts ACK: / DISTINGUISH:) and the scan's own Parse-AdvisoryLead / HasAskText / Test-FollowUpAsk.
# A lane's own publication comment quotes the ask it answers ("## Adversary verdict, pass 9, head `c1c92dd5` (published for CoS ask G1)", "## <CARD> r4: head abcdef12 (answers the CoS ask G3)").
# Its heading holds "CoS ask", so the census flagged #789 issuecomment-6763524657 as THREAD-ASK UNANSWERED. It is never an ask.
function Test-ThreadPublication([string]$Body) {
    $first = @(($Body -split "\r?\n") | Where-Object { $_.Trim() -ne '' } | Select-Object -First 1)
    if ($first.Count -eq 0) { return $false }
    if ($first[0] -match '^\s*#{1,3}\s+Adversary\s+verdict,\s+pass\s+\d+\b') { return $true }
    if ($first[0] -match '^\s*#{1,3}\s+.*\br\d+\w*:\s+head\b') { return $true }
    return $false
}
# A thread ask (issue comment on an OPEN PR): the census markers, plus the wordings the scan already knows. An answer ("ACK:" / "DISTINGUISH:" first) and a publication comment are never asks.
# COS-SCAN-ASK-EDIT-HISTORY-1 r6 (key fable r5 hardening): an ask is looked for in the text as written AND in the text the edit test compares (ConvertTo-EditWsNorm: inner space runs folded), so two
# versions the edit test calls equal are always classified the same way: a forgiven edit never creates an ask dated before its first detection. The third probe reads a lone CR as a line break.
# Nothing that was an ask before stops being one: the text as written is still probed first.
# COS-READERS-ALL-ADVISORS-1 r2: a pure function of the text, asked several times for one comment (bus pass, thread pass, list pass), so its answer is kept for the run (exact text, case included).
function Get-AskProbes([string]$Body) {
    if (-not (Test-Path -LiteralPath 'variable:script:askProbeMemo')) { $script:askProbeMemo = [Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal) }
    $p = $null
    if (-not $script:askProbeMemo.TryGetValue($Body, [ref]$p)) { $n = ConvertTo-EditWsNorm $Body; $p = @($Body, $n, ($n -replace "`r", "`n")); $script:askProbeMemo[$Body] = $p }
    return $p
}
function Test-ThreadAsk([string]$Body) {
    foreach ($probe in (Get-AskProbes $Body)) { if (Test-ThreadAskText $probe) { return $true } }
    return $false
}
# the bus pass's comment test (HasAskText or Test-FollowUpAsk), on the same probes. HasAskText itself is unchanged (merge-gate-tip-legs.ps1 pins a copy of its patterns).
# COS-SCAN-GROK-ASK-HEADER-R17-FIXTURES-1: $null = no text rule applies and the parser refuses the body (Test-OwnerAsk); the caller counts it as a refused document.
function Test-OwnerCommentAsk([string]$Body, [bool]$ExplicitOnly) {
    foreach ($probe in (Get-AskProbes $Body)) { if ((HasAskText $probe -ExplicitOnly:$ExplicitOnly -Headings @()) -or (Test-FollowUpAsk $probe)) { return $true } }
    # COS-READERS-ALL-ADVISORS-1: a comment that asks by its heading alone, on a PR the thread pass reads, stays that pass's thread row (the bus row keeps its own ask and answer)
    if ($script:headingToThread -and (Test-ThreadAsk $Body)) { return $false }
    return (Test-OwnerAsk $Body $ExplicitOnly)
}
function Test-ThreadAskText([string]$Body) {
    if ($Body -match '^\s*(ACK|DISTINGUISH):') { return $false }
    if (Test-ThreadPublication $Body) { return $false }
    if ($Body -match '(?m)^#{1,3}\s.*CoS ask|ACK REQUIRED') { return $true }            # the census regex, verbatim
    if ($Body -match '(?i)\bPlease\s+ACK\s+or\s+DISTINGUISH\b') { return $true }
    if ($Body -match '(?i)\bPlease\s+ACK\b') { return $true }   # COS-SCAN-OPEN-PR-NEEDS-READ-IS-UNANSWERED-1 r1 (item 2): `Please ACK with the plan or DISTINGUISH ...` (#1140 7866688618)
    if ($Body -match '(?i)\bACK\s*:\s*(<\s*[A-Za-z]|plan)' -or $Body -match '(?i)starting\s+with\s+\W{0,4}ACK\b') { return $true }   # r1 (item 2): the `ACK: <plan or ETA>` request wording (HasAskText's own patterns; NOT `ACK requested`, an owner ask the bus pass already reads: a thread ask too would drop proven thread rows, suite E11 m7)
    if ($Body -match '(?m)^#{1,3}\s+(Grok\s+)?G\d+\b.*\bask\b') { return $true }         # a Grok G<n> ask header
    if ($null -ne (Parse-AdvisoryLead $Body) -and ((HasAskText $Body) -or (Test-FollowUpAsk $Body))) { return $true }   # a Dot ADVISORY header that asks for an ACK
    return $false
}

# ---------------------------------------------------------------- COS-READERS-ALL-ADVISORS-1: each ask on a PR thread has its own answer (the rule is in the header)
# The links to comments and reviews in a reply, outside quoted lines ('>'): @{ links = @( @{ kind; id; here } ); rest = the text without them }. here = the link is on PR $Pr of this repository
# (-Repo or a -RepoAlias); a link with no address is on the PR it is written on. The identifier is read whole: 'xissuecomment-1' and 'issuecomment-1a' are no links (r2, adversary 1e1ecaac:A1).
# Every pair of ask and reply asks this again, so the answer is kept for the run, by PR and exact text.
function Get-ReplyLinks([string]$Reply, [int]$Pr = 0) {
    if (-not (Test-Path -LiteralPath 'variable:script:replyLinkMemo')) { $script:replyLinkMemo = [Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal) }
    $memoKey = "$Pr $Reply"; $memo = $null
    if ($script:replyLinkMemo.TryGetValue($memoKey, [ref]$memo)) { return $memo }
    $text = @($Reply -split '\r\n|\r|\n' | Where-Object { $_ -notmatch '^\s*>' }) -join "`n"
    $rx = '(?:(?<pre>[^\s()<>\[\]#]*)/(?:pull|issues)/(?<pr>[0-9]+)(?:[/?][^\s()<>\[\]#]*)?#|#|(?<![0-9A-Za-z_]))(?<kind>issuecomment-|discussion_r|pullrequestreview-)(?<id>[0-9]+)(?![0-9A-Za-z_])'
    $links = @(foreach ($m in [regex]::Matches($text, $rx)) {
            $here = $true
            if ($m.Groups['pr'].Success) {
                $pre = $m.Groups['pre'].Value
                if ($pre) { $rm = [regex]::Match($pre, '^(?:(?:https?://)?(?:www\.)?github\.com/)?(?<r>[^/]+/[^/]+)$', 'IgnoreCase'); $here = ($rm.Success -and (@($Repo) + @($RepoAlias | Where-Object { $_ })) -contains $rm.Groups['r'].Value) }
                if ($Pr -gt 0 -and $m.Groups['pr'].Value.TrimStart('0') -cne [string]$Pr) { $here = $false }
            }
            @{ kind = $m.Groups['kind'].Value; id = $m.Groups['id'].Value; here = $here }
        })
    $memo = @{ links = $links; rest = [regex]::Replace($text, $rx, ' ') }
    $script:replyLinkMemo[$memoKey] = $memo
    return $memo
}
# Does this reply name the ask $Id ($Kind comment | review) of PR $Pr? A link of the ask's own kind on this PR, or the bare id when it has 8 or more digits. A link to anything else is not a bare id.
function Test-ReplyNamesAsk([string]$Reply, [string]$Id, [string]$Kind = 'comment', [int]$Pr = 0) {
    if (-not $Id) { return $false }
    $rl = Get-ReplyLinks $Reply $Pr
    $want = if ($Kind -ceq 'review') { @('pullrequestreview-', 'discussion_r') } else { @('issuecomment-') }   # a review ask is a submitted review or an inline comment
    foreach ($l in $rl.links) { if ($l.here -and $l.id -ceq $Id -and $want -ccontains $l.kind) { return $true } }
    return ($Id.Length -ge 8 -and $rl.rest -match "(?<![0-9A-Za-z_])$([regex]::Escape($Id))(?![0-9A-Za-z_])")
}
# r2 (adversary 1e1ecaac:A2, A3): a reply that links something which is not an ask of this PR, and no ask of it, says what it answers, and it is none of these.
# $Known: every ask of the PR, the reminders too (a reminder names the ask before it).
function Test-ReplyNamesOther([string]$Reply, [int]$Pr, $Known = @()) {
    foreach ($l in (Get-ReplyLinks $Reply $Pr).links) { if (@($Known | Where-Object { $l.here -and [string]$_.id -ceq $l.id }).Count -eq 0) { return $true } }
    return $false
}
# r2: does a reply speak of the ask in the bus record $Text (file $Leaf)? Such an ask has no id. A reply without links does; one with links does when it links a comment the record cites, or names
# the record's file.
function Test-ReplyFitsBusAsk([string]$Reply, [int]$Pr, [string]$Text, [string]$Leaf) {
    $rl = Get-ReplyLinks $Reply $Pr
    if ($rl.links.Count -eq 0) { return $true }
    if ($Leaf -and $rl.rest -match "(?<![0-9A-Za-z_.-])$([regex]::Escape($Leaf))(?![0-9A-Za-z_-])") { return $true }
    foreach ($l in $rl.links) { if ($l.here -and $Text -match "(?<![0-9A-Za-z_])$([regex]::Escape($l.kind + $l.id))(?![0-9A-Za-z_])") { return $true } }
    return $false
}
# The replies whose time can move the edit date of ask $C when the PR has several asks: $null when no reply names any of them (the newest-ask read rules then stand unchanged); else the replies
# that name $C and those that name none of the asks (a reply that names another ask says nothing about $C).
function Get-AskReplies($C, $Asks, $Replies, [int]$Pr) {
    $named = @{}; $k = 0
    foreach ($r in @($Replies)) {
        $hit = @($Asks | Where-Object { Test-ReplyNamesAsk ([string]$r.body) ([string]$_.id) ([string]$_.kind) $Pr } | ForEach-Object { [string]$_.id })
        $named[$k] = $hit; $k++
    }
    if (@($named.Values | Where-Object { @($_).Count -gt 0 }).Count -eq 0) { return $null }
    $k = 0
    return , @(foreach ($r in @($Replies)) { if (@($named[$k]).Count -eq 0 -or @($named[$k]) -contains [string]$C.id) { $r }; $k++ })
}
# With several asks a reply after ask $C's last edit may answer another ask, so it must not spare the history read that a reply inside the edit window needs: only those are offered.
function Get-EditAnswers($C, $Replies) {
    $in = @($Replies | Where-Object { $null -ne $_.created -and $_.created -gt $C.created -and $_.created -le $C.updated })
    if ($in.Count -gt 0) { return , $in }
    return , @($Replies)
}
function Test-Reminder([string]$Body) { return ($Body -match '^\s*ADVISORY\s+follow-?up\b') }
$script:headingToThread = $false
# Fenced code blocks hold examples, not requests.
# r2 (adversary 1e1ecaac:A6): only a block that is surely hidden is taken out. A backtick fence has no backtick after it on its line; the close is of the open's own character and at least as long;
# an indented open that is never closed, or whose block holds a line indented less (the end of a list item), stays, and so does everything after it: a doubtful block is read, never skipped. An
# HTML comment that starts a line shows nothing and goes too, up to its '-->'.
function Remove-FencedBlocks([string]$Body) {
    $res = [Collections.Generic.List[string]]::new(); $ls = @($Body -split '\r\n|\r|\n'); $i = 0
    while ($i -lt $ls.Count) {
        $end = -1
        if ($ls[$i].StartsWith('<!--', [StringComparison]::Ordinal) -and $ls[$i] -notmatch '^<!---?>') {
            for ($j = $i; $j -lt $ls.Count; $j++) { $at = $ls[$j].IndexOf('-->', $(if ($j -eq $i) { 4 } else { 0 }), [StringComparison]::Ordinal); if ($at -ge 0) { $end = $j; break } }
            if ($end -ge 0) { $res.Add($ls[$end].Substring($at + 3)); $i = $end + 1; continue }
        }
        # an HTML block runs to a blank line and a fence mark inside it is no fence; <pre> and its like, and an open comment, run on past blank lines
        if ($ls[$i] -match '^ {0,3}<(?:(?<own>[!?]|(?:pre|script|style|textarea)(?![A-Za-z0-9-]))|/?[A-Za-z][A-Za-z0-9-]*(?:[\s/>]|$))') {
            $own = $Matches.ContainsKey('own'); $j = $i + 1
            while (-not $own -and $j -lt $ls.Count -and $ls[$j].Trim() -ne '') { if ($ls[$j] -match '^\s*(?:`{3,}|~{3,}|<!--|<(?:pre|script|style|textarea)\b)') { $own = $true }; $j++ }
            if ($own) { for (; $i -lt $ls.Count; $i++) { $res.Add($ls[$i]) }; break }
            for (; $i -lt $j; $i++) { $res.Add($ls[$i]) }; continue
        }
        $m = [regex]::Match($ls[$i], '^( {0,3})(?:(`{3,})[^`]*|(~{3,}).*)$')
        if ($m.Success) {
            $f = if ($m.Groups[2].Success) { $m.Groups[2].Value } else { $m.Groups[3].Value }; $ind = $m.Groups[1].Length
            for ($j = $i + 1; $j -lt $ls.Count; $j++) {
                if ($ind -gt 0 -and $ls[$j].Trim() -ne '' -and $ls[$j] -match '^( *)' -and $Matches[1].Length -lt $ind) { break }
                if ($ls[$j] -match "^ {0,3}$([regex]::Escape([string]$f[0])){$($f.Length),}[ \t]*$") { $end = $j; break }
            }
            if ($end -ge 0) { $res.Add(''); $i = $end + 1; continue }
            if ($ind -eq 0) { $res.Add(''); break }   # an open at the line start that nothing closes hides the rest
            for (; $i -lt $ls.Count; $i++) { $res.Add($ls[$i]) }; break   # after a doubtful open nothing can be told apart any more: the rest is read as it is
        }
        $res.Add($ls[$i]); $i++
    }
    return ($res -join "`n")
}
# $Asks: objects with id, created and at (the time an answer must be strictly newer than: the newest meaningful edit). $Replies: the owner ACK: / DISTINGUISH: comments. Returns the asks still open.
# A reply that names asks answers only those. A reply that names none answers an ask only when exactly one ask was open (asked before the reply, not yet answered) at its time.
function Get-OpenAsks($Asks, $Replies, [int]$Pr = 0) {
    $given = @($Asks | Where-Object { $null -ne $_ })
    # an `ADVISORY follow-up` is a reminder of an ask made before it, not a second ask ($reminder)
    $a = @($given | Where-Object { $r0 = $_; -not ($r0.reminder -and @($given | Where-Object { -not $_.reminder -and $_.created -lt $r0.created }).Count -gt 0) })   # a closed ask gets .by = the reply that answered it
    $done = [bool[]]::new($a.Count)
    foreach ($r in @($Replies | Where-Object { $null -ne $_ -and $null -ne $_.created } | Sort-Object { $_.created })) {
        $open = @(for ($i = 0; $i -lt $a.Count; $i++) { if (-not $done[$i] -and $r.created -gt $a[$i].created) { $i } })
        $named = @(for ($i = 0; $i -lt $a.Count; $i++) { if (Test-ReplyNamesAsk ([string]$r.body) ([string]$a[$i].id) ([string]$a[$i].kind) $Pr) { $i } })
        $hit = if ($named.Count -gt 0) { $named } elseif ($open.Count -eq 1 -and -not (Test-ReplyNamesOther ([string]$r.body) $Pr $given)) { $open } else { @() }   # r2: a reply that names something else closes nothing here
        foreach ($i in $hit) { if (-not $done[$i] -and $r.created -gt $a[$i].at) { $done[$i] = $true; $a[$i] | Add-Member -NotePropertyName by -NotePropertyValue $r -Force } }
    }
    return , @(for ($i = 0; $i -lt $a.Count; $i++) { if (-not $done[$i]) { $a[$i] } })
}
# The comment and review asks of one bus PR that count one by one (the bus row's own header / section / commit ask has no id and keeps the newest-ask rule). Explicit requests; on an OPEN PR also
# the thread markers and a 'Reply / Please ... ACK' request. A lane's publication comment is never an ask; a plain line that holds both words is not one of these either.
function Test-CountedAsk([string]$Body, [string]$State) {
    if ($Body -cmatch '^\s*(ACK|DISTINGUISH):' -or (Test-ThreadPublication $Body)) { return $false }
    $asks = Test-OwnerCommentAsk $Body $true
    if ($null -eq $asks) { return $false }   # a document the parser refuses is not a counted ask: the refused-document rule decides it by its time
    if ($asks) { return $true }
    if ($State -cne 'OPEN') { return $false }
    $plain = Remove-FencedBlocks $Body
    if (Test-ThreadAsk $plain) { return $true }
    return ($plain -match '(?im)\b(reply|respond|answer|please)\b[^\r\n]{0,40}\bACK\b')
}
# @{ open = the counted asks still open (newest edit dates them); unread = the edit histories that could not be read and decide the answer }. Fewer than two counted asks: nothing to add (the
# newest-ask rule of the bus row is the same rule then), and no history is read.
function Get-OpenBusAsks($Comments, $Reviews, $Replies, [string]$State, [int]$Pr = 0) {
    # the same asks the thread pass counts: the owner's counted comments, and on an OPEN PR a thread ask from any account
    $cs = @(@($Comments | Where-Object { $null -ne $_.created -and $(if ([string]::Equals(([string]$_.author).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase)) { Test-CountedAsk ([string]$_.body) $State } else { $State -ceq 'OPEN' -and (Test-ThreadAsk (Remove-FencedBlocks ([string]$_.body))) }) }))
    $rs = @(@($Reviews | Where-Object { $null -ne $_ -and $null -ne $_.created -and [string]::Equals(([string]$_.author).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase) -and (Test-CountedAsk ([string]$_.body) $State) }))
    $none = @{ open = @(); unread = @(); hit = $null }
    #   was (r1): if (($cs.Count + $rs.Count) -lt 2) { return $none }   (adversary 1e1ecaac:A3: a reply that names something else then answered the one counted ask)
    if (($cs.Count + $rs.Count) -eq 0 -or (($cs.Count + $rs.Count) -eq 1 -and @($Replies | Where-Object { $null -ne $_ -and (Get-ReplyLinks ([string]$_.body) $Pr).links.Count -gt 0 }).Count -eq 0)) { return $none }
    $hi = @(); $lo = @(); $unread = @()
    $all = @(@($cs | ForEach-Object { [pscustomobject]@{ id = [string]$_.id; kind = 'comment' } }) + @($rs | ForEach-Object { [pscustomobject]@{ id = [string]$_.id; kind = 'review' } }))
    foreach ($c in $cs) {
        $rel = Get-AskReplies $c $all $Replies $Pr
        $t = Resolve-AskEditTime $c (Get-EditAnswers $c $(if ($null -ne $rel) { $rel } else { $Replies }))
        if ($t.err) { $unread += @(@{ id = $(if ([string]$c.id) { $c.id } else { $c.node_id }); err = $t.err }) }
        $hi += [pscustomobject]@{ id = [string]$c.id; created = $c.created; at = $t.hi; src = 'comment'; kind = 'comment'; reminder = (Test-Reminder ([string]$c.body)) }
        $lo += [pscustomobject]@{ id = [string]$c.id; created = $c.created; at = $t.lo; src = 'comment'; kind = 'comment'; reminder = (Test-Reminder ([string]$c.body)) }
    }
    foreach ($v in $rs) {
        $va = [pscustomobject]@{ id = [string]$v.id; created = $v.created; at = $v.updated; src = 'review'; kind = 'review' }
        $hi += $va; $lo += $va.PSObject.Copy()
    }
    $openLo = Get-OpenAsks $lo $Replies $Pr; $openHi = Get-OpenAsks $hi $Replies $Pr
    if ($openLo.Count -gt 0) { return @{ open = @($openLo | Sort-Object { $_.at }); unread = @(); hit = $null } }
    if ($openHi.Count -gt 0) { return @{ open = @(); unread = $unread; hit = $null } }
    return @{ open = @(); unread = @(); hit = @($hi | Where-Object { $null -ne $_.by } | Sort-Object { $_.at })[-1].by }   # the reply that answered the newest ask
}

# ---------------------------------------------------------------- COS-SCAN-ASK-EDIT-HISTORY-1 r2: an edit dates the ask unless it is PROVABLY formatting-only
#   was (r1): Test-EditAskBody, ConvertTo-EditNorm (lowercased, stripped `* _ ` ~ > #` anywhere), Remove-EditListMark, $script:EditAskLineRx, Get-EditAskLines and Test-EditAddsAsk
#   (an edit counted only when a request line was not a SUBSTRING of the previous version). Keys fable + sol r1: a reworded (G12 -> G1), re-keyed (safe_mode -> safemode), un-struck (~~),
#   un-hidden (<!-- -->) or extended (a new item under an unchanged `ACK required on:` line) request read as "not added" and was answered by an older ACK. Removed; the test is inverted.
# The text with ONLY invisible whitespace forgiven: CRLF -> LF, spaces / tabs at a line end dropped, a run of spaces / tabs between two characters of one line -> one space, blank lines at the
# end dropped. Indentation, line breaks and blank lines inside the body are kept as they are (in Markdown they alone can hide or show text). Nothing else is touched: no case folding, no markup stripping.
# r3 (keys sol r2 B2, fable r2 hardening 1): the line's CONTAINER PREFIX is kept verbatim too: its indent plus every blockquote (>) or list (- + * 1. 1)) marker and the spaces / tabs after each.
# The width after a marker decides the block, as an indent does at the line start: '> [x]: #g' is a hidden link definition, '>     [x]: #g' is a visible code block (same for '- ', '1. ', '<!-- -->').
$script:EditPrefixRx = [regex]'^[ \t]*(?:(?:>|(?:[-+*]|[0-9]{1,9}[.)])(?=[ \t]|$))[ \t]*)*'
# r6 (key fable r5 B1): a line ends at CRLF, LF or a LONE CR, as in CommonMark (r5 split on CRLF / LF only, so the indent after a lone CR was folded as an inner space run). CRLF and LF are the same
# ending; a lone CR stays a CR in the result, so no line break is ever dropped and CR <-> LF is a real edit. The whitespace at a line's start is kept verbatim, also on a whitespace-only line.
function ConvertTo-EditWsNorm([string]$Text) {
    $sb = [Text.StringBuilder]::new()
    foreach ($m in [regex]::Matches(($Text -replace "`r`n", "`n"), '([^\r\n]*)(\r|\n|\z)')) {
        $ln = $m.Groups[1].Value
        $lead = [regex]::Match($ln, '^[ \t]*').Value
        $ln = $lead + ($ln.Substring($lead.Length) -replace '[ \t]+\z', '')
        $ind = $script:EditPrefixRx.Match($ln).Value
        [void]$sb.Append($ind).Append(($ln.Substring($ind.Length) -replace '[ \t]+', ' ')).Append($m.Groups[2].Value)
    }
    return ($sb.ToString() -replace '\n+\z', '')
}
# $true only when Prev -> Cur changes nothing but invisible whitespace (ordinal: case, every character, every markup sign counts). Any doubt is $false (the edit dates the ask).
# r8b (adversary pass 3c003dc2 A3, blocker): inside a code span, a code block (fenced or indented) or raw HTML (<pre>, <code>) every space is CONTENT: `^A  B$` -> `^A B$` changes the request.
# When either version may hold one (a backtick, a tilde, or a <pre> / <code> / <textarea> / <samp> / <kbd> / <tt> / <xmp> / <listing> / <plaintext> tag anywhere; or a line whose container prefix, the indent plus list / quote markers kept by ConvertTo-EditWsNorm, holds a tab
# or four spaces in a row: every indented code block), only the line endings are forgiven (CRLF = LF, blank lines at the end); every other whitespace change dates the ask. Doubt is $false.
# A tab or a long space run BETWEEN words of a prose line is still forgiven (that is the card's whitespace-only edit).
# r9 (adversary pass c69ac6ab A2, introduced major): whitespace is content OUTSIDE code too, wherever Markdown keeps it in an attribute: a pointy link destination ([x](<https://e/A  B>)),
# a link title ([x](u "A  B")), a link reference definition ([x]: <u  v> "t"), and an HTML attribute value (<a title="A  B">). Fail-closed: a version holding an inline link or image ('](')
# or a reference definition (']:'), or an HTML start tag with an attribute ('<' + a tag name + space ... '=' before the next '>'), is judged like code (line endings only). The
# '<plan or ETA>' template has no '=' and stays prose, so the card's whitespace forgiveness is kept for it.
# COS-SCAN-ASK-EDIT-HISTORY-2 r1 (adversary pass 2f96a486 A1, introduced blocker): a backslash at a line end, before optional spaces / tabs, is judged like code too. 'C:\' + two spaces + LF
# shows the backslash (the spaces make the hard break); 'C:\' + LF is a backslash hard break and hides it, so dropping those spaces changes the visible text.
# The pattern is a literal INSIDE Test-EditFormatOnly, so the function carries everything it needs (the suite's q1 / q3 rows load the function alone from this file's syntax tree).
# COS-SCAN-ASK-EDIT-HISTORY-2 r3 (adversary pass e4b4624d A2, blocker; the ROUND-TAIL's smallest fail-closed subset): ONLY CRLF = LF is forgiven, for every text. Every whitespace forgiveness
# below (space runs, line-end spaces before LF: a two-space hard break; tabs; trailing blank lines) is OFF: each pass since card -1 r5 found another Markdown shape where such whitespace is
# content (task box, math, code, link title, attribute, hard break). Re-filed as COS-SCAN-ASK-EDIT-HISTORY-3. One left-to-right CRLF -> LF replace per text, then an ordinal compare: CR CR LF
# stays CR + LF (two line endings), so removing a blank line is never forgiven. The comments above describe the retired r2 rule (removed; its text is in the base pre-image for card -3).
function Test-EditFormatOnly([string]$Prev, [string]$Cur) {
    return [string]::Equals(($Prev -replace "`r`n", "`n"), ($Cur -replace "`r`n", "`n"), [StringComparison]::Ordinal)
}
# The versions of one comment, oldest first: @{ ok; err; versions = @(@{ at; body }) }. One read per comment per scan (cached, refusals too); every doubt is ok = $false (the caller keeps the edit date).
# Cap and breaker: past -MaxEditHistoryCalls reads, or once a read in this scan has FAILED (the breaker), no further read is made; each comment so refused counts once in edits_skipped.
#   was: $script:editCache = @{}   r2 fix 1 (adversary e7c12180 A5): @{} ignores case, so node ids IC_A and IC_a shared one cached read; the cache key is now compared ordinally.
$script:editCache = [hashtable]::new([StringComparer]::Ordinal); $script:editReads = 0; $script:editBroken = $false; $script:editSkipped = 0
# r8 (key opus r7 hardening 2): $true only for a GraphQL answer that parses as JSON and whose errors array is non-empty with EVERY error of type NOT_FOUND (ordinal): GitHub's answer for a node
# id that no longer resolves (the comment was deleted or hidden between the comments read and this read). That failure belongs to this one comment, so it does not trip the breaker: the comment's
# row is still UNKNOWN (why=node-not-found) and later comments are still read. Anything else (no JSON, no errors, another error type, a timeout or a failed call without such an answer) is $false,
# and the breaker trips as before.
# Adversary pass afee60b1 A2: the SHAPE is checked, nothing is coerced. One JSON object (not an array; -NoEnumerate keeps a one-element array an array); data an object whose node is present
# and null; errors a non-empty array; every error an object with a string type equal to NOT_FOUND and a path array whose first element is the string node. Anything else is $false.
# r9 (adversary pass c69ac6ab A3, introduced major): ConvertFrom-Json is lenient: a duplicate key keeps its LAST value ("type":"RATE_LIMITED","type":"NOT_FOUND" erased an outage), /* comments */
# and trailing commas parse, and property lookup ignores case ("Data" read as data). Every edit-history answer must first pass this STRICT check: System.Text.Json JsonDocument with its default
# options (comments, trailing commas and invalid escapes refused; depth 64), then a walk of every object that refuses two names equal ignoring case, and refuses a name that equals one of the names
# this scanner reads only when case is ignored. Unknown extra fields keep passing (GitHub may add some). $true only when the text is strict JSON.
# The list of names this scanner reads is a literal inside the function, so the function carries everything it needs (the suite's q4 row loads it alone from this file's syntax tree).
# COS-SCAN-ASK-EDIT-HISTORY-2 r2 (adversary pass a40ab9b5 A11, introduced major): the bytes of an edit-history file decoded as STRICT UTF-8 (a leading UTF-8 byte order mark is dropped, as
# ReadAllText did); $null when any byte sequence is ill-formed (an invalid byte such as FF, an overlong form, an encoded surrogate, a code point above U+10FFFF, a truncated sequence).
# was: [IO.File]::ReadAllText(<file>, [Text.Encoding]::UTF8), which turned each ill-formed sequence into U+FFFD, so a broken history compared equal to a real U+FFFD in the comment.
# The function carries everything it needs (the suite's g6 row loads it alone from this file's syntax tree).
function ConvertFrom-Utf8Strict([byte[]]$Bytes) {
    if ($null -eq $Bytes) { return $null }
    $o = 0; if ($Bytes.Length -ge 3 -and $Bytes[0] -eq 0xEF -and $Bytes[1] -eq 0xBB -and $Bytes[2] -eq 0xBF) { $o = 3 }
    try { return ([Text.UTF8Encoding]::new($false, $true)).GetString($Bytes, $o, $Bytes.Length - $o) } catch { return $null }
}
# COS-SCAN-GQL-RESPONSE-SCHEMA-1 r2 fix 1 (adversary pass 4defc525 A1 siblings): a seam file that stands for a gh answer (<N>.comments.json, <N>.view.json, <N>.api.json, <N>.reviews.json)
# is read with the same STRICT UTF-8 decoder as a live answer; $null when it is not well-formed UTF-8 (was: ReadAllText(UTF8) turned an invalid byte into U+FFFD).
function Read-SeamUtf8([string]$Path) { return (ConvertFrom-Utf8Strict ([IO.File]::ReadAllBytes($Path))) }
#   was: function Test-StrictGqlJson([string]$Txt) {
# COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1 (adversary pass 2c363d1d A1 A2 A3, introduced blockers; the class every earlier pass found one more shape of: a lenient ConvertFrom-Json followed by
# field-by-field checks): -Schema names the query an answer belongs to (comments | reviews | threads | threadnode) and the answer must then match that query's ONE strict schema, walked on the
# System.Text.Json tree with EXACT (ordinal) names:
#   root: an OBJECT (an array root, even of one object, fails) whose names are data / errors / extensions only; errors absent, or a NON-EMPTY array of OBJECTS (errors [null], [] or {} fails;
#         a well-formed errors answer passes here and the caller fails the read on its errors); with no errors, data an object.
#   every object on the path the query selects carries EXACTLY the selected names: each one present (endCursor and a comment's id are the two optional names: a missing cursor on a further
#         page is already truncated, and comment rows predate the id field) and no other name ("Comments", "bodyText": fail).
#   types: hasNextPage a JSON boolean; endCursor a string or null; nodes an array of objects; id / body strings; databaseId null or an integer; author null or {login: non-empty string};
#         createdAt a real ISO-8601 UTC time; submittedAt / lastEditedAt one or null; the PR state OPEN / CLOSED / MERGED and the review state PENDING / COMMENTED / APPROVED /
#         CHANGES_REQUESTED / DISMISSED (ordinal: "PEN<U+00AD>DING" fails); a PENDING review has submittedAt null.
# -Why (a [ref]) receives the first fault as '<walker vocabulary> (graphql-schema <json path>)', e.g. 'node-field-missing lastEditedAt (graphql-schema $.data...nodes[0])', so the reasons the
# field walker printed stay the reasons printed. Without -Schema the check is the r9 one (strict JSON, no duplicate or case-variant name), which seam files of the REST shape still use.
# The function still carries everything it needs (the suite's q4 and z8 rows load it alone from this file's syntax tree).
function Test-StrictGqlJson([string]$Txt, [string]$Schema = '', $Why = $null) {
    #   was (r1): $knownNames = @('data', 'node', 'errors', ... 'diff') without 'id'   r2 (A6): the edits query selects the node id too, so 'id' is a name this scanner reads
    #   was (r4): $knownNames = @('data', 'node', 'errors', 'type', 'path', 'id', 'databaseId', 'createdAt', 'lastEditedAt', 'body', 'userContentEdits', 'totalCount', 'pageInfo', 'hasNextPage', 'nodes', 'editedAt', 'deletedAt', 'diff')
    # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1 (A1): every name any query of this scanner selects is reserved against a case variant, the connection names included ("Comments" was not).
    $knownNames = @('data', 'node', 'errors', 'type', 'path', 'id', 'databaseId', 'createdAt', 'lastEditedAt', 'body', 'userContentEdits', 'totalCount', 'pageInfo', 'hasNextPage', 'nodes', 'editedAt', 'deletedAt', 'diff',
        'extensions', 'repository', 'pullRequest', 'state', 'comments', 'reviews', 'reviewThreads', 'author', 'login', 'submittedAt', 'endCursor',
        'user', 'node_id', 'created_at', 'updated_at', 'submitted_at',   # r1 fix 1 (adversary 17ba8fb6 A4, minor): the REST-shaped seam names are reserved against case variants too
        'updatedAt', 'url',   # r6 (adversary pass 20a2d9ce A7, minor): NormalizeComments reads these two as well ("UpdatedAt" resolved as updatedAt and dated the ask; "URL" gave an id)
        'timelineItems')   # COS-SCAN-CACHE-NEVER-STORES-1 r2: the issue-comment connection's name ("TimelineItems" is refused like "Comments")
    if ($null -ne $Why) { $Why.Value = '' }
    if ([string]::IsNullOrWhiteSpace($Txt)) { return $false }
    # COS-SCAN-ASK-EDIT-HISTORY-2 r1 (adversary pass 2f96a486 A3, introduced major): a \u escape of a lone surrogate (a high one not followed at once by a low one, or a low one not right after a high
    # one) is refused, in values and names alike. ConvertFrom-Json turns it into U+FFFD, so a version holding it compared equal to one holding a real U+FFFD. Escapes are matched left to right,
    # so '\\uD800' (an escaped backslash, then text) is not an escape of a surrogate. A raw lone surrogate character is refused too.
    if ([regex]::IsMatch($Txt, '[\uD800-\uDBFF](?![\uDC00-\uDFFF])|(?<![\uD800-\uDBFF])[\uDC00-\uDFFF]')) { return $false }
    $needLowAt = -1
    foreach ($m in [regex]::Matches($Txt, '\\(?:u([0-9A-Fa-f]{4})|[^u])')) {
        $codePoint = -1; if ($m.Groups[1].Success) { $codePoint = [Convert]::ToInt32($m.Groups[1].Value, 16) }
        $isLow = ($codePoint -ge 0xDC00 -and $codePoint -le 0xDFFF)
        if ($needLowAt -ge 0) { if (-not ($isLow -and $m.Index -eq $needLowAt)) { return $false }; $needLowAt = -1; continue }
        if ($isLow) { return $false }
        if ($codePoint -ge 0xD800 -and $codePoint -le 0xDBFF) { $needLowAt = $m.Index + $m.Length }
    }
    if ($needLowAt -ge 0) { return $false }
    $doc = $null
    try { $doc = [System.Text.Json.JsonDocument]::Parse($Txt) } catch { return $false }
    try {
        $stack = [Collections.Generic.Stack[System.Text.Json.JsonElement]]::new(); $stack.Push($doc.RootElement)
        while ($stack.Count -gt 0) {
            $el = $stack.Pop()
            if ($el.ValueKind -eq [System.Text.Json.JsonValueKind]::Array) { foreach ($x in $el.EnumerateArray()) { $stack.Push($x) }; continue }
            if ($el.ValueKind -eq [System.Text.Json.JsonValueKind]::String) { [void]$el.GetString() }   # r1 (A3): every string value must decode (throws on invalid UTF-16; caught below)
            if ($el.ValueKind -ne [System.Text.Json.JsonValueKind]::Object) { continue }
            $seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
            foreach ($pr in $el.EnumerateObject()) {
                if (-not $seen.Add($pr.Name)) { return $false }   # a duplicate name, or the same name in another case
                foreach ($kn in $knownNames) { if ([string]::Equals($pr.Name, $kn, [StringComparison]::OrdinalIgnoreCase) -and -not [string]::Equals($pr.Name, $kn, [StringComparison]::Ordinal)) { return $false } }
                $stack.Push($pr.Value)
            }
        }
        #   was (r4): return $true
        if (-not $Schema) { return $true }
        # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1: the ONE schema of the query this answer belongs to (see the header above).
        $JK = [System.Text.Json.JsonValueKind]
        $isoRx = '\A[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}(?:\.[0-9]{1,7})?Z\z'
        $cmt = [ordered]@{ 'id?' = 'str'; 'databaseId' = 'int?'; 'author' = 'login?'; 'createdAt' = 'time'; 'lastEditedAt' = 'time?'; 'body' = 'str' }
        $rev = [ordered]@{ 'databaseId' = 'int?'; 'author' = 'login?'; 'state' = 'enum:PENDING,COMMENTED,APPROVED,CHANGES_REQUESTED,DISMISSED'; 'submittedAt' = 'time?'; 'lastEditedAt' = 'time?'; 'body' = 'str' }
        $conn = { param($ns) [ordered]@{ 'pageInfo' = [ordered]@{ 'hasNextPage' = 'bool'; 'endCursor?' = 'str?' }; 'nodes' = [pscustomobject]@{ ArrayOf = $ns } } }
        $prOf = { param($f, $ns, [bool]$st) $pq = [ordered]@{}; if ($st) { $pq['state'] = 'enum:OPEN,CLOSED,MERGED' }; $pq[$f] = (& $conn $ns); [ordered]@{ 'repository' = [ordered]@{ 'pullRequest' = $pq } } }
        $dataSpec = $null
        #   was: if ($Schema -ceq 'comments') { $dataSpec = & $prOf 'comments' $cmt $true }
        if ($Schema -ceq 'comments') { $dataSpec = & $prOf 'timelineItems' $cmt $true }   # CACHE-NEVER-STORES-1 r2: GqlQComments reads timelineItems (same node spec $cmt, same paging)
        elseif ($Schema -ceq 'reviews') { $dataSpec = & $prOf 'reviews' $rev $false }
        elseif ($Schema -ceq 'threads') { $dataSpec = & $prOf 'reviewThreads' ([ordered]@{ 'id' = 'str'; 'comments' = (& $conn $cmt) }) $false }
        elseif ($Schema -ceq 'threadnode') { $dataSpec = [ordered]@{ 'node' = [ordered]@{ 'comments' = (& $conn $cmt) } } }
        elseif ($Schema -ceq 'revboth') { $dataSpec = [ordered]@{ 'repository' = [ordered]@{ 'pullRequest' = [ordered]@{ 'reviews' = (& $conn $rev); 'reviewThreads' = (& $conn ([ordered]@{ 'id' = 'str'; 'comments' = (& $conn $cmt) })) } } } }   # COS-READERS-ALL-ADVISORS-1 r2
        $fault = { param([string]$w, [string]$at) if ($null -ne $Why) { $Why.Value = "$w (graphql-schema $at)" }; return $false }
        # r1 fix 1 (adversary pass 17ba8fb6 A2, introduced major): a name from the answer is printed only through $safeName (letters, digits, '_', '.', '-'; anything else '?'; at most 64), so a
        # decoded "\n" in a hostile name cannot split one UNKNOWN row into two physical lines (the header_pr= field landed on the second one).
        $safeName = { param([string]$n) $q = [regex]::Replace([string]$n, '[^A-Za-z0-9_.-]', '?'); if ($q.Length -gt 64) { $q = $q.Substring(0, 64) }; if ($q.Length -eq 0) { $q = '?' }; return $q }
        # $chk returns '' when the element matches its spec, else '<fault> (graphql-schema <path>)'. A spec is an ordered dictionary (an object with exactly these names; a trailing '?' marks an
        # optional name), a [pscustomobject] ArrayOf (an array of such objects) or a leaf type name.
        $chk = {
            param($el, $spec, [string]$path, [string]$fname)
            if ($spec -is [System.Collections.Specialized.OrderedDictionary]) {
                if ($el.ValueKind -ne $JK::Object) {
                    #   was: if (@('pageInfo', 'comments', 'reviews', 'reviewThreads') -ccontains $fname) { return "connection-shape (graphql-schema $path)" }
                    if (@('pageInfo', 'comments', 'reviews', 'reviewThreads', 'timelineItems') -ccontains $fname) { return "connection-shape (graphql-schema $path)" }   # CACHE-NEVER-STORES-1 r2
                    return "node-field-wrong-type $fname (graphql-schema $path)"
                }
                $have = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
                foreach ($pp in $el.EnumerateObject()) {
                    $sk = $null
                    foreach ($k in $spec.Keys) { if ([string]::Equals(([string]$k).TrimEnd('?'), $pp.Name, [StringComparison]::Ordinal)) { $sk = $k; break } }
                    if ($null -eq $sk) { return "node-field-unexpected $(& $safeName $pp.Name) (graphql-schema $path)" }   # r1 fix 1 (A2): never the raw name
                    [void]$have.Add($pp.Name)
                    $sub = & $chk $pp.Value $spec[$sk] "$path.$($pp.Name)" $pp.Name
                    if ($sub) { return $sub }
                }
                foreach ($k in $spec.Keys) {
                    $kk = [string]$k
                    if (-not $kk.EndsWith('?') -and -not $have.Contains($kk)) {
                        if ($kk -ceq 'hasNextPage') { return "pageInfo.hasNextPage missing or not a boolean (graphql-schema $path)" }
                        return "node-field-missing $kk (graphql-schema $path)"
                    }
                }
                # A3: a PENDING review is unsubmitted, so a submittedAt beside it is contradictory metadata (it was skipped as pending and its ask dropped)
                if ($have.Contains('state') -and $have.Contains('submittedAt')) {
                    $sv = $el.GetProperty('state'); $tv = $el.GetProperty('submittedAt')
                    if ($sv.ValueKind -eq $JK::String -and [string]::Equals($sv.GetString(), 'PENDING', [StringComparison]::Ordinal) -and $tv.ValueKind -ne $JK::Null) { return "node-pending-with-submittedAt (graphql-schema $path)" }
                }
                return ''
            }
            if ($spec -is [System.Management.Automation.PSCustomObject]) {
                if ($el.ValueKind -ne $JK::Array) { return "connection-shape (graphql-schema $path)" }
                $i = 0
                foreach ($x in $el.EnumerateArray()) {
                    if ($x.ValueKind -ne $JK::Object) { return "node-not-an-object (graphql-schema $($path)[$i])" }
                    $sub = & $chk $x $spec.ArrayOf "$($path)[$i]" $fname
                    if ($sub) { return $sub }
                    $i++
                }
                return ''
            }
            $s = [string]$spec; $vk = $el.ValueKind; $ok = $false; $w = "node-field-wrong-type $fname"
            if ($s -ceq 'str') { $ok = ($vk -eq $JK::String) }
            elseif ($s -ceq 'str?') { $ok = ($vk -eq $JK::String -or $vk -eq $JK::Null) }
            elseif ($s -ceq 'int?') { $iv = [long]0; $ok = ($vk -eq $JK::Null -or ($vk -eq $JK::Number -and $el.TryGetInt64([ref]$iv))) }
            elseif ($s -ceq 'bool') { $ok = ($vk -eq $JK::True -or $vk -eq $JK::False); if ($fname -ceq 'hasNextPage') { $w = 'pageInfo.hasNextPage missing or not a boolean' } }
            elseif ($s -ceq 'time' -or $s -ceq 'time?') {
                $w = "node-field-not-a-time $fname"
                if ($vk -eq $JK::Null) { $ok = ($s -ceq 'time?') }
                elseif ($vk -eq $JK::String) { $tx = $el.GetString(); $dt = [DateTime]::MinValue; $ok = (($tx -cmatch $isoRx) -and [DateTime]::TryParseExact($tx.Substring(0, 19), 'yyyy-MM-dd''T''HH:mm:ss', [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::None, [ref]$dt)) }
            }
            elseif ($s -ceq 'login?') {
                if ($vk -eq $JK::Null) { $ok = $true }
                elseif ($vk -eq $JK::Object) {
                    $ok = $true; $nl = 0
                    foreach ($ap in $el.EnumerateObject()) { $nl++; if (-not [string]::Equals($ap.Name, 'login', [StringComparison]::Ordinal) -or $ap.Value.ValueKind -ne $JK::String -or $ap.Value.GetString() -cnotmatch '\A[A-Za-z0-9][A-Za-z0-9_\[\]-]{0,99}\z') { $ok = $false } }   # a login is ASCII login characters only (2c363d1d A6: a soft hyphen matched the owner under -ieq)
                    if ($nl -ne 1) { $ok = $false }
                }
            }
            elseif ($s.StartsWith('enum:', [StringComparison]::Ordinal)) {
                # ORDINAL membership: -ccontains compares by culture, which ignores a soft hyphen ("PEN<U+00AD>DING" -ceq "PENDING" is true); Array.IndexOf uses the ordinal string equality
                $ok = ($vk -eq $JK::String -and ([Array]::IndexOf([string[]]($s.Substring(5) -split ','), [string]$el.GetString()) -ge 0))
                if ($vk -eq $JK::String -and -not $ok) { $w = "node-field-not-in-enum $fname" }
            }
            else { $w = "schema-spec-unknown $s" }
            if ($ok) { return '' }
            return "$w (graphql-schema $path)"
        }
        $root = $doc.RootElement
        if ($root.ValueKind -ne $JK::Object) { return (& $fault 'root-not-an-object' '$') }
        $hasErr = $false; $dataEl = $null
        foreach ($rp in $root.EnumerateObject()) {
            if ([string]::Equals($rp.Name, 'errors', [StringComparison]::Ordinal)) {
                if ($rp.Value.ValueKind -ne $JK::Array -or $rp.Value.GetArrayLength() -eq 0) { return (& $fault 'errors-not-a-non-empty-array' '$.errors') }
                foreach ($ev in $rp.Value.EnumerateArray()) { if ($ev.ValueKind -ne $JK::Object) { return (& $fault 'errors-element-not-an-object' '$.errors') } }
                $hasErr = $true
            }
            elseif ([string]::Equals($rp.Name, 'data', [StringComparison]::Ordinal)) { $dataEl = $rp.Value }
            elseif (-not [string]::Equals($rp.Name, 'extensions', [StringComparison]::Ordinal)) { return (& $fault "node-field-unexpected $(& $safeName $rp.Name)" '$') }   # r1 fix 1 (A2): never the raw name
        }
        if ($hasErr) { return $true }   # a well-formed errors answer: the caller fails the read on its errors
        if ($null -eq $dataEl) { return (& $fault 'graphql-no-data' '$') }
        if ($null -eq $dataSpec) { return (& $fault "schema-unknown $Schema" '$') }
        $res = & $chk $dataEl $dataSpec '$.data' 'data'
        if ($res) { if ($null -ne $Why) { $Why.Value = $res }; return $false }
        return $true
    } catch { return $false } finally { $doc.Dispose() }   # r1 (A3): a value or name that cannot be decoded is not strict JSON
}
function Test-GqlNodeNotFound([string]$Json) {
    if ([string]::IsNullOrWhiteSpace($Json)) { return $false }
    if (-not (Test-StrictGqlJson $Json)) { return $false }   # r9 (adversary c69ac6ab A3): strict JSON first; ConvertFrom-Json below then sees no duplicate or case-variant name
    $j = $null
    try { $j = ConvertFrom-Json -InputObject $Json -DateKind String -NoEnumerate } catch { return $false }
    if ($j -isnot [pscustomobject] -or -not $j.PSObject.Properties['errors'] -or -not $j.PSObject.Properties['data']) { return $false }
    if ($j.data -isnot [pscustomobject] -or -not $j.data.PSObject.Properties['node'] -or $null -ne $j.data.node) { return $false }
    if ($j.errors -isnot [array] -or $j.errors.Count -eq 0) { return $false }
    foreach ($er in $j.errors) {
        if ($er -isnot [pscustomobject] -or -not $er.PSObject.Properties['type'] -or $er.type -isnot [string] -or -not [string]::Equals($er.type, 'NOT_FOUND', [StringComparison]::Ordinal)) { return $false }
        if (-not $er.PSObject.Properties['path'] -or $er.path -isnot [array] -or $er.path.Count -ne 1 -or $er.path[0] -isnot [string] -or -not [string]::Equals($er.path[0], 'node', [StringComparison]::Ordinal)) { return $false }
    }
    return $true
}
# r8b (adversary pass 12ac4bd3 A2): one strict parser for an edit-history answer, used by the seam and the live read alike. The answer must be ONE JSON object (-NoEnumerate: a root array, even
# of one object, is refused, never unwrapped) with NO errors key at all (errors:[null] or errors:[false] is not "no errors"), and a data OBJECT that has a node key. Returns @{ ok; node; err }.
# r2 fix 1 (adversary pass e7c12180 A3, introduced blocker): -NeedId $true (every LIVE read: the edits query selects id) makes an answer without the node's id a broken answer.
# The -FixtureDir / -GhDataDir seam passes $true only for a comment that has no numeric id (it is bound by the node id alone).
function ConvertFrom-GqlEditAnswer([string]$Txt, [bool]$NeedId = $false) {
    $no = @{ ok = $false; node = $null; err = 'read-failed' }
    if ([string]::IsNullOrWhiteSpace($Txt) -or $Txt.Trim() -ceq 'FAIL') { return $no }
    if (-not (Test-StrictGqlJson $Txt)) { return $no }   # r9 (adversary c69ac6ab A3): duplicate / case-variant names, comments and trailing commas are a failed read
    $j = $null
    try { $j = ConvertFrom-Json -InputObject $Txt -DateKind String -NoEnumerate } catch { return $no }
    if ($j -isnot [pscustomobject] -or $j.PSObject.Properties['errors'] -or -not $j.PSObject.Properties['data']) { return $no }
    if ($j.data -isnot [pscustomobject] -or -not $j.data.PSObject.Properties['node']) { return $no }
    # r9 (adversary pass c69ac6ab A4, introduced major): with no errors key, a null node or a null userContentEdits is NOT "this comment has no history": GitHub answers a node id that does not
    # resolve with a NOT_FOUND error (handled by Test-GqlNodeNotFound), so a bare null is a broken answer: a failed read, and the breaker trips. was (r8b): any node value, null included, was ok.
    if ($j.data.node -isnot [pscustomobject]) { return $no }
    #   was (r9): if ($j.data.node.PSObject.Properties['userContentEdits'] -and $null -eq $j.data.node.userContentEdits) { return $no }
    # COS-SCAN-ASK-EDIT-HISTORY-2 r1 (adversary pass 2f96a486 A4, introduced major): the history connection must be present and an OBJECT whose pageInfo is an object, whose nodes is an array and whose
    # totalCount is a JSON integer. Anything else (false, 1, '', [], an omitted key) is a broken answer: a failed read, and the breaker trips (r9 refused only an explicit null here, and the rest
    # surfaced later in Read-EditVersions as shape-* after the breaker decision).
    #   was (r1): $u = if ($j.data.node.PSObject.Properties['userContentEdits']) { $j.data.node.userContentEdits } else { $null }
    # r2 fix 1 (adversary pass e7c12180 A2, introduced major): an if-EXPRESSION unrolls a one-element array, so userContentEdits [ {connection} ] passed as the connection. A plain assignment keeps it.
    $u = $null; if ($j.data.node.PSObject.Properties['userContentEdits']) { $u = $j.data.node.userContentEdits }
    if ($u -isnot [pscustomobject]) { return $no }
    if (-not $u.PSObject.Properties['pageInfo'] -or $u.pageInfo -isnot [pscustomobject] -or -not $u.PSObject.Properties['nodes'] -or $u.nodes -isnot [array]) { return $no }
    if (-not $u.PSObject.Properties['totalCount'] -or -not ($u.totalCount -is [int] -or $u.totalCount -is [long])) { return $no }
    # COS-SCAN-ASK-EDIT-HISTORY-2 r1 (adversary pass 145dd49e A8, introduced major, a sibling of A4): pageInfo must carry a JSON boolean hasNextPage, and every element of nodes must be an object.
    # Anything else ({}, null, 'false', 0, a null or scalar version) is a broken answer here, before the breaker decision (Read-EditVersions keeps its own checks).
    if (-not $u.pageInfo.PSObject.Properties['hasNextPage'] -or $u.pageInfo.hasNextPage -isnot [bool]) { return $no }
    foreach ($vn in $u.nodes) { if ($vn -isnot [pscustomobject]) { return $no } }
    # COS-SCAN-ASK-EDIT-HISTORY-2 r2 (adversary pass a40ab9b5 A9, introduced major, a sibling of A4 / A8): EVERY field the edits query selects is checked here for presence and JSON type, before
    # the breaker decision (r1 checked them only in Read-EditVersions, after it, so a broken answer was a proof failure of one comment and later comments were still read):
    #   node: id absent or a string; databaseId an integer or null (GitHub's Int is nullable: A6); createdAt an ISO-8601 UTC string; lastEditedAt one or null; body a string.
    #   each version: editedAt an ISO-8601 UTC string; deletedAt one or null; diff a string or null.
    #   totalCount: equal to the number of versions when hasNextPage is false, larger when it is true (a contradiction is broken; a coherent truncation is a proof failure later).
    # A schema-valid answer that proves nothing (another comment, other times, a deleted version, a truncated list) still fails in Read-EditVersions for that comment alone.
    $isoRx = '^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}(?:\.[0-9]{1,7})?Z\z'
    $nd0 = $j.data.node
    if ($nd0.PSObject.Properties['id'] -and $nd0.id -isnot [string]) { return $no }
    if (-not $nd0.PSObject.Properties['databaseId'] -or -not ($null -eq $nd0.databaseId -or $nd0.databaseId -is [int] -or $nd0.databaseId -is [long])) { return $no }
    if (-not $nd0.PSObject.Properties['createdAt'] -or $nd0.createdAt -isnot [string] -or $nd0.createdAt -cnotmatch $isoRx) { return $no }
    if (-not $nd0.PSObject.Properties['lastEditedAt'] -or -not ($null -eq $nd0.lastEditedAt -or ($nd0.lastEditedAt -is [string] -and $nd0.lastEditedAt -cmatch $isoRx))) { return $no }
    if (-not $nd0.PSObject.Properties['body'] -or $nd0.body -isnot [string]) { return $no }
    foreach ($vn in $u.nodes) {
        if (-not $vn.PSObject.Properties['editedAt'] -or $vn.editedAt -isnot [string] -or $vn.editedAt -cnotmatch $isoRx) { return $no }
        if (-not $vn.PSObject.Properties['deletedAt'] -or -not ($null -eq $vn.deletedAt -or ($vn.deletedAt -is [string] -and $vn.deletedAt -cmatch $isoRx))) { return $no }
        if (-not $vn.PSObject.Properties['diff'] -or -not ($null -eq $vn.diff -or $vn.diff -is [string])) { return $no }
    }
    $nVer = @($u.nodes).Count
    if ($u.pageInfo.hasNextPage) { if ([long]$u.totalCount -le $nVer) { return $no } } elseif ([long]$u.totalCount -ne $nVer) { return $no }
    if ($NeedId -and -not $nd0.PSObject.Properties['id']) { return $no }   # r2 fix 1 (A3)
    # r2 fix 1 (adversary pass e7c12180 A4, introduced major): every time must also be a REAL calendar time (2026-02-30T13:00:00Z matched the pattern), and totalCount a GraphQL Int (0..2^31-1).
    $isDate = { param($s) $dt = [DateTime]::MinValue; return (($s -is [string]) -and ($s -cmatch $isoRx) -and [DateTime]::TryParseExact($s.Substring(0, 19), 'yyyy-MM-dd''T''HH:mm:ss', [Globalization.CultureInfo]::InvariantCulture, [Globalization.DateTimeStyles]::None, [ref]$dt)) }
    if (-not (& $isDate $nd0.createdAt)) { return $no }
    if ($null -ne $nd0.lastEditedAt -and -not (& $isDate $nd0.lastEditedAt)) { return $no }
    foreach ($vn in $u.nodes) { if (-not (& $isDate $vn.editedAt)) { return $no }; if ($null -ne $vn.deletedAt -and -not (& $isDate $vn.deletedAt)) { return $no } }
    if ([long]$u.totalCount -lt 0 -or [long]$u.totalCount -gt [int]::MaxValue) { return $no }
    return @{ ok = $true; node = $j.data.node; err = '' }
}
# r9 (adversary pass c69ac6ab A5, introduced major): the cache keeps the READ (the parsed node, or the refusal), never a proof. Read-EditVersions binds the node to EACH snapshot of the comment it is
# asked about (created, edited time, body), so a second row of the same comment id (another updated time or body) is checked again and is untrusted when the history does not match it.
# was (r8b): the cache held Read-EditVersions' verdict for the FIRST snapshot and returned it for every later one.
function Get-CommentEditVersions($C) {
    $h = Get-CommentEditRead $C
    if ($h.ok) { return (Read-EditVersions $C $h.node) }
    return $h
}
#   was (r1): $key = [string]$C.id; if (-not $key) { return @{ ok = $false; err = 'no-comment-id' } }   (the cache key and the seam file name)
# COS-SCAN-ASK-EDIT-HISTORY-2 r2 (adversary pass a40ab9b5 A6, introduced major): a comment whose databaseId is null (GitHub's Int is nullable) but that carries its GraphQL node id is read by
# that node id: the cache key is 'node:<node id>' (never equal to a numeric id key) and the seam file is <node id>.edits.json (a node id of letters, digits, '_' and '-' only; any other
# text has no seam file). Read-EditVersions then binds the history to the node id (its id field) and to databaseId null. With neither id the row stays UNKNOWN why=no-comment-id.
function Get-CommentEditRead($C) {
    $fileKey = [string]$C.id; $key = $fileKey
    if (-not $fileKey -and [string]$C.node_id) { $fileKey = [string]$C.node_id; $key = "node:$fileKey" }
    if (-not $fileKey) { return @{ ok = $false; err = 'no-comment-id' } }
    # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1 (adversary pass 2c363d1d A10, introduced major): ONE cache entry per comment node. A comment that carries a node id is cached by it whatever its databaseId
    # (was: key 41 for one row and node:<id> for another row of the same node, so the node was read twice and the cap then refused a third, readable comment). The live read asks by the node
    # id, so that is the identity of the read; Read-EditVersions still binds the cached node to each row (a row whose databaseId differs is refused, never trusted).
    if ([string]$C.node_id) { $key = "node:$([string]$C.node_id)" }
    if ($script:editCache.ContainsKey($key)) { return $script:editCache[$key] }
    $txt = $null; $node = $null
    $seam = ($FixtureDir -or $GhDataDir)
    if ($seam) {
        $sd = if ($FixtureDir) { $FixtureDir } else { $GhDataDir }
        if ($fileKey -cnotmatch '\A[A-Za-z0-9_-]{1,200}\z') { return @{ ok = $false; err = 'seam-absent' } }
        $sf = Join-Path $sd "$fileKey.edits.json"
        if (-not (Test-Path -LiteralPath $sf)) { return @{ ok = $false; err = 'seam-absent' } }
    } elseif (-not $C.node_id) { return @{ ok = $false; err = 'no-node-id' } }
    if ($script:editBroken -or $script:editReads -ge $MaxEditHistoryCalls) {
        $script:editSkipped++
        $script:editCache[$key] = @{ ok = $false; err = $(if ($script:editBroken) { 'breaker' } else { 'cap' }) }
        return $script:editCache[$key]
    }
    $script:editReads++
    if ($seam) {
        #   was (r1): $txt = [IO.File]::ReadAllText($sf, [Text.Encoding]::UTF8)
        $txt = ConvertFrom-Utf8Strict ([IO.File]::ReadAllBytes($sf))   # r2 (A11): strict UTF-8; an ill-formed byte is a broken answer (the breaker trips)
        if ($null -eq $txt) { $script:editBroken = $true; $script:editCache[$key] = @{ ok = $false; err = 'read-failed' }; return $script:editCache[$key] }
        #   r8 was: ConvertFrom-Json without -NoEnumerate (a root array was unwrapped) and errors judged by truthiness (errors:[null] passed); r8b: ConvertFrom-GqlEditAnswer
        $pa = ConvertFrom-GqlEditAnswer $txt (-not [string]$C.id)   # r2 fix 1 (A3): a node-id-only comment's seam answer must carry the id
        if (-not $pa.ok) {
            if (Test-GqlNodeNotFound $txt) { $script:editCache[$key] = @{ ok = $false; err = 'node-not-found' }; return $script:editCache[$key] }   # r8: this comment only; the breaker stays off
            $script:editBroken = $true
            $script:editCache[$key] = @{ ok = $false; err = 'read-failed' }; return $script:editCache[$key]
        }
        $node = $pa.node
    } else {
        $res = Invoke-Gql 'edits' $script:GqlQEdits @{ id = [string]$C.node_id }
        if (-not $res.ok -and (Test-GqlNodeNotFound ([string]$res.raw))) { $script:editCache[$key] = @{ ok = $false; err = 'node-not-found' }; return $script:editCache[$key] }   # r8: this comment only; no breaker
        if (-not $res.ok) { $script:editBroken = $true; $script:editCache[$key] = @{ ok = $false; err = $res.err }; return $script:editCache[$key] }
        $pa = ConvertFrom-GqlEditAnswer ([string]$res.raw) $true   # r2 fix 1 (A3): a live answer must carry the node id the query selects   # r8b: the same strict parser as the seam (gh exit 0 with an errors key or a root array is still a failed read)
        if (-not $pa.ok) {
            if (Test-GqlNodeNotFound ([string]$res.raw)) { $script:editCache[$key] = @{ ok = $false; err = 'node-not-found' }; return $script:editCache[$key] }
            $script:editBroken = $true; $script:editCache[$key] = @{ ok = $false; err = 'graphql-answer-shape' }; return $script:editCache[$key]
        }
        $node = $pa.node
    }
    #   was (r8b): $script:editCache[$key] = (Read-EditVersions $C $node); return $script:editCache[$key]
    $script:editCache[$key] = @{ ok = $true; err = ''; node = $node }   # r9 (A5): the read is cached; the caller binds it to its own snapshot
    return $script:editCache[$key]
}
# Every field is checked for PRESENCE and TYPE, not coerced: a missing or null hasNextPage / totalCount is an incomplete shape (keys sol r1), never "false" / "0".
function Read-EditVersions($C, $Node) {
    $bad = { param([string]$w) return @{ ok = $false; err = $w } }
    if ($null -eq $Node) { return (& $bad 'no-history') }
    foreach ($p in @('databaseId', 'createdAt', 'lastEditedAt', 'body', 'userContentEdits')) { if (-not $Node.PSObject.Properties[$p]) { return (& $bad "shape-$p") } }
    # r6 (adversary A1): texts and ids are bound by EXACT characters. -cne compares by culture and ignores a soft hyphen (U+00AD), so a history of another text was trusted.
    $same = { param([string]$x, [string]$y) return [string]::Equals($x, $y, [StringComparison]::Ordinal) }
    # COS-SCAN-ASK-EDIT-HISTORY-2 r2 (adversary pass a40ab9b5 A6): a history that names a node id must name THIS comment's node id; a comment with no numeric id (databaseId null) is bound by
    # the node id alone, so its history must carry that id and say databaseId null. A comment with a numeric id is bound as before (and by the node id too when the history names one).
    if ($Node.PSObject.Properties['id'] -and ($Node.id -isnot [string] -or -not (& $same $Node.id ([string]$C.node_id)))) { return (& $bad 'other-comment') }
    if (-not [string]$C.id) {
        if (-not $Node.PSObject.Properties['id'] -or -not [string]$C.node_id) { return (& $bad 'shape-id') }
        if ($null -ne $Node.databaseId) { return (& $bad 'other-comment') }
    } else {
    #   (r1, unchanged below for a comment with a numeric id)
    if (-not (& $same ([string]$Node.databaseId) ([string]$C.id))) { return (& $bad 'other-comment') }
    # r8b (adversary 12ac4bd3 A2): and the TYPES, nothing coerced: databaseId a JSON integer, the two times JSON strings ([string] of an array [9901] is "9901", so the compare above passed it).
    if (-not ($Node.databaseId -is [int] -or $Node.databaseId -is [long])) { return (& $bad 'shape-databaseId') }
    }
    # COS-SCAN-ASK-EDIT-HISTORY-2 r1 (adversary pass 2f96a486 A5, introduced major): every time in the answer must be GitHub's ISO-8601 UTC form (2026-10-16T13:00:00Z, optional fraction).
    # ToUtc alone also reads '10/16/2026 1:00 PM', so an out-of-schema text could prove the timeline. The pattern is a literal here (the suite loads this function alone).
    $isoRx = '^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}(?:\.[0-9]{1,7})?Z\z'
    if ($Node.createdAt -isnot [string] -or $Node.lastEditedAt -isnot [string] -or $Node.createdAt -cnotmatch $isoRx -or $Node.lastEditedAt -cnotmatch $isoRx) { return (& $bad 'shape-time') }
    $nCreated = ToUtc $Node.createdAt; $nEdited = ToUtc $Node.lastEditedAt
    if ($null -eq $nCreated -or $nCreated -ne $C.created -or $null -eq $nEdited -or $nEdited -ne $C.updated) { return (& $bad 'times-differ') }   # edited again since the comments read, or another comment
    if ($Node.body -isnot [string]) { return (& $bad 'shape-body') }
    $nBody = $Node.body -replace "`r`n", "`n"
    if (-not (& $same $nBody (([string]$C.body) -replace "`r`n", "`n"))) { return (& $bad 'body-differs') }
    $u = $Node.userContentEdits
    if ($null -eq $u) { return (& $bad 'no-history') }
    foreach ($p in @('totalCount', 'pageInfo', 'nodes')) { if (-not $u.PSObject.Properties[$p]) { return (& $bad "shape-$p") } }
    $pi = $u.pageInfo
    if ($null -eq $pi -or -not $pi.PSObject.Properties['hasNextPage'] -or $pi.hasNextPage -isnot [bool]) { return (& $bad 'shape-hasNextPage') }   # missing / null / not a boolean = completeness unknown
    if ($pi.hasNextPage) { return (& $bad 'truncated') }
    $tc = $u.totalCount
    if (-not ($tc -is [int] -or $tc -is [long])) { return (& $bad 'shape-totalCount') }
    if ($u.nodes -isnot [array]) { return (& $bad 'shape-nodes') }
    $nodes = @($u.nodes)
    if ([long]$tc -ne $nodes.Count -or $nodes.Count -lt 2 -or $nodes.Count -gt 20) { return (& $bad 'truncated') }
    $vs = [Collections.Generic.List[object]]::new()
    for ($i = $nodes.Count - 1; $i -ge 0; $i--) {   # the API lists the newest version first
        $e = $nodes[$i]
        if ($null -eq $e -or -not $e.PSObject.Properties['editedAt'] -or -not $e.PSObject.Properties['deletedAt'] -or -not $e.PSObject.Properties['diff']) { return (& $bad 'shape-version') }
        if ($null -ne $e.deletedAt -or $e.diff -isnot [string]) { return (& $bad 'version-missing') }
        if ($e.editedAt -isnot [string] -or $e.editedAt -cnotmatch $isoRx) { return (& $bad 'version-time') }   # r1 (A5): ISO-8601 UTC only   # r8b (adversary 12ac4bd3 A2): a JSON string, never an array coerced to one
        $at = ToUtc $e.editedAt
        if ($null -eq $at) { return (& $bad 'version-time') }
        if ($vs.Count -gt 0 -and $at -lt $vs[$vs.Count - 1].at) { return (& $bad 'version-order') }
        # r8 (key opus r7 blocker): the version text is kept AS WRITTEN. ConvertTo-EditWsNorm is its one line-ending normaliser; r7 replaced CRLF by LF here too, so CR CR LF (two endings)
        #   became CRLF here and one LF there, and an edit that removed a blank line was formatting-only. was: $vs.Add(@{ at = $at; body = ($e.diff -replace "`r`n", "`n") })
        $vs.Add(@{ at = $at; body = [string]$e.diff })
    }
    if ($vs[0].at -ne $C.created) { return (& $bad 'oldest-not-original') }
    # the newest version and the node body are compared with CRLF = LF applied ONCE to each (as $nBody above); the stored text stays as written
    if ($vs[$vs.Count - 1].at -ne $C.updated -or -not (& $same ($vs[$vs.Count - 1].body -replace "`r`n", "`n") $nBody)) { return (& $bad 'newest-not-current') }
    return @{ ok = $true; err = ''; versions = $vs }
}
# When an edited ask comment asks from: @{ lo; hi; err }. $Answers = the owner ACK: / DISTINGUISH: comments the row could be answered by. The history is read only when an answer was created after the
# comment and at or before its edit (else the edit date changes no verdict). Trusted history: the newest version whose step from the version before it is NOT formatting-only dates the ask; the created
# time only when every step is formatting-only; lo = hi = that time, err = ''.
# r6 (key sol r5 B1, hub ruling 1): a history that was needed and could NOT be read or trusted (failed call, partial page, bad json, wrong shape, breaker, cap, no node id) leaves the time open:
# lo = created (every edit formatting-only), hi = the last edit, err = why. The caller prints UNKNOWN when lo and hi give different verdicts (r5 printed UNANSWERED dated by the edit, unknown=0).
# -MaxEditHistoryCalls 0 turns the reads off by request, which is not a failed read: the edit dates the ask (lo = hi = updated, the SG-10 rule).
# r9 (adversary pass c69ac6ab A6, introduced major): $Later = the newest time at which ANOTHER ask of the same row is proven without any history read (an owner ask comment's created time, an owner
# review ask's updated time, the newest bus commit that dates the file), or $null. The row's ask time is the newest ask, so when $Later is strictly after this comment's last edit, this comment's
# history cannot move the row's lo or hi bound: it is not read (no cap spent, no breaker tripped), and lo = hi = its edit time, which the later ask outranks either way.
# r2 fix 2 (adversary pass 28253086 A1, introduced major): $Floor = the newest ask time of the row that is proven WITHOUT a history read (a header / section ask, another owner ask comment's created
# time, an owner review ask, the bus commit, the newest thread ask's created time), or $null. The row's ask time is never earlier than $Floor and an answer must be newer than the ask, so an answer
# at or before $Floor answers nothing whichever version asked: only answers newer than both this comment's created time and $Floor can make its history matter.
function Resolve-AskEditTime($C, $Answers, $Later = $null, $Floor = $null) {
    $known = { param($t) return @{ lo = $t; hi = $t; err = '' } }
    if ($null -eq $C.created -or $null -eq $C.updated -or $C.updated -le $C.created) { return (& $known $C.updated) }
    #   was (r1): if (@($Answers | Where-Object { $null -ne $_.created -and $_.created -gt $C.created -and $_.created -le $C.updated }).Count -eq 0) { return (& $known $C.updated) }
    if (@($Answers | Where-Object { $null -ne $_.created -and $_.created -gt $C.created -and $_.created -le $C.updated }).Count -eq 0) { return (& $known $C.updated) }
    # COS-SCAN-ASK-EDIT-HISTORY-2 r3 (adversary pass e4b4624d A3, introduced major): reads OFF by request is checked BEFORE the floor branch, so -MaxEditHistoryCalls 0 dates the ask by its
    # edit (SG-10) whatever the floor is (r2 returned the floor branch's lo = created first and the row was dated by the floor, its deadline early).
    if ($MaxEditHistoryCalls -eq 0) { return (& $known $C.updated) }
    # r2 fix 2 (A1): answers exist inside the edit window but none is newer than the proven floor: no read, and the plain bounds lo = created, hi = last edit (no error), so the row is still
    # dated by its newest PROVEN ask (suite x1) and a proven thread ask beside it is still judged on its own (x3). (A first try returned lo = hi = last edit and over-dated x1.)
    # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r2 (adversary pass 17ba8fb6 A1, DISTINGUISH; suite row w5): this branch's output equals the hub-ruled output for an unread history (r6 ruling 1:
    # the row is dated by its newest PROVEN ask, which is unanswered, so its deadline is a real one and never later than the proven ask's own). Dating by the unproved edit instead
    # reopens e4b4624d A1 (x1, E9 f7g); reading the history reopens 28253086 A1 (n1). Verdict and exit code are the same either way.
    if ($null -ne $Floor -and @($Answers | Where-Object { $null -ne $_.created -and $_.created -gt $C.created -and $_.created -le $C.updated -and $_.created -gt $Floor }).Count -eq 0) { return @{ lo = $C.created; hi = $C.updated; err = '' } }
    # r8b (adversary pass 3c003dc2 A2): an answer NEWER than the last edit answers this comment whichever version asked, so its history changes no verdict: no read, no budget, no breaker.
    if (@($Answers | Where-Object { $null -ne $_.created -and $_.created -gt $C.updated }).Count -gt 0) { return (& $known $C.updated) }
    #   was (r9): if ($null -ne $Later -and $Later -gt $C.updated) { ... }   (strictly after: an ask proven AT the edit time still spent a read)
    if ($null -ne $Later -and $Later -ge $C.updated) { return (& $known $C.updated) }   # r9 (A6) + COS-SCAN-ASK-EDIT-HISTORY-2 r1 (adversary 145dd49e A7): a proven ask at or after the edit settles the row's ask time; this history decides nothing
    #   was (r8b..r2): if ($MaxEditHistoryCalls -eq 0) { return (& $known $C.updated) } here, below the floor branch (r3: moved up, A3)
    $h = Get-CommentEditVersions $C
    if (-not $h.ok -and $h.err -ceq 'seam-absent') { return (& $known $C.updated) }   # test seams only: no <id>.edits.json = the history read is not exercised (as with the other seams), so the edit dates the ask; a live scan never gets here
    if (-not $h.ok) { return @{ lo = $C.created; hi = $C.updated; err = "$(if ($h.err) { $h.err } else { 'no-diagnostic' })" } }
    $vs = $h.versions
    $t = $C.created
    for ($k = 1; $k -lt $vs.Count; $k++) { if (-not (Test-EditFormatOnly $vs[$k - 1].body $vs[$k].body)) { $t = $vs[$k].at } }
    return (& $known $t)
}
# The stated reason of an UNKNOWN row whose verdict hangs on unreadable histories: 'edit-history-unreadable comment=<id>[,<id>...] why=<first error>'. The error is one line of plain characters and carries
# no '=' (consumers match pr=<n> / header_pr=<n> tokens on UNKNOWN rows).
function Format-EditUnread($Unread) {
    $why = ((([string]$Unread[0].err) -replace '[^\x21-\x7E]+', ' ') -replace '=', ':').Trim()
    if ($why.Length -gt 120) { $why = $why.Substring(0, 120) }
    #   was (r1): return "edit-history-unreadable comment=$(@($Unread | ForEach-Object { $_.id }) -join ',') why=$why"
    # r2 (A6): an id may now be a GraphQL node id; any character outside letters, digits, '_' and '-' (a legacy base64 id can hold '=', '+', '/') is written as '_', so the token stays one word with no '='.
    return "edit-history-unreadable comment=$(@($Unread | ForEach-Object { ([string]$_.id) -replace '[^A-Za-z0-9_-]', '_' }) -join ',') why=$why"
}

# MERGE-GATE-TIP-LEGS-1 r2: when a bus file has no reviewed_utc, its bus commit time stands in as the ask time. $null = unknown (the row stays UNKNOWN).
function Get-FeedbackCommitTime($Entry) {
    if ($FixtureDir) {
        $cf = Join-Path $FixtureDir "$($Entry.pr).committed.txt"
        if (Test-Path -LiteralPath $cf) { return (ToUtc ([IO.File]::ReadAllText($cf))) }
        return $null
    }
    if (-not $Entry.ContainsKey('path') -or -not $Entry.path) { return $null }
    #   was (r1): $lg = BusGit @('log', '-1', '--format=%cI', $Ref, '--', $Entry.path)
    #   was (r2): $lg = BusGit @('log', '-1', '--format=%cI', $script:busPin, '--', $Entry.path)
    $lg = BusGit @('log', '-1', '--format=%cI', $script:busPin, '--', ":(literal)$($Entry.path)")   # r3 (B5 sibling): a path holding * ? [ or a leading : names only itself; r2 (H3): the pin
    if (-not $lg.ok -or -not $lg.out.Trim()) { return $null }
    return (ToUtc $lg.out.Trim())
}

# COS-SCAN-UNDATED-ASK-1 r1b: the commit time of the NEWEST bus commit that changed this PR's file. Returns @{ state = 'ok' | 'skip' | 'unreadable'; when }.
# skip = fixture seam not exercised (no <N>.latest-committed.txt); unreadable = the git call failed / printed nothing / the seam holds no time (the caller turns that into UNKNOWN).
function Get-FeedbackLatestCommitTime($Entry) {
    if ($FixtureDir) {
        $lf = Join-Path $FixtureDir "$($Entry.pr).latest-committed.txt"
        if (-not (Test-Path -LiteralPath $lf)) { return @{ state = 'skip'; when = $null } }
        $t = ToUtc ([IO.File]::ReadAllText($lf))
        if ($null -eq $t) { return @{ state = 'unreadable'; when = $null } }
        return @{ state = 'ok'; when = $t }
    }
    if (-not $Entry.ContainsKey('path') -or -not $Entry.path) { return @{ state = 'unreadable'; when = $null } }
    #   was (r1): $lg = BusGit @('log', '-1', '--format=%cI', $Ref, '--', $Entry.path)
    #   was (r2): $lg = BusGit @('log', '-1', '--format=%cI', $script:busPin, '--', $Entry.path)
    $lg = BusGit @('log', '-1', '--format=%cI', $script:busPin, '--', ":(literal)$($Entry.path)")   # r3 (B5 sibling): a path holding * ? [ or a leading : names only itself; r2 (H3): the pin
    if (-not $lg.ok -or -not $lg.out.Trim()) { return @{ state = 'unreadable'; when = $null } }
    $t = ToUtc $lg.out.Trim()
    if ($null -eq $t) { return @{ state = 'unreadable'; when = $null } }
    return @{ state = 'ok'; when = $t }
}

# COS-SCAN-LATEST-ASK-1 r1: a later ask inside the same bus file. A heading carrying a UTC stamp (`## Iverson single-model verification (2026-10-16T15:49Z, ...)`) opens a section that runs to the next
# heading of the same or a higher level (sub-headings belong to it); when that section's text holds an ACK request (HasAskText, same -ExplicitOnly rule as the file) the stamp is an ask time.
# $Text is the WHOLE document (for a bus file, header block included); $Headings is HasAskText -HeadingsOnly of that same text (read here when not passed).
function Get-StampedAskTimes([string]$Text, [bool]$ExplicitOnly, $Headings = $null) {
    $times = [Collections.Generic.List[object]]::new()
    # COS-SCAN-GROK-ASK-HEADER-R17-FIXTURES-1 (adversary 6cc2fac5:A1, A3; 3db707c6:A1, A4, A5): the section headings are the text's top-level ATX headings from HasAskText -HeadingsOnly (the
    # reader the Grok rule uses), so a heading inside a fence (or a quote, list item or HTML block) neither opens nor ends a section, a heading indented one to three spaces does both, and
    # the stamp is read from the heading's RENDERED text (a link destination never dates an ask). A stamp too late to carry a 24 h deadline is no ask time. Was: every line matching
    # '^(#{1,6})\s+(.*)$' opened a section (stamp from the raw text) and every '^(#{1,6})\s' line ended one, fenced or not; a 1-3 space indent did neither.
    # A section asks when one of its own headings is a Grok ask in the whole document's list, or when its raw text (line ends kept as they are) meets a text rule. It is never parsed on
    # its own: it would lose the link references defined outside it (adversary 414aa1cd:A2).
    $parts = [regex]::Split($Text, '(\r\n|\r|\n)')   # line, line end, line, line end, ..., line: line n is $parts[2n]
    $heads = $Headings
    if ($null -eq $heads) { $heads = HasAskText $Text -HeadingsOnly }   # a List (returned whole, never unrolled; @() here would wrap it in a one-element array)
    if ($null -eq $heads) { return , $times }   # the parser refuses the document: no known section
    for ($h = 0; $h -lt $heads.Count; $h++) {
        $i = $heads[$h].line
        $when = $null   # the heading's first USABLE stamp: one that is no date, or has no +24 h, never hides the next one (adversary 465a382d:A3)
        foreach ($sm in [regex]::Matches([string]$heads[$h].text, '(?<![\w\p{M}])(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}(?::\d{2})?)Z(?![\w\p{M}])')) {   # not \b: it does not see a spacing or enclosing mark (adversary b83666c0:A2)
            $when = ToUtc ($sm.Groups[1].Value + 'Z')
            if ($null -ne $when) { try { $null = $when.AddHours(24); break } catch { $when = $null } }
        }
        if ($null -eq $when) { continue }
        $level = $heads[$h].level
        $last = $parts.Count - 1; $asks = $heads[$h].grok
        for ($q = $h + 1; $q -lt $heads.Count; $q++) {
            if ($heads[$q].level -le $level) { $last = 2 * $heads[$q].line - 1; break }
            if ($heads[$q].grok) { $asks = $true }
        }
        if ($asks -or (HasAskText ($parts[(2 * $i)..$last] -join '') -ExplicitOnly:$ExplicitOnly -Headings @())) { $times.Add($when) }
    }
    return , $times
}

# COS-SCAN-GQL-RESPONSE-SCHEMA-1 r5 (key sol r4 blocker; defect class "a reader drops or coerces a malformed element"): one comment / review row of a REST-shaped array (a seam file, a
# -GhDataDir answer or the live rows) must be a JSON object whose fields the parser reads are of their JSON type. Was: a null element was skipped (reviews [null] read as "no reviews", so
# an open ask was ANSWERED, exit 0) and an array or number field was coerced by [string] (body ["ACK: x"] answered; a review state ["PENDING"] dropped the review). A row that fails
# here is `bad`, and every caller turns a bad row into UNKNOWN reason=comments-unparsable (exit 20), never into "no row". Times may already be [datetime] (ConvertFrom-Json without
# -DateKind String), and so may a body that is only an ISO time; node_id keeps its own rule below (a non-string node id is '' = edit history unreadable, fail-closed).
# COS-SCAN-GQL-RESPONSE-SCHEMA-1 r6 (adversary pass 20a2d9ce A1, blocker; class "a malformed seam or provider ROOT yields a usable value"): a `gh pr view --json state` answer (the
# -GhDataDir <N>.view.json seam, the live $lv.vt) is EXACTLY one JSON object with ONE member, named `state` (ordinal), holding a JSON string. Strict JSON first (Test-StrictGqlJson: no
# duplicate or case-variant name, no trailing comma), then the root is read by System.Text.Json, never by ConvertFrom-Json (which enumerated an array root, so [null,{"state":"CLOSED"}] and
# [{"state":"CLOSED"}] gave a plain CLOSED, and kept the LAST of two equal names). Returns the state string, or $null = unreadable (the caller prints UNKNOWN gh-json-unparsable, exit 20).
function Read-ViewStateStrict([string]$Txt) {
    if ([string]::IsNullOrWhiteSpace($Txt) -or -not (Test-StrictGqlJson $Txt)) { return $null }
    $vDoc = $null
    try { $vDoc = [System.Text.Json.JsonDocument]::Parse($Txt) } catch { return $null }
    try {
        $vRoot = $vDoc.RootElement
        if ($vRoot.ValueKind -ne [System.Text.Json.JsonValueKind]::Object) { return $null }
        $vProps = [Collections.Generic.List[object]]::new()
        foreach ($vp in $vRoot.EnumerateObject()) { $vProps.Add($vp) }
        if ($vProps.Count -ne 1) { return $null }
        if (-not [string]::Equals($vProps[0].Name, 'state', [StringComparison]::Ordinal)) { return $null }
        if ($vProps[0].Value.ValueKind -ne [System.Text.Json.JsonValueKind]::String) { return $null }
        return [string]$vProps[0].Value.GetString()
    } catch { return $null } finally { $vDoc.Dispose() }
}
# r6 (A1 siblings :1429 / :1744; A8 direct-reader half): a -FixtureDir <N>.comments.json is a JSON ARRAY of rows at its root. ConvertFrom-Json in a pipeline enumerated the root, so a bare
# object {..} became one row and `null` one null row. Read with -NoEnumerate; a root that is not an array throws (the caller prints UNKNOWN fixture-comments-unparsable, exit 20). The
# elements are then checked one by one by NormalizeComments (Test-CommentRowShape). Default date parsing is kept (ToUtc and the row check accept a [datetime]), as before.
function ConvertFrom-SeamRowArray([string]$Txt) {
    $sa = ConvertFrom-Json -InputObject $Txt -NoEnumerate
    if ($null -eq $sa -or $sa -isnot [array]) { throw 'seam-root-not-an-array' }
    return , $sa
}
function Test-CommentRowShape($C) {
    if ($C -isnot [System.Management.Automation.PSCustomObject]) { return $false }
    foreach ($f in @('id', 'databaseId')) {
        $fp = $C.PSObject.Properties[$f]
        if ($null -ne $fp -and $null -ne $fp.Value -and -not ($fp.Value -is [string] -or $fp.Value -is [int] -or $fp.Value -is [long])) { return $false }
    }
    foreach ($f in @('body', 'created_at', 'createdAt', 'updated_at', 'updatedAt', 'submitted_at', 'url', 'state')) {
        $fp = $C.PSObject.Properties[$f]
        if ($null -ne $fp -and $null -ne $fp.Value -and -not ($fp.Value -is [string] -or $fp.Value -is [datetime] -or $fp.Value -is [datetimeoffset])) { return $false }
    }
    foreach ($f in @('user', 'author')) {
        $fp = $C.PSObject.Properties[$f]
        if ($null -eq $fp -or $null -eq $fp.Value) { continue }
        if ($f -ceq 'author' -and $fp.Value -is [string]) { continue }
        if ($fp.Value -isnot [System.Management.Automation.PSCustomObject]) { return $false }
        $lp = $fp.Value.PSObject.Properties['login']
        #   was (r6): if ($null -ne $lp -and $null -ne $lp.Value -and $lp.Value -isnot [string]) { return $false }
        # r7 (key fable r6 hardening, folded; the REST-seam sibling of GraphQL row y2 `author {}`): a user / author OBJECT must carry a `login` that is a JSON string. {} (no login) or
        # "login":null read as an outsider, so an owner ask carried that way hid behind an earlier ACK (ANSWERED, exit 0). An empty string stays readable: the live rows write
        # login '' for a ghost author (GqlLogin), and a null user / author (ghost) is still accepted above.
        if ($null -eq $lp -or $null -eq $lp.Value -or $lp.Value -isnot [string]) { return $false }
    }
    # r7 (key sol r6 S2, blocker): the body is the content an ask or an answer is read from, so a row must carry `body` as a JSON string. A null (or missing) body was read as ''
    # without marking the row bad, so an unreadable later owner comment could not be an ask and an earlier ACK settled the scan: ANSWERED, exit 0. The live rows always write a
    # string body (GqlStr), so nothing readable is lost.
    $bp = $C.PSObject.Properties['body']
    if ($null -eq $bp -or $null -eq $bp.Value) { return $false }
    # r7 (key opus r6 hardening 2, folded): a row that carries a time under BOTH spellings (updated_at and updatedAt, or created_at and createdAt) is contradictory metadata, never
    # "the first one wins": "updated_at":null beside "updatedAt":<time> read as never edited and dated the ask at its creation, so an earlier ACK answered it. The live rows and
    # gh write one spelling only.
    #   was (r7): foreach ($pair in @(@('updated_at', 'updatedAt'), @('created_at', 'createdAt'))) {
    # r8 (DEFECT CLASS sweep of key sol r7 blocker 2): submitted_at / submittedAt is the same pair for a review row (Normalize-ReviewRows dates a review by submitted_at and never reads
    # submittedAt, so "submitted_at":<08:00> beside "submittedAt":<10:00> dated an owner review ask before the ACK: ANSWERED, exit 0). The live and seam review rows write submitted_at only.
    # r8 (the same sweep): id / databaseId is the same pair for the comment's number. NormalizeComments takes id first, and the header `asks:` lookup matches an owner comment by that
    # number and moves the ask time EARLIER to its created_at, so a row {"id":<the header's number>,"databaseId":<another>} let an ACK answer the ask (ANSWERED, exit 0). Every row
    # producer writes one of them (live / GraphQL seam rows: id = databaseId; REST: id), so both at once is a bad row.
    foreach ($pair in @(@('updated_at', 'updatedAt'), @('created_at', 'createdAt'), @('submitted_at', 'submittedAt'), @('id', 'databaseId'))) {
        if ($null -ne $C.PSObject.Properties[$pair[0]] -and $null -ne $C.PSObject.Properties[$pair[1]]) { return $false }
    }
    # r8 (key sol r7 blocker 2; fable r7 hardening 1 and 2): a row names its author under EXACTLY ONE of `user` (REST, the live rows, the GraphQL seam rows) or `author` (gh pr view).
    # Both at once is contradictory metadata, never "user wins": "user":{"login":"someone-else"} beside "author":{"login":"layibabalola"} read the owner's later ask as an outsider's,
    # so an earlier ACK answered it (ANSWERED, exit 0). Neither at once read as an outsider too. Both are now a bad row (UNKNOWN comments-unparsable, exit 20). A null user (a REST
    # ghost) is still one member, and still readable.
    $hasUser = $null -ne $C.PSObject.Properties['user']; $hasAuthor = $null -ne $C.PSObject.Properties['author']
    if ($hasUser -eq $hasAuthor) { return $false }
    return $true
}
function NormalizeComments($Raw) {
    $list = [Collections.Generic.List[object]]::new()
    foreach ($c in @($Raw)) {
        #   was: if ($null -eq $c) { continue }
        # r5 (key sol r4 blocker): a null, non-object or wrongly typed element is a `bad` row (UNKNOWN comments-unparsable at every caller), never skipped
        if (-not (Test-CommentRowShape $c)) { $list.Add([pscustomobject]@{ id = ''; author = ''; created = $null; updated = $null; bad = $true; body = ''; node_id = '' }); continue }
        $id = ''
        if ($c.PSObject.Properties['id'] -and $c.id) { $id = [string]$c.id }
        elseif ($c.PSObject.Properties['databaseId'] -and $c.databaseId) { $id = [string]$c.databaseId }
        elseif ($c.PSObject.Properties['url'] -and ([string]$c.url) -match 'issuecomment-(\d+)') { $id = $Matches[1] }
        $author = ''
        if ($c.PSObject.Properties['user'] -and $c.user -and $c.user.PSObject.Properties['login']) { $author = [string]$c.user.login }
        elseif ($c.PSObject.Properties['author'] -and $c.author) {
            if ($c.author -is [string]) { $author = $c.author } elseif ($c.author.PSObject.Properties['login']) { $author = [string]$c.author.login }
        }
        $created = $null
        if ($c.PSObject.Properties['created_at']) { $created = ToUtc $c.created_at }
        elseif ($c.PSObject.Properties['createdAt']) { $created = ToUtc $c.createdAt }
        # COS-SCAN-EDITED-COMMENT-ASK-1 r1b (sol SG-10): `updated` = updated_at / updatedAt (REST carries it; `gh pr view` never did), falling back to created. The newest of created / updated dates an ASK
        # (an owner comment edited to carry a new ACK request); an ANSWER keeps `created` (strict), so editing an old ACK never answers a newer ask. A row with no created time, or an updated value that is
        # present but not a time, is `bad`: the caller turns any bad row into UNKNOWN reason=comments-unparsable (it used to be dropped silently, which read as ANSWERED).
        $updated = $created; $bad = ($null -eq $created)
        $rawUpdated = $null
        if ($c.PSObject.Properties['updated_at']) { $rawUpdated = $c.updated_at } elseif ($c.PSObject.Properties['updatedAt']) { $rawUpdated = $c.updatedAt }
        #   was (r5): if ($null -ne $rawUpdated -and ([string]$rawUpdated).Trim() -ne '') {
        # r6 (adversary pass 20a2d9ce A6, same class): "is it blank" is IsNullOrWhiteSpace, not a culture -ne '' (which called a lone NUL / U+200B blank, so an unreadable update was read
        # as "never edited" and the ask kept its older created time); such a value now reaches ToUtc, fails to parse and makes the row `bad`.
        if ($null -ne $rawUpdated -and -not [string]::IsNullOrWhiteSpace([string]$rawUpdated)) {
            $u = ToUtc $rawUpdated
            #   was (r8): if ($null -eq $u) { $bad = $true } elseif ($null -eq $created -or $u -gt $created) { $updated = $u }
            # r9 (key sol r8 blocker): an edit time EARLIER than the creation time is contradictory metadata, never "keep created": the row kept created as its updated time, so an
            # owner ask created 08:00Z with updated_at 07:00Z was dated 08:00Z and the 09:00Z ACK answered it (ANSWERED, unknown=0, exit 0). It is now a bad row (UNKNOWN
            # comments-unparsable, exit 20), as the GraphQL walker already refuses the same at node-edit-before-create. Equal times stay readable (an unedited REST row carries
            # updated_at = created_at). Reviews reach here through Normalize-ReviewRows (submitted_at copied to created_at), so a review edited "before" its submission is bad too.
            if ($null -eq $u) { $bad = $true } elseif ($null -ne $created -and $u -lt $created) { $bad = $true } elseif ($null -eq $created -or $u -gt $created) { $updated = $u }
        }
        $body = ''
        if ($c.PSObject.Properties['body'] -and $null -ne $c.body) { $body = [string]$c.body }
        # COS-SCAN-ASK-EDIT-HISTORY-1: the GraphQL node id (live rows: node_id; REST rows carry node_id too). '' = none (an edit-history read is then fail-closed).
        $nodeId = ''
        #   was: if ($c.PSObject.Properties['node_id'] -and $c.node_id) { $nodeId = [string]$c.node_id }   r2 fix 2 (adversary 28253086 A4): an array is not coerced to its one string
        if ($c.PSObject.Properties['node_id'] -and $c.node_id -is [string] -and $c.node_id) { $nodeId = [string]$c.node_id }
        #   was: $list.Add([pscustomobject]@{ id = $id; author = $author; created = $created; updated = $updated; bad = $bad; body = $body })
        $list.Add([pscustomobject]@{ id = $id; author = $author; created = $created; updated = $updated; bad = $bad; body = $body; node_id = $nodeId })
    }
    return , $list
}
# gh api --paginate --slurp answers an array of PAGES, each an array of comments: [ [ {..} ], [ {..} ] ]. Returns @{ ok; rows } with the pages flattened; anything that is not an array of arrays of
# objects (an error object such as {"message":"Not Found"}, a bare string, a null row) is not ok. An empty list of pages is a PR with no comments (ok, no rows).
# COS-SCAN-REVIEW-SURFACE-ASK-1 (sol SG-11): PR reviews carry submitted_at (no created_at); a PENDING review has none and is
# invisible to everyone but its author, so it is skipped. Review comments (inline and thread replies) already carry created_at /
# updated_at. Rows are then normalised like issue comments (a row with no usable time is `bad`).
function Normalize-ReviewRows($Raw) {
    $keep = [Collections.Generic.List[object]]::new()
    foreach ($r in @($Raw)) {
        #   was: if ($null -eq $r) { continue }
        # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r5 (key sol r4 blocker: reviews [null] read as "no reviews", ANSWERED, exit 0): a malformed element is handed on as $null, which NormalizeComments
        # turns into a `bad` row (UNKNOWN comments-unparsable, exit 20); checked BEFORE the PENDING skip, so a state ["PENDING"] (an array [string] coerced) no longer drops the review
        if (-not (Test-CommentRowShape $r)) { $keep.Add($null); continue }
        # r8 (DEFECT CLASS sweep of key sol r7 blocker 2): a review row is dated under ONE name: submitted_at (a review) or created_at / createdAt (an inline or thread review comment).
        # Both at once is contradictory: created_at won (the copy below runs only when created_at is absent), so "created_at":<08:00> beside "submitted_at":<10:00> dated an owner
        # review ask before the 09:00 ACK: ANSWERED, exit 0. It is handed on as $null (a bad row: UNKNOWN comments-unparsable, exit 20). Checked here, BEFORE the copy adds created_at.
        #   was (r8 before adversary pass 10): if ($null -ne $r.PSObject.Properties['submitted_at'] -and ($null -ne $r.PSObject.Properties['created_at'] -or $null -ne $r.PSObject.Properties['createdAt'])) { $keep.Add($null); continue }
        # r8 (adversary pass 10 cd93c177 A1, major): that covered the snake-case submitted_at only, so "submittedAt":<10:00> beside "created_at":<08:00> (or createdAt) still dated the
        # owner's review ask at 08:00 and the 09:00 ACK answered it (ANSWERED, exit 0). A review row now carries AT MOST ONE of submitted_at / submittedAt / created_at / createdAt.
        $rvTimeNames = @(@('submitted_at', 'submittedAt', 'created_at', 'createdAt') | Where-Object { $null -ne $r.PSObject.Properties[$_] })
        if ($rvTimeNames.Count -gt 1) { $keep.Add($null); continue }
        # r6 (adversary pass 20a2d9ce A2, blocker): a PENDING row is unsubmitted, so a submission or creation time beside it is contradictory metadata (the GraphQL schema refuses the same
        # at node-pending-with-submittedAt). It is handed on as $null (a `bad` row: UNKNOWN comments-unparsable, exit 20), never skipped as pending (was: skipped, hiding an owner ask: ANSWERED).
        if ($r.PSObject.Properties['state'] -and [string]::Equals([string]$r.state, 'PENDING', [StringComparison]::Ordinal)) {
            $pendTimed = $false
            foreach ($ptf in @('submitted_at', 'created_at', 'submittedAt', 'createdAt')) { $ptp = $r.PSObject.Properties[$ptf]; if ($null -ne $ptp -and $null -ne $ptp.Value) { $pendTimed = $true } }
            if ($pendTimed) { $keep.Add($null); continue }
        }
        #   was: if ($r.PSObject.Properties['state'] -and ([string]$r.state) -eq 'PENDING') { continue }
        # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1 (adversary pass 2c363d1d A3 sibling): ordinal, so "PEN<U+00AD>DING" (a culture compare ignores the soft hyphen) is not taken for a pending review
        if ($r.PSObject.Properties['state'] -and [string]::Equals([string]$r.state, 'PENDING', [StringComparison]::Ordinal)) { continue }
        if (-not $r.PSObject.Properties['created_at'] -and $r.PSObject.Properties['submitted_at']) {
            $r | Add-Member -NotePropertyName created_at -NotePropertyValue $r.submitted_at -Force
        }
        $keep.Add($r)
    }
    # COS-READERS-ALL-ADVISORS-1 r2: one row per element, in order; an inline review comment (no review state) is linked as discussion_r<id>, a submitted review as pullrequestreview-<id>
    $nl = NormalizeComments @($keep)
    for ($ni = 0; $ni -lt $nl.Count; $ni++) { $nl[$ni] | Add-Member -NotePropertyName inline -NotePropertyValue ($null -ne $keep[$ni] -and $null -eq $keep[$ni].PSObject.Properties['state']) }
    return $nl
}
function Flatten-CommentPages($Parsed) {
    $rows = [Collections.Generic.List[object]]::new()
    if ($null -eq $Parsed) { return @{ ok = $false; rows = $rows } }
    # r7 (key sol r6 S1, blocker; carried A8 / COS-SCAN-FLATTEN-OBJECT-PAGE-1 closed here): the ROOT must be a JSON array of pages and EVERY page a JSON array. Every caller parses with
    # ConvertFrom-Json -NoEnumerate, which keeps a one-element page as an array, so the old "pwsh unrolls one-element pages" allowance only ever admitted a hand-written object: a bare
    # owner-ACK object {"id":..,"user":..,"body":"ACK: plan"} as the whole api.json (or as one page) was read as a comment row: ANSWERED, exit 0. It is now not ok (UNKNOWN).
    # The live text is ConvertTo-Json -InputObject @(, @(rows)) = [[..]] (an empty PR is [[]]), and gh api --paginate --slurp answers [[..],[..]]: both still read.
    if ($Parsed -isnot [array]) { return @{ ok = $false; rows = $rows } }
    $pages = @($Parsed)
    foreach ($pg in $pages) {
        if ($null -eq $pg) { return @{ ok = $false; rows = $rows } }
        #   was (r6): a PSCustomObject page with `body` and `user` members was taken as one comment row ("pwsh unrolls one-element pages"); a string / value page was refused
        if ($pg -isnot [array]) { return @{ ok = $false; rows = $rows } }
        foreach ($row in @($pg)) {
            if ($row -isnot [System.Management.Automation.PSCustomObject]) { return @{ ok = $false; rows = $rows } }
            $rows.Add($row)
        }
    }
    return @{ ok = $true; rows = $rows }
}

# ---------------------------------------------------------------- COS-READERS-ALL-ADVISORS-1 r2: every ask of one thread, each with its own state (the list pass and the single-PR mode; rule in the header)
$cosAskListPath = Join-Path $PSScriptRoot 'CosAskList.ps1'
if (Test-Path -LiteralPath $cosAskListPath) { try { . $cosAskListPath } catch { } }
$script:askListPath = ''
if ($AskListFile -ceq 'off') { }
elseif ($AskListFile) { $script:askListPath = $AskListFile }
elseif (-not $FixtureDir -and -not $GhDataDir -and -not $PrStateFile -and $GhExe -ceq 'gh') { $script:askListPath = $(if ([string]::Equals((Split-Path -Leaf $PSScriptRoot), 'hub', [StringComparison]::Ordinal)) { Join-Path (Split-Path (Split-Path (Split-Path $PSScriptRoot -Parent) -Parent) -Parent) '.claude-state\hub-autopilot\cos-open-ask-list.json' } else { Join-Path (Split-Path (Split-Path $PSScriptRoot -Parent) -Parent) 'hub-autopilot\cos-open-ask-list.json' }) }
$script:askListOn = [bool]$script:askListPath
# One REST count of PR $N's issue comments. state: empty | has (n) | failed (err) | not-started (the budget refused the call).
$script:restCheckCalls = 0; $script:restCheckReq = 0
function Invoke-RestCommentCheck([int]$N) {
    $r = GhCall 'rest_check' @('api', '--paginate', '--slurp', '-X', 'GET', "repos/$Repo/issues/$N/comments", '-f', 'per_page=100')
    if ($r.PSObject.Properties['started'] -and -not $r.started) { return @{ state = 'not-started'; err = [string]$r.err } }
    $script:restCheckCalls++
    if (-not $r.ok) {
        $script:restCheckReq++
        $e = (([string]$r.err).Trim() -replace '\s+', ' '); if (-not $e) { $e = 'no-diagnostic (non-zero exit, empty stderr)' }
        return @{ state = 'failed'; err = $e }
    }
    try {
        $doc = [System.Text.Json.JsonDocument]::Parse([string]$r.out)
        if ($doc.RootElement.ValueKind -ne [System.Text.Json.JsonValueKind]::Array) { throw 'root-not-array' }
        $cnt = 0; $pages = 0
        foreach ($pg in $doc.RootElement.EnumerateArray()) { if ($pg.ValueKind -ne [System.Text.Json.JsonValueKind]::Array) { throw 'page-not-array' }; $pages++; $cnt += $pg.GetArrayLength() }   # --slurp: an array of pages
        if ($pages -lt 1) { throw 'no-page' }
        $script:restCheckReq += $pages
        if ($cnt -gt 0) { return @{ state = 'has'; n = $cnt } }
        return @{ state = 'empty'; n = 0 }
    } catch { $script:restCheckReq++; return @{ state = 'failed'; err = "rest-unparsable $(([string]$_.Exception.Message -replace '\s+', ' ').Trim())" } }
}
# Submitted reviews and inline review comments of a PR in ONE GraphQL call (further calls only when a connection has more than 100 rows).
$script:GqlQRevBoth = 'query($o:String!,$r:String!,$n:Int!){repository(owner:$o,name:$r){pullRequest(number:$n){reviews(first:100){pageInfo{hasNextPage endCursor} nodes{databaseId author{login} state submittedAt lastEditedAt body}} reviewThreads(first:100){pageInfo{hasNextPage endCursor} nodes{id comments(first:100){pageInfo{hasNextPage endCursor} nodes{databaseId author{login} createdAt lastEditedAt body}}}}}}}'
# The threads of up to 10 PRs in one call, so that the thread pass leaves the list pass time to finish (one call per PR took 142 s of the hub's 180 s). Only with the list on. $Order = the PRs that will
# be read, in that order; PR $N and the next ones not asked for yet go into the call. The answer is cut into the two answers the single calls of a PR give, and Invoke-Gql checks each with its strict
# schema; more pages are read with the single queries. A PR whose part is not exactly what was asked for is read alone; a call that fails turns this off for the run (the single calls then say why).
$script:gqlAhead = $null; $script:gqlAsked = @{}; $script:gqlAheadOff = $false
function Read-ThreadsAhead([int]$N, $Order) {
    if (-not $script:askListOn -or $FixtureDir -or $GhDataDir -or $script:gqlAheadOff -or $script:gqlAsked.ContainsKey($N) -or (Test-BudgetSpent) -or -not (Test-LiveBudget)) { return }
    if ($null -eq $script:gqlAhead) { $script:gqlAhead = [Collections.Generic.Dictionary[string, string]]::new([StringComparer]::Ordinal) }
    $all = @($Order | ForEach-Object { [int]$_ }); $from = [Math]::Max(0, [Array]::IndexOf($all, $N))
    $take = @(@($N) + @(for ($i = $from; $i -lt $all.Count; $i++) { if ($all[$i] -ne $N -and -not $script:gqlAsked.ContainsKey($all[$i])) { $all[$i] } }) | Select-Object -Unique -First 10)
    foreach ($t in $take) { $script:gqlAsked[$t] = $true }
    if ($take.Count -lt 2) { return }
    $cf = 'author{login} createdAt lastEditedAt body'; $pi = 'pageInfo{hasNextPage endCursor}'
    $q = 'query($o:String!,$r:String!){repository(owner:$o,name:$r){' + (@($take | ForEach-Object {
                "p$($_):pullRequest(number:$_){state timelineItems(first:100,itemTypes:[ISSUE_COMMENT]){$pi nodes{... on IssueComment{id databaseId $cf}}} reviews(first:100){$pi nodes{databaseId author{login} state submittedAt lastEditedAt body}} reviewThreads(first:50){$pi nodes{id comments(first:100){$pi nodes{databaseId $cf}}}}}"
            }) -join ' ') + '}}'
    $own, $nm = $Repo -split '/', 2
    $r = GhCall 'batch' @('api', 'graphql', '-f', "query=$q", '-f', "o=$own", '-f', "r=$nm")
    if (-not $r.ok) { $script:gqlAheadOff = $true; return }
    $doc = $null
    try {
        $doc = [System.Text.Json.JsonDocument]::Parse([string]$r.out)
        $names = { param($El) (@($El.EnumerateObject() | ForEach-Object { $_.Name }) -join ',') }
        if ((& $names $doc.RootElement) -cne 'data') { throw 'root' }
        $d = $doc.RootElement.GetProperty('data'); if ((& $names $d) -cne 'repository') { throw 'data' }
        $rp = $d.GetProperty('repository'); if ((& $names $rp) -cne (@($take | ForEach-Object { "p$_" }) -join ',')) { throw 'repository' }
        foreach ($t in $take) {
            $e = $rp.GetProperty("p$t")
            if ($e.ValueKind -ne [System.Text.Json.JsonValueKind]::Object -or (& $names $e) -cne 'state,timelineItems,reviews,reviewThreads') { continue }
            $script:gqlAhead["comments $t"] = '{"data":{"repository":{"pullRequest":{"state":' + $e.GetProperty('state').GetRawText() + ',"timelineItems":' + $e.GetProperty('timelineItems').GetRawText() + '}}}}'
            $script:gqlAhead["revboth $t"] = '{"data":{"repository":{"pullRequest":{"reviews":' + $e.GetProperty('reviews').GetRawText() + ',"reviewThreads":' + $e.GetProperty('reviewThreads').GetRawText() + '}}}}'
        }
    } catch { $script:gqlAheadOff = $true } finally { if ($null -ne $doc) { $doc.Dispose() } }
}
function Read-LiveReviews([int]$N) {
    $own, $nm = $Repo -split '/', 2
    $base = @{ o = $own; r = $nm; n = $N }
    $res = Invoke-Gql 'reviews' $script:GqlQRevBoth $base
    if (-not $res.ok) { return @{ ok = $false; why = [string]$res.err } }
    $pq = $res.data.repository.pullRequest
    if ($null -eq $pq) { return @{ ok = $false; why = 'no pullRequest node' } }
    $rv = Walk-GqlConn $pq.reviews $script:GqlQReviews $base { param($d) $d.repository.pullRequest.reviews } $script:GqlFieldsReview
    if (-not $rv.ok) { return @{ ok = $false; why = "reviews: $($rv.err)" } }
    $th = Walk-GqlConn $pq.reviewThreads $script:GqlQThreads $base { param($d) $d.repository.pullRequest.reviewThreads } $script:GqlFieldsThread
    if (-not $th.ok) { return @{ ok = $false; why = "reviewThreads: $($th.err)" } }
    $rows = [Collections.Generic.List[object]]::new()
    foreach ($v in $rv.nodes) {
        $o = [pscustomobject]@{ id = $v.databaseId; user = [pscustomobject]@{ login = (GqlLogin $v) }; state = (GqlStr $v.state); body = (GqlStr $v.body) }
        if ($v.submittedAt) { $o | Add-Member submitted_at $v.submittedAt; $o | Add-Member updated_at $(if ($null -ne $v.lastEditedAt) { $v.lastEditedAt } else { $v.submittedAt }) }
        $rows.Add($o)
    }
    foreach ($t in $th.nodes) {
        $tc = Walk-GqlConn $t.comments $script:GqlQThreadNode @{ id = [string]$t.id } { param($d) $d.node.comments } $script:GqlFieldsComment
        if (-not $tc.ok) { return @{ ok = $false; why = "thread comments: $($tc.err)" } }
        foreach ($c in (ConvertTo-LiveCommentRows $tc.nodes)) { $rows.Add($c) }
    }
    return @{ ok = $true; why = ''; rows = @(Normalize-ReviewRows @($rows)) }
}
# One PR's thread for the list pass. ok = everything asked for was read; stop = the budget cut it; why = what failed; surface = where (thread | review). A review failure keeps the comments.
function Read-ListThread([int]$N, [bool]$WantComments = $true, [bool]$WantReviews = $true) {
    $r = @{ ok = $false; stop = $false; why = ''; surface = 'thread'; comments = $null; reviews = $null; state = '' }
    if ($FixtureDir -or $GhDataDir) {
        $dir = if ($FixtureDir) { $FixtureDir } else { $GhDataDir }
        $cf = Join-Path $dir $(if ($FixtureDir) { "$N.comments.json" } else { "$N.api.json" }); $rf = Join-Path $dir "$N.reviews.json"; $sf = Join-Path $dir "$N.state.txt"
        if (Test-Path -LiteralPath $sf) { $r.state = ([IO.File]::ReadAllText($sf)).Trim().ToUpperInvariant() }
        try {
            if ($WantComments) {
                if (-not (Test-Path -LiteralPath $cf)) { $r.why = 'thread-comments-missing'; return $r }
                $t = Read-SeamUtf8 $cf; if ($null -eq $t -or -not (Test-StrictGqlJson $t)) { throw 'not-strict' }
                if ($FixtureDir) { $r.comments = NormalizeComments (ConvertFrom-SeamRowArray $t) }
                else { $fl = Flatten-CommentPages (ConvertFrom-Json -InputObject $t -NoEnumerate); if (-not $fl.ok) { throw 'pages' }; $r.comments = NormalizeComments @($fl.rows) }
                if (@($r.comments | Where-Object { $_.bad }).Count -gt 0) { throw 'bad-row' }
            }
            if ($WantReviews) {
                $r.surface = 'review'; $rv = @()
                if (Test-Path -LiteralPath $rf) { $t = Read-SeamUtf8 $rf; if ($null -eq $t -or -not (Test-StrictGqlJson $t)) { throw 'not-strict' }; $ra = ConvertFrom-SeamRowArray $t; $rv = @(Normalize-ReviewRows $ra) }
                if (@($rv | Where-Object { $_.bad }).Count -gt 0) { throw 'bad-row' }
                $r.reviews = $rv
            }
        } catch { $r.why = "$($r.surface)-unparsable"; return $r }
        $r.ok = $true; return $r
    }
    if (Test-BudgetSpent) { $r.stop = $true; $r.why = 'budget'; return $r }
    if (-not (Test-LiveBudget)) { $r.why = 'rate-limit'; return $r }
    if ($WantComments) {
        $own, $nm = $Repo -split '/', 2
        $tc = Read-GqlConn 'comments' $script:GqlQComments @{ o = $own; r = $nm; n = $N } { param($d) $d.repository.pullRequest.timelineItems } $script:GqlFieldsComment
        if (-not $tc.ok) { $r.stop = (Test-BudgetSpent); $r.why = "gh-failed thread-comments $($tc.err)"; return $r }
        $r.state = [string]$tc.state
        if (@($tc.nodes | Where-Object { $null -ne $_ }).Count -eq 0) {   # an empty answer is trusted only when REST knows no comment either
            $rc = Invoke-RestCommentCheck $N
            if ($rc.state -cne 'empty') { $r.stop = (Test-BudgetSpent); $r.why = "graphql-comments-empty rest=$($rc.state)"; return $r }
        }
        $r.comments = NormalizeComments (ConvertTo-LiveCommentRows $tc.nodes)
        if (@($r.comments | Where-Object { $_.bad }).Count -gt 0) { $r.comments = $null; $r.why = 'comments-unparsable'; return $r }
    }
    if ($WantReviews) {
        $r.surface = 'review'
        $lr = Read-LiveReviews $N
        if (-not $lr.ok) { $r.stop = (Test-BudgetSpent); $r.why = "gh-failed reviews $($lr.why)"; return $r }
        if (@($lr.rows | Where-Object { $_.bad }).Count -gt 0) { $r.why = 'reviews-unparsable'; return $r }
        $r.reviews = @($lr.rows)
    }
    $r.ok = $true; return $r
}
# Every ask of PR $Pr that has an id: @{ open; unknown (its state hangs on an unread edit history); closed; unread (a listed review ask while the reviews were not read) }. $Reviews = $null: not read.
# $Listed: the entries of the open-ask list for this PR. A listed ask is an ask whatever its text says now, also when its comment is gone from the thread.
function Get-ThreadAskStates($Comments, $Reviews, [string]$State, [int]$Pr, $Listed = @()) {
    $isOwn = { param($a) [string]::Equals(([string]$a).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase) }
    $lk = @{}; foreach ($a in @($Listed)) { if ($null -ne $a) { $lk["$($a.kind) $($a.id)"] = $a } }
    $replies = @($Comments | Where-Object { $null -ne $_ -and $null -ne $_.created -and (& $isOwn $_.author) -and $_.body -cmatch '^\s*(ACK|DISTINGUISH):' })
    $asks = [Collections.Generic.List[object]]::new(); $have = @{}
    foreach ($c in @($Comments)) {
        if ($null -eq $c -or $null -eq $c.created -or -not [string]$c.id) { continue }
        $body = [string]$c.body; $listedHere = $lk.ContainsKey("comment $($c.id)")
        if (-not $listedHere) {
            if ($body -cmatch '^\s*(ACK|DISTINGUISH):') { continue }
            if (-not ((Test-ThreadAsk (Remove-FencedBlocks $body)) -or (Test-CountedAsk $body $(if (& $isOwn $c.author) { $State } else { 'MERGED' })))) { continue }
        }
        $have["comment $($c.id)"] = $true
        $asks.Add([pscustomobject]@{ kind = 'comment'; id = [string]$c.id; created = $c.created; lo = $c.updated; hi = $c.updated; c = $c; inline = $false; reminder = (-not $listedHere -and (Test-Reminder $body)) })
    }
    foreach ($v in @($Reviews)) {
        if ($null -eq $v -or $null -eq $v.created -or -not [string]$v.id) { continue }
        if (-not ($lk.ContainsKey("review $($v.id)") -or ((& $isOwn $v.author) -and (Test-CountedAsk ([string]$v.body) $State)))) { continue }
        $have["review $($v.id)"] = $true
        $asks.Add([pscustomobject]@{ kind = 'review'; id = [string]$v.id; created = $v.created; lo = $v.updated; hi = $v.updated; c = $null; inline = [bool]$v.inline; reminder = $false })
    }
    $unread = @()
    foreach ($k in $lk.Keys) {
        if ($have.ContainsKey($k)) { continue }
        $a = $lk[$k]
        if ($a.kind -ceq 'review' -and $null -eq $Reviews) { $unread += $a; continue }
        $w = ToUtc $a.utc; $asks.Add([pscustomobject]@{ kind = [string]$a.kind; id = [string]$a.id; created = $w; lo = $w; hi = $w; c = $null; inline = ([string]$a.url -clike '*#discussion_r*'); reminder = $false })
    }
    $errs = @{}
    foreach ($a in @($asks | Where-Object { $null -ne $_.c })) {
        $rel = if ($asks.Count -gt 1) { Get-AskReplies $a.c $asks $replies $Pr } else { $null }
        $t = Resolve-AskEditTime $a.c (Get-EditAnswers $a.c $(if ($null -ne $rel) { $rel } else { $replies }))
        $a.lo = $t.lo; $a.hi = $t.hi; if ($t.err) { $errs[$a.id] = $t.err }
    }
    $make = { param($Set, [string]$At) @($Set | ForEach-Object { [pscustomobject]@{ id = $_.id; kind = $_.kind; created = $_.created; at = $_.$At; reminder = $_.reminder; src = $_ } }) }
    # a follow-up reminds only of an ask that was still open when it was written; after the answer it is an ask of its own
    foreach ($a in @($asks | Where-Object { $_.reminder })) {
        $before = @($asks | Where-Object { -not $_.reminder -and $_.created -lt $a.created })
        if ((Get-OpenAsks @(& $make $before 'lo') @($replies | Where-Object { $_.created -lt $a.created }) $Pr).Count -eq 0) { $a.reminder = $false }
    }
    $loSet = @(& $make $asks 'lo'); $hiSet = @(& $make $asks 'hi')
    $oLo = @{}; foreach ($x in (Get-OpenAsks $loSet $replies $Pr)) { $oLo["$($x.kind) $($x.id)"] = $true }
    $oHi = @{}; foreach ($x in (Get-OpenAsks $hiSet $replies $Pr)) { $oHi["$($x.kind) $($x.id)"] = $true }
    $res = @{ open = @(); unknown = @(); closed = @(); unread = $unread }
    foreach ($a in @($asks | Sort-Object { $_.lo })) {
        $k = "$($a.kind) $($a.id)"
        $anchor = if ($a.kind -ceq 'comment') { 'issuecomment-' } elseif ($a.inline) { 'discussion_r' } else { 'pullrequestreview-' }
        $row = [pscustomobject]@{ pr = $Pr; kind = $a.kind; id = $a.id; utc = (Fmt $a.lo); at = $a.lo; url = "https://github.com/$Repo/pull/$Pr#$anchor$($a.id)"; err = [string]$errs[$a.id] }
        if ($a.reminder) { $row.err = 'reminder' }
        if ($oLo.ContainsKey($k)) { $res.open += $row } elseif ($oHi.ContainsKey($k)) { if ($row.err) { $res.unknown += $row } else { $res.open += $row } } elseif (-not $a.reminder) { $res.closed += $row }
    }
    return $res
}
# Single-PR mode (Post-CosReply.ps1). ASKS_OF_PR pr=<n> open=<k>, one OPEN_ASK line per open ask, exit 0; anything that could not be read: UNKNOWN pr=<n>, exit 20.
if ($AsksOfPr -gt 0) {
    $fail = ''; $mine = @()
    if ($script:askListOn) {
        if (-not (Get-Command Read-AskList -ErrorAction SilentlyContinue)) { $fail = 'ask-list-unreadable' }
        else { $al = Read-AskList $script:askListPath $Repo; if (@('new', 'loaded') -cnotcontains $al.state) { $fail = "ask-list-$($al.state)" } else { $mine = @($al.asks.Values | Where-Object { [int]$_.pr -eq $AsksOfPr }) } }
    }
    if (-not $fail) { $t1 = Read-ListThread $AsksOfPr; if (-not $t1.ok) { $fail = $t1.why } }
    $rt1 = $null
    if (-not $fail -and $ReplyFile) { try { $rt1 = [IO.File]::ReadAllText($ReplyFile, [Text.Encoding]::UTF8) } catch { $fail = 'reply-file-unreadable' } }
    if (-not $fail) {
        $st1 = if ($t1.state) { $t1.state } else { 'OPEN' }
        $s1 = Get-ThreadAskStates $t1.comments $t1.reviews $st1 $AsksOfPr $mine
        if ($s1.unknown.Count -gt 0) { $fail = 'edit-history-unreadable' }
    }
    if ($fail) { Write-Output "UNKNOWN pr=$AsksOfPr reason=$((([string]$fail) -replace '[^\x20-\x7E]', '?'))"; exit 20 }
    $left1 = @{}
    if ($null -ne $rt1) {
        $at1 = [datetimeoffset]::UtcNow; foreach ($c in @($t1.comments) + @($t1.reviews)) { if ($null -ne $c -and $null -ne $c.updated -and $c.updated -ge $at1) { $at1 = $c.updated.AddSeconds(1) } }
        $new1 = [pscustomobject]@{ id = '0'; author = $OwnerLogin; created = $at1; updated = $at1; bad = $false; body = $rt1; node_id = '' }
        foreach ($x in (Get-ThreadAskStates (@($t1.comments) + @($new1)) $t1.reviews $st1 $AsksOfPr $mine).open) { $left1["$($x.kind) $($x.id)"] = $true }
    }
    Write-Output "ASKS_OF_PR pr=$AsksOfPr open=$($s1.open.Count)"
    foreach ($x in $s1.open) { Write-Output "OPEN_ASK pr=$AsksOfPr kind=$($x.kind) id=$($x.id) ask_utc=$($x.utc) url=$($x.url)$(if ($null -ne $rt1) { " closes=$(if ($left1.ContainsKey("$($x.kind) $($x.id)")) { 'no' } else { 'yes' })" })" }
    exit 0
}

# ---------------------------------------------------------------- collect the feedback files
$now = [datetimeoffset]::UtcNow
$out = [Collections.Generic.List[string]]::new()
$script:windowNow = $now   # COS-READERS-ALL-ADVISORS-1 r2: the clock of the 14-day window (a seam run may move it: -NowUtc)
if ($NowUtc -and ($FixtureDir -or $GhDataDir -or $PrStateFile -or $GhExe -cne 'gh') -and $null -ne (ToUtc $NowUtc)) { $script:windowNow = ToUtc $NowUtc }
$counts = @{ unanswered = 0; answered = 0; skipped = 0; unknown = 0; needs_read = 0 }   # needs_read (COS-SCAN-NO-HEADER-ADVISORY-PARSE-1 r2) is printed on the SCAN header when > 0; the COS_OPEN_ASKS footer keeps its 4 fields
$files = [Collections.Generic.List[object]]::new()   # @{ pr; text } or @{ pr; err }
$busCommit = 'n/a'; $busCommitted = 'n/a'; $refLabel = $Ref; $script:busPin = $Ref   # COS-SCAN-BUS-PHASE-BUDGET-1 r2 (H3): the bus commit every git read names; set to the full sha rev-parse resolved, below
# COS-SCAN-REST-BUDGET-1 r2: streaming. A live run (no -FixtureDir, no -GhDataDir) prints each row as soon as its PR is finished (Send-NewRows runs at the top of every PR iteration and
# once more at the end), then the SCAN header and the COS_OPEN_ASKS footer LAST (the merge gate finds both by pattern, not by position; GH_PR_LIST_* lines already print mid-run).
# A seam run keeps the old order byte for byte (SCAN first, then the rows, then the footer): nothing in it waits on GitHub. The -OutFile view always keeps the old order.
$script:streamRows = (-not $FixtureDir -and -not $GhDataDir)
$script:flushed = 0
$script:busPaths = 0   # bus records listed by ls-tree (of= on a partial run)
function Send-NewRows {
    if (-not $script:streamRows) { return }
    while ($script:flushed -lt $script:out.Count) { Write-Output $script:out[$script:flushed]; $script:flushed++ }
    try { [Console]::Out.Flush() } catch { }
}

# ---------------------------------------------------------------- COS-SCAN-BUS-PHASE-BUDGET-1 r1: the bus read cache (see the header note)
#   was (r1): schema cos-scan-bus-cache.v1, entries {path, pr, b64, sha256}: the sha256 was the text's own, so a forged text with a recomputed sha256 was served (key luna r1 B1), and the
#   entries / texts were @{} maps, which ignore case (keys fable / opus r1 B1).
# r2 file: {"schema":"cos-scan-bus-cache.v2","scan_sha":<sha256 of this script>,"bus_commit":<full sha>,"feedback_path":<-FeedbackPath>,"entries":[{"path","pr","oid","b64"},...]}.
# Read strictly (strict UTF-8, System.Text.Json, exact member names, no duplicate or unknown name, every entry's base64 decodes to strict UTF-8 bytes whose git blob hash is its oid, its
# path is a record path under -FeedbackPath naming its pr, no path twice (ordinal)). ANY failure makes the WHOLE file a miss (state unreadable); a well-formed file of another key is a miss
# too (other-*). A loaded entry is then served only when its oid is the blob id the pinned commit lists for that path (the hit test in the bus read, below).
# HUB-TOOLS-TRACKED-1: run from the tracked home (tools\coordination\hub) the cache files go to the checkout's gitignored .claude-state\hub-autopilot, never into tracked folders.
# Anywhere else (the hub's board-local copy) the paths are the ones the live scan used.
function Get-ScanStateDir([string]$Here) {
    if ([string]::Equals((Split-Path -Leaf $Here), 'hub', [StringComparison]::Ordinal)) { return (Join-Path (Split-Path (Split-Path (Split-Path $Here -Parent) -Parent) -Parent) '.claude-state\hub-autopilot') }
    return $Here
}
$script:busCacheOn = $false; $script:busCachePath = '';$script:busCacheState = 'off'; $script:busCacheHits = 0; $script:busCacheMisses = 0; $script:busCacheStored = 0; $script:busCacheSaveErr = ''
$script:busCacheOidMismatch = 0; $script:busCacheNotStored = 0; $script:busCacheTmpCleaned = 0   # r2: B3 / B3 / H4 counters (each printed only when > 0)
if (-not $FixtureDir) {
    if ($BusCacheFile -ceq 'off') { }
    elseif ($BusCacheFile) { $script:busCachePath = $BusCacheFile }
    elseif ($GhExe -ceq 'gh' -and -not $PrStateFile -and -not $GhDataDir) { $script:busCachePath = Join-Path (Get-ScanStateDir $PSScriptRoot) 'cos-scan-bus-cache.json' }
}
function Get-ScanSelfSha {
    try { return ([BitConverter]::ToString([Security.Cryptography.SHA256]::HashData([IO.File]::ReadAllBytes($PSCommandPath))) -replace '-', '').ToLowerInvariant() } catch { return '' }
}
# r2 (B3): the git blob id of these bytes: hash("blob <length>" NUL bytes), SHA-1 for a 40-hex object id, SHA-256 for a 64-hex one ('' for any other length).
function Get-GitBlobOid([byte[]]$B, [int]$HexLen) {
    if ($null -eq $B) { $B = [byte[]]::new(0) }
    $hd = [Text.Encoding]::ASCII.GetBytes("blob $($B.Length)`0")
    $all = [byte[]]::new($hd.Length + $B.Length)
    [Buffer]::BlockCopy($hd, 0, $all, 0, $hd.Length); [Buffer]::BlockCopy($B, 0, $all, $hd.Length, $B.Length)
    if ($HexLen -eq 40) { $h = [Security.Cryptography.SHA1]::HashData($all) } elseif ($HexLen -eq 64) { $h = [Security.Cryptography.SHA256]::HashData($all) } else { return '' }
    return ([BitConverter]::ToString($h) -replace '-', '').ToLowerInvariant()
}
# r2 (B3): $true only when the strict UTF-8 bytes of $Text hash to the blob id $Oid (a text that is not strict UTF-8, or an oid that is not 40 / 64 lower-case hex, is $false).
function Test-BusTextOid([string]$Text, [string]$Oid) {
    if (-not ($Oid -cmatch '\A[0-9a-f]{40}(?:[0-9a-f]{24})?\z')) { return $false }
    try { $tb = [Text.UTF8Encoding]::new($false, $true).GetBytes([string]$Text) } catch { return $false }
    return [string]::Equals((Get-GitBlobOid $tb $Oid.Length), $Oid, [StringComparison]::Ordinal)
}
# r3 (B4): the bytes `git cat-file blob <oid>` printed, checked and decoded: they must hash, as a git blob, to the listed blob id and be STRICT UTF-8 (a leading UTF-8 BOM dropped, as the
# r0 read did). @{ text; err }: err is the typed reason (bus-record-blob-mismatch / bus-record-not-utf8) and text is $null then; a U+FFFD text is never made.
function ConvertFrom-BusBlob([byte[]]$B, [string]$Oid) {
    if ($null -eq $B -or -not ($Oid -cmatch '\A[0-9a-f]{40}(?:[0-9a-f]{24})?\z') -or -not [string]::Equals((Get-GitBlobOid $B $Oid.Length), $Oid, [StringComparison]::Ordinal)) { return @{ text = $null; err = 'bus-record-blob-mismatch' } }
    $tx = ConvertFrom-Utf8Strict $B
    if ($null -eq $tx) { return @{ text = $null; err = 'bus-record-not-utf8' } }
    return @{ text = $tx; err = '' }
}
# r3 (H7): a path the cache file may hold (Read-BusCache accepts exactly these); a fresh read is stored, and counted in stored:, only when its path is one of these.
function Test-BusCachePath([string]$P) { $pm = [regex]::Match($P, ('\A' + [regex]::Escape($FeedbackPath) + '/(?:[^\r\n]*/)?pr-([0-9]+)(?:-[a-z0-9-]+)?\.md\z')); return ($pm.Success -and $pm.Groups[1].Value.Length -le 18) }
# @{ state = cold | loaded | unreadable | other-commit | other-version | other-path; map = ordinal Dictionary <path> -> @{ text; oid } }
function Read-BusCache([string]$Path, [string]$Commit, [string]$SelfSha) {
    #   was (r1): $none = @{}
    $none = [Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal)
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return @{ state = 'cold'; map = $none } }
    $doc = $null
    try {
        $txt = Read-SeamUtf8 $Path
        if ($null -eq $txt -or [string]::IsNullOrWhiteSpace($txt)) { return @{ state = 'unreadable'; map = $none } }
        $doc = [System.Text.Json.JsonDocument]::Parse($txt)
        $root = $doc.RootElement
        if ($root.ValueKind -ne [System.Text.Json.JsonValueKind]::Object) { return @{ state = 'unreadable'; map = $none } }
        $top = @{}   # names are checked ordinally against the list below before they are stored, so case never merges two names here
        foreach ($tp in $root.EnumerateObject()) {
            if ([Array]::IndexOf([string[]]@('schema', 'scan_sha', 'bus_commit', 'feedback_path', 'entries'), [string]$tp.Name) -lt 0 -or $top.ContainsKey([string]$tp.Name)) { return @{ state = 'unreadable'; map = $none } }
            $top[[string]$tp.Name] = $tp.Value
        }
        foreach ($k in @('schema', 'scan_sha', 'bus_commit', 'feedback_path')) { if (-not $top.ContainsKey($k) -or $top[$k].ValueKind -ne [System.Text.Json.JsonValueKind]::String) { return @{ state = 'unreadable'; map = $none } } }
        if (-not $top.ContainsKey('entries') -or $top['entries'].ValueKind -ne [System.Text.Json.JsonValueKind]::Array) { return @{ state = 'unreadable'; map = $none } }
        #   was (r1): 'cos-scan-bus-cache.v1'
        if (-not [string]::Equals($top['schema'].GetString(), 'cos-scan-bus-cache.v2', [StringComparison]::Ordinal)) { return @{ state = 'unreadable'; map = $none } }
        # the key: this script's own bytes, the bus commit, the feedback path (ordinal). An unknown self sha ('') never matches.
        if (-not $SelfSha -or -not [string]::Equals($top['scan_sha'].GetString(), $SelfSha, [StringComparison]::Ordinal)) { return @{ state = 'other-version'; map = $none } }
        if (-not [string]::Equals($top['bus_commit'].GetString(), $Commit, [StringComparison]::Ordinal)) { return @{ state = 'other-commit'; map = $none } }
        if (-not [string]::Equals($top['feedback_path'].GetString(), $FeedbackPath, [StringComparison]::Ordinal)) { return @{ state = 'other-path'; map = $none } }
        #   was (r1): $map = @{}   (B1: case-insensitive, so a/pr-7.md and A/pr-7.md were one key)
        $map = [Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal)
        $strict = [Text.UTF8Encoding]::new($false, $true)
        $pathRx = '\A' + [regex]::Escape($FeedbackPath) + '/(?:[^\r\n]*/)?pr-([0-9]+)(?:-[a-z0-9-]+)?\.md\z'
        foreach ($en in $top['entries'].EnumerateArray()) {
            if ($en.ValueKind -ne [System.Text.Json.JsonValueKind]::Object) { return @{ state = 'unreadable'; map = $none } }
            $ef = @{}   # names checked ordinally first, as above
            foreach ($ep in $en.EnumerateObject()) {
                #   was (r1): @('path', 'pr', 'b64', 'sha256')
                if ([Array]::IndexOf([string[]]@('path', 'pr', 'oid', 'b64'), [string]$ep.Name) -lt 0 -or $ef.ContainsKey([string]$ep.Name)) { return @{ state = 'unreadable'; map = $none } }
                $ef[[string]$ep.Name] = $ep.Value
            }
            foreach ($k in @('path', 'oid', 'b64')) { if (-not $ef.ContainsKey($k) -or $ef[$k].ValueKind -ne [System.Text.Json.JsonValueKind]::String) { return @{ state = 'unreadable'; map = $none } } }
            if (-not $ef.ContainsKey('pr') -or $ef['pr'].ValueKind -ne [System.Text.Json.JsonValueKind]::Number) { return @{ state = 'unreadable'; map = $none } }
            $epath = $ef['path'].GetString(); $eoid = $ef['oid'].GetString(); $epr = 0L
            if (-not $ef['pr'].TryGetInt64([ref]$epr)) { return @{ state = 'unreadable'; map = $none } }
            if (-not ($eoid -cmatch '\A[0-9a-f]{40}(?:[0-9a-f]{24})?\z')) { return @{ state = 'unreadable'; map = $none } }
            $pm = [regex]::Match($epath, $pathRx)
            # the pr is the number the path names (pr-007.md names 7, as the record loop reads it); a path of more than 18 digits is never written, so it is never read either
            if (-not $pm.Success -or $pm.Groups[1].Value.Length -gt 18 -or [long]::Parse($pm.Groups[1].Value, $inv) -ne $epr -or $map.ContainsKey($epath)) { return @{ state = 'unreadable'; map = $none } }
            $eb = [Convert]::FromBase64String($ef['b64'].GetString())   # throws on bad base64 (caught: unreadable)
            #   was (r2): $etx = $strict.GetString($eb)   (kept a leading BOM as U+FEFF where the live read dropped it: fable r2 note)
            $etx = ConvertFrom-Utf8Strict $eb; if ($null -eq $etx) { return @{ state = 'unreadable'; map = $none } }   # r3: decoded exactly as a live read; not strict UTF-8 = unreadable
            #   was (r1): the entry's own sha256 of its bytes. r2 (B3): its bytes must hash to its oid (a self-inconsistent entry spoils the whole file); the hit test then needs that oid
            #   to be the blob id the pinned commit lists for the path.
            if (-not [string]::Equals((Get-GitBlobOid $eb $eoid.Length), $eoid, [StringComparison]::Ordinal)) { return @{ state = 'unreadable'; map = $none } }
            $map[$epath] = @{ text = $etx; oid = $eoid; bytes = $eb }   # r3: the blob bytes (the hit test hashes them; Save-BusCache writes them)
        }
        return @{ state = 'loaded'; map = $map }
    } catch { return @{ state = 'unreadable'; map = $none } } finally { if ($null -ne $doc) { $doc.Dispose() } }
}
# r2 (H4, key fable r1 H4): a scan killed between the temp write and the rename leaves <leaf>.tmp-<pid>. Such a file of a pid that is not running, or older than 1 h, is deleted here (the
# file is never read: Read-BusCache opens the cache path only). Only <leaf>.tmp-<1..9 digits> in the cache's own folder is touched; this run's own pid is never touched.
function Clear-BusCacheTmp([string]$Path) {
    try {
        $dir = Split-Path -Parent $Path; if (-not $dir) { $dir = '.' }
        $leaf = Split-Path -Leaf $Path
        if (-not $leaf -or -not (Test-Path -LiteralPath $dir -PathType Container)) { return }
        foreach ($tf in @(Get-ChildItem -LiteralPath $dir -File -ErrorAction SilentlyContinue)) {
            if (-not $tf.Name.StartsWith("$leaf.tmp-", [StringComparison]::Ordinal)) { continue }
            $tm = [regex]::Match($tf.Name.Substring($leaf.Length), '\A\.tmp-([0-9]{1,9})\z')
            if (-not $tm.Success) { continue }
            $tpid = [int]$tm.Groups[1].Value
            if ($tpid -eq $PID) { continue }
            $alive = $null -ne (Get-Process -Id $tpid -ErrorAction SilentlyContinue)
            if ((-not $alive) -or $tf.LastWriteTimeUtc -lt [datetime]::UtcNow.AddHours(-1)) {
                try { [IO.File]::Delete($tf.FullName); $script:busCacheTmpCleaned++ } catch { }
            }
        }
    } catch { }
}
# Writes every record text this run holds for $Commit (hits and fresh reads, each bound to its listed blob id); temp file + rename. A failed write only costs re-reads (save:failed).
function Save-BusCache([string]$Path, [string]$Commit, [string]$SelfSha, $Texts) {
    if (-not $SelfSha) { $script:busCacheSaveErr = 'self-sha-unknown'; return }
    $tmp = "$Path.tmp-$PID"
    try {
        $strict = [Text.UTF8Encoding]::new($false, $true)
        $ents = [Collections.Generic.List[object]]::new()
        $keysSorted = [string[]]@($Texts.Keys); [Array]::Sort($keysSorted, [StringComparer]::Ordinal)   # ordinal order: the same bytes for the same texts on every run
        foreach ($k in $keysSorted) {
            # only a path Read-BusCache accepts is written (the same pattern), so a written file is never unreadable for its own paths; any other record is read live every run (never cached)
            $pm = [regex]::Match($k, ('\A' + [regex]::Escape($FeedbackPath) + '/(?:[^\r\n]*/)?pr-([0-9]+)(?:-[a-z0-9-]+)?\.md\z')); if (-not $pm.Success -or $pm.Groups[1].Value.Length -gt 18) { continue }
            $tv = $Texts[$k]
            #   was (r2): if (-not (Test-BusTextOid ([string]$tv.text) ([string]$tv.oid))) { continue }; $b = $strict.GetBytes([string]$tv.text)
            # r3: the entry is the blob's own BYTES, written only when they hash to its listed blob id
            $b = [byte[]]$tv.bytes
            if ($null -eq $b -or -not ([string]$tv.oid -cmatch '\A[0-9a-f]{40}(?:[0-9a-f]{24})?\z') -or -not [string]::Equals((Get-GitBlobOid $b ([string]$tv.oid).Length), [string]$tv.oid, [StringComparison]::Ordinal)) { continue }
            #   was (r1): [ordered]@{ path = $k; pr = ...; b64 = ...; sha256 = (Get-Utf8Sha $b) }
            $ents.Add([ordered]@{ path = $k; pr = [long]$pm.Groups[1].Value; oid = [string]$tv.oid; b64 = [Convert]::ToBase64String($b) })
        }
        $docOut = [ordered]@{ schema = 'cos-scan-bus-cache.v2'; scan_sha = $SelfSha; bus_commit = $Commit; feedback_path = $FeedbackPath; entries = $ents }
        $dir = Split-Path -Parent $Path
        if ($dir -and -not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
        [IO.File]::WriteAllText($tmp, (ConvertTo-Json -InputObject $docOut -Depth 5 -Compress), [Text.UTF8Encoding]::new($false))
        [IO.File]::Move($tmp, $Path, $true)
    } catch {
        $script:busCacheSaveErr = ([string]$_.Exception.Message -replace '\s+', ' ')
        try { if (Test-Path -LiteralPath $tmp) { Remove-Item -LiteralPath $tmp -Force -ErrorAction SilentlyContinue } } catch { }
    }
}

if ($FixtureDir) {
    $refLabel = "fixture:$FixtureDir"
    if (-not (Test-Path -LiteralPath $FixtureDir -PathType Container)) {
        $out.Add('UNKNOWN pr=- reason=fixture-dir-missing'); $counts.unknown++
    } else {
        foreach ($f in (Get-ChildItem -LiteralPath $FixtureDir -Filter 'pr-*.md' -File)) {
            $fid = Get-FeedbackFileId $f.Name '^'
            if ($null -eq $fid) { continue }
            $fnum = 0
            if ($fid.num -cmatch '\A[0-9]+\z' -and [int]::TryParse($fid.num, [Globalization.NumberStyles]::None, $inv, [ref]$fnum)) {
                $files.Add(@{ pr = $fnum; agent = $fid.agent; source = $f.Name; text = [IO.File]::ReadAllText($f.FullName, [Text.Encoding]::UTF8) })
            } else { $out.Add("UNKNOWN pr=- reason=bus-record-pr-unparseable path=$(Format-BusTok $f.Name)"); $counts.unknown++ }
        }
    }
} else {
    $rv = BusGit @('rev-parse', '--verify', '--quiet', "$Ref^{commit}")
    if (-not $rv.ok -or -not $rv.out.Trim()) {
        $out.Add("UNKNOWN pr=- reason=bus-ref-missing ref=$Ref bus=$BusRoot $(Format-BusErr $rv.err)"); $counts.unknown++   # r3: one line (was: $($rv.err.Trim()))
    } else {
        $busCommit = $rv.out.Trim().Substring(0, 8)
        # COS-SCAN-BUS-PHASE-BUDGET-1 r1: the records are listed and read at the FULL commit rev-parse resolved (was: -Ref on every call, so a fetch during the run could mix two commits),
        # which is also the bus cache key. A rev-parse answer that is not a full sha keeps -Ref (as before) and turns the bus cache off for this run (state no-commit).
        # r2 (H3, keys fable r1 H3 / opus r1 H1): committed= and the per-record commit-time reads name the same pin ($script:busPin), so no git read of this run names -Ref once it resolved.
        $busFull = $rv.out.Trim()
        $busSpec = if ($busFull -cmatch '\A[0-9a-f]{40}(?:[0-9a-f]{24})?\z') { $busFull } else { $Ref }
        $script:busPin = $busSpec
        #   was (r1): $cd = BusGit @('log', '-1', '--format=%cI', $Ref)
        $cd = BusGit @('log', '-1', '--format=%cI', $busSpec)
        if ($cd.ok) { $busCommitted = Fmt (ToUtc $cd.out.Trim()) }
        #   was (r0): $ls = BusGit @('ls-tree', '-r', '--name-only', $Ref, '--', "$FeedbackPath/")
        #   was (r1): $ls = BusGit @('ls-tree', '-r', '--name-only', $busSpec, '--', "$FeedbackPath/")
        # r2 (B2 / B3): -z (git never quotes a path, so a non-ASCII path is listed as itself) and no --name-only (each entry names its blob id, which binds the cache).
        #   was (r2): $ls = BusGit @('ls-tree', '-r', '-z', $busSpec, '--', "$FeedbackPath/")   (decoded leniently: an invalid path byte became U+FFFD, key opus r2 B5)
        $ls = BusGitBytes @('ls-tree', '-r', '-z', $busSpec, '--', "$FeedbackPath/")   # r3 (B5): raw bytes; each entry is decoded strictly below
        if (-not $ls.ok) {
            #   was (r0..r2): $out.Add("UNKNOWN pr=- reason=ls-tree-failed $($ls.err.Trim())"); $counts.unknown++
            $out.Add("UNKNOWN pr=- reason=ls-tree-failed $(Format-BusErr $ls.err)"); $counts.unknown++   # r3: one line
        } else {
            #   was (r0): foreach ($path in ...) { if ($path -match '/pr-(\d+)\.md$') { $script:busPaths++; if (partial or budget spent) { partial; continue }; $n = [int]$Matches[1]
            #   was (r0):     $sh = BusGit @('show', "${Ref}:$path"); if ($sh.ok) { $files.Add(@{ pr = $n; text = $sh.out; path = $path }) } else { $files.Add(@{ pr = $n; err = "git-show-failed ..." }) } } }
            # r1: (1) list every record (same match, same of=); (2) serve every cache hit (no call); (3) read the misses NEWEST PR FIRST under the bus share AND the budget; a record the
            # share left unread gets an err entry (its PR's row is UNKNOWN reason=bus-share-exhausted); a record the whole budget left unread gets no entry (partial, as before);
            # (4) $files keeps the ls-tree order, as before; (5) the cache file is rewritten for this commit.
            #   was (r1): $busSelfSha = ''; $busCacheMap = @{}
            $busSelfSha = ''; $busCacheMap = [Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal)   # r2 (B1): ordinal
            if ($script:busCachePath) {
                if ($busSpec -ceq $busFull) {
                    $script:busCacheOn = $true; $busSelfSha = Get-ScanSelfSha
                    $bcl = Read-BusCache $script:busCachePath $busFull $busSelfSha; $script:busCacheState = [string]$bcl.state; $busCacheMap = $bcl.map
                    Clear-BusCacheTmp $script:busCachePath   # r2 (H4)
                } else { $script:busCacheState = 'no-commit' }
            }
            $busRecs = [Collections.Generic.List[object]]::new()
            #   was (r1): foreach ($path in ($ls.out -split "\r?\n")) { if ($path -match '/pr-(\d+)\.md$') { $script:busPaths++; $busRecs.Add(@{ i = $busRecs.Count; n = [int]$Matches[1]; path = $path }) } }
            # r2 (B2, key fable r1 B2): the [int] cast threw inside the Add argument for a number above Int32, so the record was dropped with NO row. Now every listed record ends in a row:
            # a number that is not ASCII digits within Int32 is typed `UNKNOWN pr=- reason=bus-record-pr-unparseable path=<path>` (exit 20; the path's non-printable / non-ASCII bytes and
            # blanks are written as '_'), and an entry ls-tree printed in a shape this loop does not know is typed `reason=ls-tree-entry-unparseable`. The record match is r0's.
            #   was (r2): foreach ($lsEnt in ($ls.out -split "`0")) { if (-not $lsEnt) { continue }; ...
            # r3 (B5, key opus r2): the entries are split on NUL BYTES and each is decoded as STRICT UTF-8. An entry that is not well-formed UTF-8 gets `UNKNOWN pr=- reason=bus-record-path-
            # undecodable path=<its path, decoded leniently, printable ASCII>` (exit 20) and is never read, so every path below is the exact image of its bytes: no two entries share a key.
            $lsB = [byte[]]$ls.bytes; if ($null -eq $lsB) { $lsB = [byte[]]::new(0) }
            $lsStrict = [Text.UTF8Encoding]::new($false, $true)
            $lsEnts = [Collections.Generic.List[string]]::new()
            $lsAt = 0
            while ($lsAt -lt $lsB.Length) {
                $lsNul = [Array]::IndexOf($lsB, [byte]0, $lsAt); if ($lsNul -lt 0) { $lsNul = $lsB.Length }
                if ($lsNul -gt $lsAt) {
                    $lsTxt = $null; try { $lsTxt = $lsStrict.GetString($lsB, $lsAt, $lsNul - $lsAt) } catch { $lsTxt = $null }
                    if ($null -eq $lsTxt) {
                        $lsLen = [Text.Encoding]::UTF8.GetString($lsB, $lsAt, $lsNul - $lsAt)
                        $lsLm = [regex]::Match($lsLen, '\t(.+)\z', [Text.RegularExpressions.RegexOptions]::Singleline)
                        $lsShown = if ($lsLm.Success) { $lsLm.Groups[1].Value } else { $lsLen }
                        if ($null -ne (Get-FeedbackFileId $lsShown '/')) { $script:busPaths++ }   # of= counts it as a listed record when it has a record's shape
                        $out.Add("UNKNOWN pr=- reason=bus-record-path-undecodable path=$(Format-BusTok $lsShown)"); $counts.unknown++
                    } else { $lsEnts.Add($lsTxt) }
                }
                $lsAt = $lsNul + 1
            }
            foreach ($lsEnt in $lsEnts) {
                #   was (r3): $lsm = [regex]::Match($lsEnt, '\A[0-7]{6} ([a-z]+) ...', ...)   (the mode was matched, not kept: key luna r3 B1)
                $lsm = [regex]::Match($lsEnt, '\A(?<mode>[0-7]{6}) ([a-z]+) ([0-9a-f]{40}(?:[0-9a-f]{24})?)\t(.+)\z', [Text.RegularExpressions.RegexOptions]::Singleline)   # r4: named mode group
                $path = if ($lsm.Success) { $lsm.Groups[3].Value } else { $lsEnt }
                $fid = Get-FeedbackFileId $path '/'
                if ($null -ne $fid) {
                    $busNumTxt = $fid.num
                    $script:busPaths++   # COS-SCAN-REST-BUDGET-1 r2: of=
                    $busNum = 0
                    $pathTok = $path -replace '[^\x21-\x7E]', '_'
                    if (-not $lsm.Success) { $out.Add("UNKNOWN pr=- reason=ls-tree-entry-unparseable path=$pathTok"); $counts.unknown++ }
                    elseif ($busNumTxt -cmatch '\A[0-9]+\z' -and [int]::TryParse($busNumTxt, [Globalization.NumberStyles]::None, $inv, [ref]$busNum)) {
                        # the blob id binds the cache (B3); a non-blob entry (a submodule) has none, so it is never cached
                        # r4 (key luna r3 B1): a record is a REGULAR FILE, mode 100644 or 100755 AND type blob. A symlink (120000 blob: its bytes are the link target), a gitlink
                        # (160000 commit) or any other mode gets no oid, so it is never read, cached or parsed; its PR's row is UNKNOWN reason=non-regular-entry (below).
                        #   was (r3): ... oid = $(if ($lsm.Groups[1].Value -ceq 'blob') { $lsm.Groups[2].Value } else { '' }) })   (the type alone: a symlink was read)
                        $busMode = $lsm.Groups['mode'].Value; $busType = $lsm.Groups[1].Value
                        $busRegular = (($busMode -ceq '100644') -or ($busMode -ceq '100755')) -and ($busType -ceq 'blob')
                        $busRecs.Add(@{ i = $busRecs.Count; n = [int]$busNum; path = $path; agent = $fid.agent; oid =$(if ($busRegular) { $lsm.Groups[2].Value } else { '' }); mode = $busMode; type = $busType })
                    } else { $out.Add("UNKNOWN pr=- reason=bus-record-pr-unparseable path=$pathTok"); $counts.unknown++ }
                }
            }
            #   was (r1): $busGot = @{}; $busTexts = @{}; ...   ($busGot keys are ints, the ls-tree index; $busTexts keyed the path case-insensitively: B1)
            $busGot = @{}; $busTexts = [Collections.Generic.Dictionary[string, object]]::new([StringComparer]::Ordinal); $busMissRecs = [Collections.Generic.List[object]]::new()
            foreach ($br in $busRecs) {
                #   was (r1): if ($script:busCacheOn -and $busCacheMap.ContainsKey($br.path)) { <hit> } else { <miss> }
                # r2 (B3, key luna r1 B1): a hit needs the entry's oid AND the git blob hash of its text to equal the blob id this commit lists for this exact path (ordinal); else a miss.
                $bce = $null; $bHit = $false
                if ($script:busCacheOn -and $br.oid -and $busCacheMap.TryGetValue([string]$br.path, [ref]$bce)) {
                    #   was (r2): if (<oid equal> -and (Test-BusTextOid ([string]$bce.text) ([string]$br.oid))) { $bHit = $true } else { $script:busCacheOidMismatch++ }
                    # r3: the entry's BYTES must hash to the listed blob id (its text is their strict decode, made when the file was read)
                    if ([string]::Equals([string]$bce.oid, [string]$br.oid, [StringComparison]::Ordinal) -and [string]::Equals((Get-GitBlobOid ([byte[]]$bce.bytes) ([string]$br.oid).Length), [string]$br.oid, [StringComparison]::Ordinal)) { $bHit = $true } else { $script:busCacheOidMismatch++ }
                }
                if ($bHit) { $btx = [string]$bce.text; $busGot[$br.i] = @{ pr = $br.n; text = $btx; path = $br.path }; $busTexts[[string]$br.path] = @{ bytes = [byte[]]$bce.bytes; oid = [string]$br.oid }; $script:busCacheHits++ }
                #   was (r2): else { $busMissRecs.Add($br); ... }   (a non-blob entry was read by its path)
                #   was (r3): elseif (-not $br.oid) { $busGot[$br.i] = @{ pr = $br.n; err = 'bus-record-not-blob' } }   (a 120000 symlink is type blob, so it was read: key luna r3 B1)
                elseif (-not $br.oid) { $busGot[$br.i] = @{ pr = $br.n; err = "non-regular-entry mode=$($br.mode) type=$($br.type)" } }   # r4: never read; mode and type are ASCII ([0-7]{6}, [a-z]+)
                else { $busMissRecs.Add($br); if ($script:busCacheOn) { $script:busCacheMisses++ } }
            }
            $busShareTxt = $script:busShareSec.ToString('0.###', $inv)
            foreach ($br in @($busMissRecs | Sort-Object -Descending -Property @{ Expression = { [int]$_.n } }, @{ Expression = { [int]$_.i } })) {
                if ($script:partial -or (Test-BudgetSpent)) { $script:partial = $true; continue }   # r2: the budget is spent: the rest of the bus is not read (a partial, blind run)
                if (Test-BusShareSpent) { $busGot[$br.i] = @{ pr = $br.n; err = "bus-share-exhausted share_s=$busShareTxt" }; $script:busShareUnread++; continue }
                #   was (r1 / r2): $sh = BusGitShow "${busSpec}:$($br.path)"; if ($sh.ok) { $busGot[$br.i] = @{ pr = $br.n; text = $sh.out; path = $br.path }; <stored only when the text hashed to the oid> }
                # r3 (B4 / B5): read by the listed blob id, as bytes. A text is used ONLY when those bytes hash to that id and are strict UTF-8; otherwise the record is UNKNOWN with the
                # reason (never the lenient text, never NOASK). r3 (H7): stored, and counted in stored:, only when Save-BusCache writes it; any other read is ,not_stored:<n>.
                $sh = BusCatBlob ([string]$br.oid)
                if ($sh.ok) {
                    $bv = ConvertFrom-BusBlob ([byte[]]$sh.bytes) ([string]$br.oid)
                    if ($bv.err) { $busGot[$br.i] = @{ pr = $br.n; err = [string]$bv.err }; if ($script:busCacheOn) { $script:busCacheNotStored++ } }
                    else {
                        $busGot[$br.i] = @{ pr = $br.n; text = [string]$bv.text; path = $br.path }
                        if ($script:busCacheOn) { if (Test-BusCachePath ([string]$br.path)) { $busTexts[[string]$br.path] = @{ bytes = [byte[]]$sh.bytes; oid = [string]$br.oid }; $script:busCacheStored++ } else { $script:busCacheNotStored++ } }
                    }
                }
                elseif (-not (Test-BudgetSpent) -and (Test-BusShareSpent)) { $busGot[$br.i] = @{ pr = $br.n; err = "bus-share-exhausted share_s=$busShareTxt" }; $script:busShareUnread++ }   # the share cut this call short
                #   was (r0..r2): else { $busGot[$br.i] = @{ pr = $br.n; err = "git-show-failed $($sh.err.Trim())" } }
                else { $busGot[$br.i] = @{ pr = $br.n; err = "bus-blob-read-failed $(Format-BusErr $sh.err)" } }   # r3: the read is cat-file; its error is one line
            }
            foreach ($br in $busRecs) { if ($busGot.ContainsKey($br.i)) { $busGot[$br.i].agent = $br.agent; if ($br.agent) { $busGot[$br.i].source = Format-BusTok ([string]$br.path) }; $files.Add($busGot[$br.i]) } }
            if ($script:busCacheOn -and ($script:busCacheStored -gt 0 -or $script:busCacheState -cne 'loaded')) { Save-BusCache $script:busCachePath $busFull $busSelfSha $busTexts }
        }
    }
}
$script:busReadMs = [long]$script:runClock.ElapsedMilliseconds   # COS-SCAN-BUS-PHASE-BUDGET-1 r1: phase_ms busread (the end of the record read; phaseMs is created further down)
#   was: if ($out.Count -eq 0 -and $files.Count -eq 0) {
if ($out.Count -eq 0 -and $files.Count -eq 0 -and -not $script:partial) {   # COS-SCAN-REST-BUDGET-1 r2: a bus left unread by a spent budget is the partial row's, not "no feedback files"
    # A valid ref/dir with no feedback files is suspicious, not clean: unknown is never none.
    $out.Add("UNKNOWN pr=- reason=no-feedback-files path=$FeedbackPath"); $counts.unknown++
}

# ---------------------------------------------------------------- COS-SCAN-REST-BUDGET-1: the budget, read once (`gh api rate_limit` does not count against any limit)
# Live runs only (a fixture run makes no gh call). The refusal itself is lazy (Test-LiveBudget, at the first live read): a run that needs no live read (every PR resolved from -PrStateFile) is never refused.
if (-not $FixtureDir -and $files.Count -gt 0) {
    $script:budget.attempted = $true
    #   was: $script:budget.floor = Get-GraphqlFloor $files.Count   (sized by bus files: 185 files -> floor 1112, for ~25 PRs that need a live read; resized below once the PR-state list is known)
    $script:budget.floor = Get-GraphqlFloor 0
    $rl = GhCall 'rate_limit' @('api', 'rate_limit')
    if ($rl.ok) {
        try {
            $rlj = $rl.out | ConvertFrom-Json
            $rc = $rlj.resources.core; $rg = $rlj.resources.graphql
            if ($null -ne $rc -and $null -ne $rg -and $null -ne $rc.remaining -and $null -ne $rg.remaining) {
                $script:budget.restRem = [int64]$rc.remaining; $script:budget.restLim = [int64]$rc.limit
                $script:budget.gqlRem = [int64]$rg.remaining; $script:budget.gqlLim = [int64]$rg.limit
                $script:budget.read = $true
            }
        } catch { $script:budget.read = $false }
    }
}

# ---------------------------------------------------------------- PR states (one call; r1)
# A green-header file with no ask text is only probed for a comment ask when its PR is OPEN, and a CLOSED / MERGED file with only a verdict-level ask needs no per-PR call: both
# decisions come from this map. A map that cannot be read is a blind scan (UNKNOWN pr=-, exit 20); the per-PR path then still runs for every file that carries an ask.
$stateMap = $null
$mergedWhen = @{}   # COS-READERS-ALL-ADVISORS-1: merge time of each MERGED entry of the state list
$script:cosGuardEmpty = $false  # COS-SCAN-REST-BUDGET-1 r3: $true once GHPR's guard returned a REST-confirmed EMPTY list in this run
if (-not $FixtureDir -and $files.Count -gt 0) {
    $listRaw = ''; $listErr = ''
    if ($PrStateFile) {
        try { $listRaw = [IO.File]::ReadAllText($PrStateFile, [Text.Encoding]::UTF8) } catch { $listErr = "state-file-unreadable $($_.Exception.Message)" }
    } else {
        #   was: $gl = Exec 'gh' @('pr', 'list', '--repo', $Repo, '--state', 'all', '--limit', '5000', '--json', 'number,state') $GhTimeoutSec
        # COS-SCAN-REST-BUDGET-1: counted (kind list) and run through -GhExe; below the budget floor the call is not made (the scan-level rate-limit row says why; every PR that needs a live read gets its own row).
        if (-not (Test-LiveBudget)) { $listErr = 'rate-limit-refused' }
        else {
            $gl = GhCall 'list' @('pr', 'list', '--repo', $Repo, '--state', 'all', '--limit', '5000', '--json', 'number,state,mergedAt')   # COS-READERS-ALL-ADVISORS-1: mergedAt, for the recently merged threads
            if ($gl.ok) { $listRaw = $gl.out } else { $listErr = "gh-failed $($gl.err.Trim() -replace '\s+', ' ')" }
        }
    }
    if (-not $listErr) {
        try {
            $map = @{}
            #   was: foreach ($it in @($listRaw | ConvertFrom-Json)) { if ($null -ne $it -and $null -ne $it.number -and $it.state) { $map[[int]$it.number] = ([string]$it.state).Trim().ToUpperInvariant() } }
            # r3 (key sol r2 B1, blocker; the base had the same shape): the list is a HINT the scan acts on (a known non-OPEN state skips the comment read, and only OPEN entries enter the thread
            # pass), so a list it cannot fully trust is a failed list (UNKNOWN pr=- reason=pr-state-list-failed list-entry-..., exit 20), never a partial map. Was: any non-empty state was kept
            # as written, so a state of "OP<FF>EN" (U+FFFD after the base decoding) was neither OPEN nor CLOSED: a green bus record got NOASK and the PR left the thread pass (an unanswered
            # owner ACK REQUIRED comment, exit 0). Every entry must now be an object with a positive JSON integer number and a state of ASCII letters (case forgiven; r3 fix 2 below refuses outer blanks too, fable r3 note)
            # that names OPEN, CLOSED or MERGED; an entry without them, a non-object entry and one PR listed twice with two states fail the whole list. The state text is never echoed.
            # r3 fix 1 (adversary pass 5d709d03 A1, introduced blocker; A2 pre-existing): an if-expression UNROLLED "number":[2470] to 2470, and ConvertFrom-Json forgave an object root, a
            # duplicate or case-variant key and a trailing comma. Now $num is assigned directly (an array stays an array and fails the type check), and the whole text must equal, after
            # removing JSON blanks (space, tab, CR, LF), the canonical list rebuilt from the parsed entries: an array root, exactly the keys "number" then "state" in that case, one of each.
            # r4 (key sol r3 S1, blocker): ConvertFrom-Json accepted '[...]' + a trailing NUL, and the canonical compare below was the culture-sensitive -cne, which IGNORES a NUL (and a
            # U+200B / U+00AD / U+FEFF), so the malformed text read as a trusted CLOSED hint: NOASK and the PR left the thread pass, exit 0. Now (a) any control character other than the
            # JSON blanks tab / CR / LF (C0, DEL, C1) refuses the text BEFORE it is parsed, and (b) the compare is ordinal. Both fail the WHOLE list (pr=-, exit 20), never a partial hint.
            if ([regex]::IsMatch([string]$listRaw, '[\p{Cc}-[\t\n\r]]')) { throw 'list-entry-malformed control-char' }
            $canon = [Text.StringBuilder]::new('['); $nEnt = 0
            # COS-READERS-ALL-ADVISORS-1: the merge time rides in the same list; it is read per entry and taken out of the text before the shape compare below (gh writes it first).
            $mergedSeen = @{}; $mergedBad = 0
            if (([string]$listRaw) -cmatch '"mergedAt"[^{}]*"mergedAt"') { $mergedBad++ }   # a repeated key: the parser would silently keep one
            $listShape = ([string]$listRaw) -creplace '"mergedAt":(?:null|"[0-9TZ:.+\-]{1,40}"),', '' -creplace ',"mergedAt":(?:null|"[0-9TZ:.+\-]{1,40}")', ''
            foreach ($it in @($listRaw | ConvertFrom-Json)) {
                $num = $null; if ($it -is [Management.Automation.PSCustomObject]) { $num = $it.number }
                if (-not (($num -is [long] -or $num -is [int]) -and $num -ge 1 -and $num -le [int]::MaxValue)) { throw 'list-entry-malformed number' }
                $stRaw = $it.state
                #   was (r3 fix 1, fb5690ce): '\A[ \t\r\n]*([A-Za-z]+)[ \t\r\n]*\z' (outer blanks forgiven). Adversary pass fb5690ce A1 (introduced blocker): ConvertFrom-Json accepts a RAW
                # LF / CR / tab inside a string, the regex took it as an outer blank and the blank-stripping canonical compare removed it, so "<LF>CLOSED" was trusted as CLOSED.
                # r3 fix 2: the state must be ASCII letters ONLY, nothing around them (gh never pads it), so a blank of any kind inside the quotes fails the list.
                $stm = if ($stRaw -is [string]) { [regex]::Match($stRaw, '\A([A-Za-z]+)\z') } else { $null }
                $st = if ($null -ne $stm -and $stm.Success) { $stm.Groups[1].Value.ToUpperInvariant() } else { '' }
                if ($st -cnotin @('OPEN', 'CLOSED', 'MERGED')) { throw "list-entry-malformed state number=$num" }
                if ($map.ContainsKey([int]$num) -and -not [string]::Equals([string]$map[[int]$num], $st, [StringComparison]::Ordinal)) { throw "list-entry-malformed duplicate number=$num" }   # r4 (sol r3 S1 class): ordinal
                $map[[int]$num] = $st
                if ($st -cne 'MERGED' -and $null -ne $it.PSObject.Properties['mergedAt'] -and $null -ne $it.mergedAt) { $mergedBad++ }   # r2 (adversary 1e1ecaac:A14): a merge time on a PR that is not merged
                if ($st -ceq 'MERGED') {
                    $mp = $it.PSObject.Properties['mergedAt']
                    if ($null -ne $mp) {
                        $mw = ToUtc $mp.Value
                        if ($null -eq $mw -or $mw -gt $script:windowNow.AddMinutes(10)) { $mergedBad++ }   # r2 (A14): a merge in the future is no merge time (10 min: two clocks)
                        elseif (-not $mergedSeen.ContainsKey([int]$num)) { $mergedSeen[[int]$num] = $mw }
                        elseif ($mergedSeen[[int]$num] -ne $mw) { $mergedBad++; if ($mw -gt $mergedSeen[[int]$num]) { $mergedSeen[[int]$num] = $mw } }   # two times for one PR: neither is trusted
                    }
                    elseif (-not $PrStateFile -and $GhExe -ceq 'gh') { $mergedBad++ }   # the real list was asked for mergedAt; a seam list without it names no merged threads
                }
                [void]$canon.Append($(if ($nEnt -gt 0) { ',' } else { '' })).Append('{"number":').Append(([long]$num).ToString($inv)).Append(',"state":"').Append($stm.Groups[1].Value).Append('"}'); $nEnt++
            }
            [void]$canon.Append(']')
            #   was (r3): if (($listRaw -creplace '[ \t\r\n]', '') -cne $canon.ToString()) { throw 'list-entry-malformed shape' }   (culture compare: a NUL / U+200B / U+00AD compared equal; key sol r3 S1)
            if (-not [string]::Equals(($listShape -creplace '[ \t\r\n]', ''), $canon.ToString(), [StringComparison]::Ordinal)) { throw 'list-entry-malformed shape' }   # r3 fix 1 (A1 / A2): array root, exact keys, no duplicate, no trailing comma; r4 (sol r3 S1): ORDINAL
            $stateMap = $map
            $mergedWhen = $mergedSeen
            # COS-READERS-ALL-ADVISORS-1: a cut list, or a merged PR with no readable merge time, may hide a recently merged thread: blind, never clean
            if ($nEnt -ge 5000) { $out.Add("UNKNOWN pr=- reason=merged-list-cut entries=$nEnt limit=5000"); $counts.unknown++ }
            if ($mergedBad -gt 0) { $out.Add("UNKNOWN pr=- reason=merged-list-unreadable entries=$mergedBad"); $counts.unknown++ }
        } catch { $listErr = $(if ([string]$_.Exception.Message -clike 'list-entry-malformed*') { [string]$_.Exception.Message } else { 'json-unparsable' }) }
    }
    # GH-PR-LIST-GRAPHQL-EMPTY-FAILCLOSED-1 r1: a live list that answered with ZERO PRs is cross-checked against REST (one `gh api repos/<repo>/pulls?state=all&per_page=1` through -GhExe,
    # counted as kind list) before the scan reads it as "no PR has a state": on 2026-12-14 the GraphQL list answered [] while REST had rows, and every open-PR record and thread read as
    # answered=0 with exit 0. A contradiction, an unreadable REST answer or a missing guard is a failed list (UNKNOWN pr=- reason=pr-state-list-failed gh-list-contradiction, exit 20);
    # the typed GH_PR_LIST_CONTRADICTION / GH_PR_LIST_UNVERIFIED line is printed. -PrStateFile (a test seam) is the caller's own answer and is not cross-checked.
    if (-not $listErr -and $null -ne $stateMap -and $stateMap.Count -eq 0 -and -not $PrStateFile) {
        $cosGv = $null
        try { $cosGv = Resolve-GhPrListEmpty -Repo $Repo -State 'all' -Source 'cos-open-ask-scan' -TimeoutSec $GhTimeoutSec -Runner { param([string[]]$A, [int]$T) $x = GhCall 'list' $A; [pscustomobject]@{ ok = [bool]$x.ok; out = [string]$x.out; err = [string]$x.err } } } catch { }
        if ($null -eq $cosGv -or [string]$cosGv.Verdict -cne 'EMPTY') {
            $cosGl = if ($null -ne $cosGv -and [string]$cosGv.Line) { [string]$cosGv.Line } else { 'GH_PR_LIST_UNVERIFIED source=cos-open-ask-scan list=0 rest=failed state=all reason=guard-unavailable' }
            Write-Output $cosGl
            $stateMap = $null
            $listErr = 'gh-list-contradiction ' + (($cosGl -split ' ', 2)[1])
        }
        # COS-SCAN-REST-BUDGET-1 r3 (keys fable r2 B2, opus r2): the guard's REST-confirmed EMPTY is TRUSTED (its applied KEEP contract, Test-GhPrListEmptyFailClosed row c2); remembered so
        # the list-empty rule below does not override it.
        if ($null -ne $cosGv -and [string]$cosGv.Verdict -ceq 'EMPTY' -and -not $listErr) { $script:cosGuardEmpty = $true }
    }
    # COS-SCAN-REST-BUDGET-1 r2 (goal 4): an EMPTY live list is UNKNOWN, never "no PR has a state". This block runs only when the bus holds at least one record of this repo's PRs, so a
    # list with zero PRs contradicts the bus by construction (on 2026-12-14 `gh pr list` answered [] with exit 0 while REST listed 1095 PRs; the map was then {} and the thread pass enumerated
    # no open PR: thread-only asks invisible). The map is dropped (null, as for a failed list), so no PR is trusted CLOSED / MERGED from it and every bus PR is read. -PrStateFile (a test
    # seam, the caller's own answer) is not checked. GH-PR-LIST-GRAPHQL-EMPTY-FAILCLOSED-1's REST cross-check (the block just above) already turns an empty list that REST contradicts
    # (or that it cannot verify) into UNKNOWN; this rule then fires only when REST ALSO answered zero PRs, which the bus records still contradict.
    #   was (r2): if (-not $listErr -and $null -ne $stateMap -and $stateMap.Count -eq 0 -and -not $PrStateFile) { $stateMap = $null; $listErr = "list-empty bus_files=$($files.Count)" }
    # r3 (keys fable r2 B2, opus r2 blocker): r2 fired this AFTER the guard had returned a REST-confirmed EMPTY, so a trusted empty list became UNKNOWN pr=- and exit 20, reversing GHPR's
    # applied KEEP contract (row c2). It now applies only when the guard did NOT return EMPTY. (Both branches of the guard block above either set $listErr or set cosGuardEmpty, so today this
    # rule is a backstop for a guard that answered neither, e.g. a future guard verdict this file does not know.)
    if (-not $listErr -and $null -ne $stateMap -and $stateMap.Count -eq 0 -and -not $PrStateFile -and -not $script:cosGuardEmpty) { $stateMap = $null; $listErr = "list-empty bus_files=$($files.Count)" }
    #   was: if ($listErr) { $out.Add("UNKNOWN pr=- reason=pr-state-list-failed $listErr"); $counts.unknown++ }
    if ($listErr -and $listErr -ne 'rate-limit-refused') { $out.Add("UNKNOWN pr=- reason=pr-state-list-failed $listErr"); $counts.unknown++ }   # a rate-limit refusal already wrote its own pr=- row
}

# ---------------------------------------------------------------- COS-READERS-ALL-ADVISORS-1: PRs merged in the last 14 days with no bus record
# Their threads are read by the thread pass below (explicit asks only), newest merge first. Live: from the mergedAt of the state list. Fixture: <FixtureDir>\merged-prs.json (absent = none).
$mergedRecent = @()
if ($FixtureDir) {
    $mpf = Join-Path $FixtureDir 'merged-prs.json'
    if (Test-Path -LiteralPath $mpf) {
        try {
            $mTxt = Read-SeamUtf8 $mpf; if ($null -eq $mTxt -or -not (Test-StrictGqlJson $mTxt)) { throw 'merged-prs-not-strict' }
            $mArr = ConvertFrom-SeamRowArray $mTxt
            foreach ($me in $mArr) {
                $mn = $me.number; $mw = ToUtc $me.mergedAt
                if (-not (($mn -is [int] -or $mn -is [long]) -and $mn -ge 1 -and $mn -le [int]::MaxValue) -or $null -eq $mw -or $mw -gt $script:windowNow.AddMinutes(10)) { throw 'merged-prs-entry-malformed' }
                if ($mergedWhen.ContainsKey([int]$mn)) { throw 'merged-prs-entry-repeated' }
                $mergedWhen[[int]$mn] = $mw
            }
        } catch { $out.Add('UNKNOWN pr=- reason=merged-list-unreadable entries=-'); $counts.unknown++; $mergedWhen = @{} }
    }
}
$busRecPrs = @{}; foreach ($e2 in $files) { $busRecPrs[[int]$e2.pr] = $true }
$mergedSince = $script:windowNow.AddDays(-14)
$mergedRecent = @($mergedWhen.Keys | Where-Object { $mergedWhen[$_] -ge $mergedSince -and -not $busRecPrs.ContainsKey([int]$_) } | Sort-Object -Descending -Property @{ Expression = { $mergedWhen[$_] } }, @{ Expression = { [int]$_ } })

# ---------------------------------------------------------------- COS-SCAN-REST-BUDGET-1 r2: the per-PR read cache
# WHAT: the three GraphQL texts one live read of a PR yields (Read-PrLive: vt / at / rt, the same texts the -GhDataDir seam files hold) are kept in -CacheFile, keyed by the PR number
# and the PR's REST updated_at at the time of the read. A later run serves a PR from the cache only when (1) one REST listing of every PR's updated_at (ONE paginated `gh api` call,
# ceil(PRs / 100) REST core requests, ~8 s for 1095 PRs) names the SAME updated_at (ordinal), and (2) the read is younger than -CacheMaxAgeMin (OPEN) or 4 x that (CLOSED / MERGED), which
# bounds an edit GitHub does not show in updated_at. The served texts go through EXACTLY the parser a live answer goes through (strict JSON, the same row rules), so a PR it reads gives
# the rows a live read of the same answer gives. Everything else is a miss and is read live: no cache file, an unreadable or foreign one (schema / repo), a failed or malformed listing, a
# PR the listing does not name. A read is stored only when it is complete (ok) AND not all-empty: on 2026-12-14 GraphQL answered 0 comments / reviews / threads for PRs whose REST
# comments were there (measure.md), and such a read must never be cemented. Seam runs never use it (see -CacheFile). ORDER: a run with the cache on serves every hit first (pass 1) and
# reads the misses after (pass 2, newest REST updated_at first, then the highest PR number), so a spent budget never leaves a PR unprinted whose answer was already on disk, and what
# it leaves unread is the least recently active PRs, not the open ones. The file is written whole (temp file, then a rename) every
# 10 stored reads and at the end; a lost write only costs re-reads.
$script:cacheOn = $false; $script:cachePath = ''; $script:cacheMap = @{}; $script:cacheDirty = 0; $script:cacheLoad = 'off'; $script:cacheList = 'off'
$script:cacheHits = 0; $script:cacheMisses = 0; $script:cacheStored = 0; $script:cacheEmptySkipped = 0; $script:cacheSaveErr = ''
$script:prUpdated = $null; $script:restCoreCalls = 0; $script:phaseMs = [ordered]@{}
# COS-SCAN-CACHE-HIT-TRUST-1 r2 (key luna r1 B1): IDENTITY BINDING. The cache map is keyed by PR number, but r1's entry did not say which PR or which head it was read for, so an rv=true
# entry of PR A filed under PR B's key (with B's updated_at) passed every test and served A's read as B's. Every entry now carries `pr` (the PR number it was read for, a JSON integer)
# and `head` (the PR's head commit sha from the same REST listing that gave updated_at, at the time of the read). A hit needs the stored pr to equal BOTH the key and the PR being
# scanned (ordinal, as text of an integer) and the stored head to equal this run's listed head (ordinal); anything else (a mismatch, a missing, string, float, array or object pr, a
# missing or malformed head, a PR the listing gives no head for) is NOT a hit: the PR is read live (pass 2, under the budget). An entry with no identity (every r2 / r3 / r1 entry) is
# never trusted: Read-ScanCache does not load it, and the PR is read live and re-stored with its identity. Counted as ,identity_dropped:<n> in the header (only when n > 0).
$script:prHead = $null; $script:cacheIdBad = @{}; $script:cacheIdDropped = @{}
# COS-SCAN-CACHE-HIT-TRUST-1 r3 (key luna r2 B1): LISTING CONFLICT. The paginated REST listing can hold two rows for one PR (a PR updated while the pages were read). r2 kept the row
# with the newer updated_at and, on EQUAL updated_at, silently kept the FIRST listed row's head, so an entry read at head A was served after the PR had moved to head B within the
# same timestamp second. Now, when two rows for one PR disagree on ANY field a cache entry binds (updated_at or head), the listing never picks one: the PR is in prListConflict, it
# never hits (Get-CachedLive) and its live read is never stored (Set-CachedLive), whatever the row order. Rows that agree on both are one row (a normal hit). Counted as
# ,list_conflict:<n> in the header (scanned PRs only, only when n > 0).
$script:prListConflict = @{}; $script:cacheListConflict = @{}
# COS-SCAN-CACHE-HIT-TRUST-1 r4 (key luna r3 B1, HUB RULING 20261215T0403Z: close the class): SETTLED READS ONLY. REST updated_at has one-second precision, so a change made in the SAME second
# as the listed updated_at T but AFTER the read leaves both bound fields (updated_at, head) unchanged, and r3 served the read until its TTL (luna: PR 7008 read with no comments at T,
# an owner ACK lands later in second T, the next scan served UNANSWERED while a live read says ANSWERED). RULE: a read is stored only when it BEGAN (the local clock just before its first
# GraphQL call; the start, not the end, so every page of it is covered) at least cacheSettleSec after T: one timestamp-precision unit (1 s) plus the 5 min clock disagreement the cache
# already budgets (Get-CachedLive accepts a read time up to 5 min ahead of now). Then, within that budget, every change GitHub stamped in second T or earlier happened before the read
# began, so the read holds it; and every change after the read began is stamped T + 1 s or later, so if it moves updated_at (or the head) the next listing differs and the entry is a
# miss. A read that began inside the window (or before T: a local clock behind GitHub's) is NOT stored, and the next scan reads the PR live. Get-CachedLive applies the same test to
# every entry on disk (stored read_utc = the read's start, against its own updated_at), so an entry written by an earlier scan inside the window is never served either. Counted
# as ,unsettled:<n> in the header (scanned PRs whose read was not stored, or whose entry was refused, for this reason; only when n > 0).
$script:cacheSettleSec = 301; $script:cacheUnsettled = @{}
# COS-SCAN-CACHE-HIT-TRUST-2 r1 (key luna r4 B1, HUB RULING 20261215T0732Z): the r4 rule above measures "R - T" with R on the LOCAL clock, so a local clock more than 300 s AHEAD of
# GitHub's (luna: 301 s; read at GitHub T + 0.1 s, recorded T + 301.1 s) passed it, the read was stored, an ACK later in second T was missed, and the next scan served UNANSWERED.
# CLASS: the settlement proof trusted a clock the scan cannot check. RULE (GitHub's clock only, data the scan already has, no new call): a read is also stored only when THIS run's
# REST listing, which finished before the read began, holds some row (any PR) whose updated_at is at least cacheSettleSec after T. That row is a change GitHub had already made, so
# GitHub's own time when the read began was at least that late, whatever the local clock says: every change GitHub stamped in second T (or within the 300 s lag / skew budget after
# it) happened before the read began. The entry records that listed time as `settled_by` (GitHub's clock), and Get-CachedLive serves an entry only when its own settled_by is
# well formed, at least cacheSettleSec after its updated_at, and not later than this run's listing maximum (a GitHub time not yet reached proves nothing). An entry with no
# settled_by (every r4 / r3 / r2 / r1 entry, all settled on the local clock or not at all) is never served: the PR is read live, or, when the budget is spent, gets no row and the
# run is partial (exit 20). The r4 local-clock test still applies (both must pass). Counted in ,unsettled:<n> as r4. listMax = '' when the listing failed or was not read.
$script:listMax = ''
if (-not $FixtureDir -and -not $GhDataDir -and $CacheMaxAgeMin -gt 0 -and $files.Count -gt 0) {
    if ($CacheFile -ceq 'off') { }
    elseif ($CacheFile) { $script:cachePath = $CacheFile }
    elseif ($GhExe -ceq 'gh' -and -not $PrStateFile) { $script:cachePath = $(if ([string]::Equals((Split-Path -Leaf $PSScriptRoot), 'hub', [StringComparison]::Ordinal)) { Join-Path (Get-ScanStateDir $PSScriptRoot) 'cos-scan-cache.json' } else { Join-Path (Split-Path (Split-Path $PSScriptRoot -Parent) -Parent) 'hub-autopilot\cos-scan-cache.json' }) }
}
function Read-ScanCache([string]$Path) {
    $map = @{}
    if (-not (Test-Path -LiteralPath $Path -PathType Leaf)) { return @{ map = $map; state = 'cold' } }
    try {
        $ctx = Read-SeamUtf8 $Path
        if ($null -eq $ctx) { return @{ map = $map; state = 'unreadable' } }
        $cj = ConvertFrom-Json -InputObject $ctx -DateKind String -NoEnumerate
        if ($null -eq $cj -or $cj -isnot [System.Management.Automation.PSCustomObject] -or [string]$cj.schema -cne 'cos-scan-cache.v1' -or [string]$cj.repo -cne $Repo -or $cj.prs -isnot [System.Management.Automation.PSCustomObject]) { return @{ map = $map; state = 'unreadable' } }
        foreach ($cp in $cj.prs.PSObject.Properties) {
            if ($cp.Name -cnotmatch '\A[1-9][0-9]{0,8}\z') { continue }
            $cv = $cp.Value
            if ($cv -isnot [System.Management.Automation.PSCustomObject]) { continue }
            $cok = $true
            foreach ($ck in @('updated_at', 'read_utc', 'state', 'vt', 'at', 'rt')) { $cpp = $cv.PSObject.Properties[$ck]; if ($null -eq $cpp -or $cpp.Name -cne $ck -or $cpp.Value -isnot [string]) { $cok = $false } }
            if (-not $cok -or [Array]::IndexOf([string[]]@('OPEN', 'CLOSED', 'MERGED'), [string]$cv.state) -lt 0) { continue }
            $cru = ToUtc $cv.read_utc
            if ($null -eq $cru) { continue }
            #   was (r3): $map[[int]$cp.Name] = [pscustomobject]@{ updated_at = ...; read_utc = ...; read = $cru; state = ...; vt = ...; at = ...; rt = ... }
            # COS-SCAN-CACHE-HIT-TRUST-1 (key luna r3 B1): rv = this entry's empty comments connection was REST-verified (Test-LiveReadTrust) when it was stored. Only a JSON true under the exact
            # name 'rv' counts; a missing, false, string or case-variant rv (an r2 / r3 entry, a hand edit) is NOT verified, so such an entry with empty comments is never served (a miss).
            $rvp = $cv.PSObject.Properties['rv']; $crv = ($null -ne $rvp -and $rvp.Name -ceq 'rv' -and $rvp.Value -is [bool] -and $rvp.Value)
            # COS-SCAN-CACHE-HIT-TRUST-1 r2 (key luna r1 B1): the entry must say which PR and which head it was read for. pr: the exact name, a JSON INTEGER (a string "7008", a float,
            # an array or an object is refused) whose text equals the key (ordinal); head: the exact name, a lowercase hex commit sha (40, or 64 for a SHA-256 repo). Otherwise the
            # entry is not loaded (never trusted) and its PR is read live; Get-CachedLive counts it as identity_dropped when that PR is scanned.
            $idp = $cv.PSObject.Properties['pr']; $hdp = $cv.PSObject.Properties['head']
            $cid = ($null -ne $idp -and $idp.Name -ceq 'pr' -and ($idp.Value -is [long] -or $idp.Value -is [int]) -and [string]::Equals([string]$idp.Value, [string]$cp.Name, [StringComparison]::Ordinal) -and
                $null -ne $hdp -and $hdp.Name -ceq 'head' -and $hdp.Value -is [string] -and $hdp.Value -cmatch '\A[0-9a-f]{40}(?:[0-9a-f]{24})?\z')
            if (-not $cid) { $script:cacheIdBad[[int]$cp.Name] = $true; continue }
            #   was (r1): $map[[int]$cp.Name] = [pscustomobject]@{ updated_at = ...; read_utc = ...; read = $cru; state = ...; vt = ...; at = ...; rt = ...; rv = [bool]$crv }
            #   was (r4): $map[[int]$cp.Name] = [pscustomobject]@{ updated_at = ...; read_utc = ...; read = $cru; state = ...; vt = ...; at = ...; rt = ...; rv = [bool]$crv; pr = [long]$idp.Value; head = [string]$hdp.Value }
            # COS-SCAN-CACHE-HIT-TRUST-2 r1 (key luna r4 B1): settled_by = the GitHub time (a REST listing row) that proved the read settled. Only the exact name, a string in the listing's own
            # format; anything else loads as '' and Get-CachedLive never serves the entry (it is read live). Not refused here, so the identity rules above keep their counters.
            $sbp = $cv.PSObject.Properties['settled_by']
            $csb = if ($null -ne $sbp -and $sbp.Name -ceq 'settled_by' -and $sbp.Value -is [string] -and $sbp.Value -cmatch '\A\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z\z') { [string]$sbp.Value } else { '' }
            $map[[int]$cp.Name] = [pscustomobject]@{ updated_at = [string]$cv.updated_at; read_utc = [string]$cv.read_utc; read = $cru; state = [string]$cv.state; vt = [string]$cv.vt; at = [string]$cv.at; rt = [string]$cv.rt; rv = [bool]$crv; pr = [long]$idp.Value; head = [string]$hdp.Value; settled_by = $csb }
        }
        return @{ map = $map; state = 'loaded' }
    } catch { $script:cacheIdBad = @{}; return @{ map = @{}; state = 'unreadable' } }   # r2: an unreadable file names no identity drops (every PR is a plain miss)
}
function Save-ScanCache {
    if (-not $script:cacheOn -or $script:cacheDirty -le 0) { return }
    $ctmp = "$($script:cachePath).tmp-$PID"
    try {
        $cprs = [ordered]@{}
        foreach ($ck in @($script:cacheMap.Keys | Sort-Object)) {
            $cv = $script:cacheMap[$ck]
            if (([datetimeoffset]::UtcNow - $cv.read).TotalMinutes -gt (8 * $CacheMaxAgeMin)) { continue }   # long expired: dropped, so the file does not grow without bound
            #   was (r3): $cprs["$ck"] = [ordered]@{ updated_at = $cv.updated_at; read_utc = $cv.read_utc; state = $cv.state; vt = $cv.vt; at = $cv.at; rt = $cv.rt }
            #   was (r1): $cprs["$ck"] = [ordered]@{ updated_at = $cv.updated_at; read_utc = $cv.read_utc; state = $cv.state; vt = $cv.vt; at = $cv.at; rt = $cv.rt; rv = [bool]$cv.rv }   # COS-SCAN-CACHE-HIT-TRUST-1: rv (see Read-ScanCache)
            #   was (r4): $cprs["$ck"] = [ordered]@{ updated_at = ...; read_utc = ...; state = ...; vt = ...; at = ...; rt = ...; rv = [bool]$cv.rv; pr = [long]$cv.pr; head = [string]$cv.head }   # r2: the identity (see Read-ScanCache)
            $cprs["$ck"] = [ordered]@{ updated_at = $cv.updated_at; read_utc = $cv.read_utc; state = $cv.state; vt = $cv.vt; at = $cv.at; rt = $cv.rt; rv = [bool]$cv.rv; pr = [long]$cv.pr; head = [string]$cv.head; settled_by = [string]$cv.settled_by }   # r2: the identity; TRUST-2: settled_by (see Read-ScanCache)
        }
        $cdoc = [ordered]@{ schema = 'cos-scan-cache.v1'; repo = $Repo; written_utc = (Fmt ([datetimeoffset]::UtcNow)); prs = $cprs }
        $cdir = Split-Path -Parent $script:cachePath
        if ($cdir -and -not (Test-Path -LiteralPath $cdir)) { New-Item -ItemType Directory -Path $cdir -Force | Out-Null }
        [IO.File]::WriteAllText($ctmp, (ConvertTo-Json -InputObject $cdoc -Depth 6 -Compress), [Text.UTF8Encoding]::new($false))
        [IO.File]::Move($ctmp, $script:cachePath, $true)
        $script:cacheDirty = 0
    } catch {
        $script:cacheSaveErr = ([string]$_.Exception.Message -replace '\s+', ' ')
        try { if (Test-Path -LiteralPath $ctmp) { Remove-Item -LiteralPath $ctmp -Force -ErrorAction SilentlyContinue } } catch { }
    }
}
# A fresh cached read of PR $N as Read-PrLive returns it (cached = $true), or $null (a miss).
function Get-CachedLive([int]$N) {
    if ($script:cacheOn -and $null -ne $script:prUpdated -and $script:prUpdated.ContainsKey($N) -and $script:cacheIdBad.ContainsKey($N)) { $script:cacheIdDropped[$N] = $true }   # r2: no / bad identity
    if ($script:cacheOn -and $null -ne $script:prListConflict -and $script:prListConflict.ContainsKey($N)) { $script:cacheListConflict[$N] = $true; return $null }   # r3: listing rows disagree: never a hit
    if (-not $script:cacheOn -or $null -eq $script:prUpdated -or -not $script:prUpdated.ContainsKey($N) -or -not $script:cacheMap.ContainsKey($N)) { return $null }
    #   was (r1): if (... -or -not $script:cacheMap.ContainsKey($N)) { return $null }   (r2: an entry Read-ScanCache refused for its identity is counted here, once per scanned PR)
    $cv = $script:cacheMap[$N]
    if (-not [string]::Equals([string]$cv.updated_at, [string]$script:prUpdated[$N], [StringComparison]::Ordinal)) { return $null }
    # COS-SCAN-CACHE-HIT-TRUST-1 r2 (key luna r1 B1): the entry is this PR's own read at this head. Stored pr = the PR being scanned (ordinal text of the integer) and stored head = the
    # head this run's REST listing names for it (ordinal; a PR listed with no head never hits). Any mismatch: not a hit, the PR is read live.
    $chd = if ($null -ne $script:prHead -and $script:prHead.ContainsKey($N)) { [string]$script:prHead[$N] } else { '' }
    if (-not ($cv.pr -is [long]) -or -not [string]::Equals([string]$cv.pr, [string]$N, [StringComparison]::Ordinal) -or $chd -ceq '' -or -not [string]::Equals([string]$cv.head, $chd, [StringComparison]::Ordinal)) { $script:cacheIdDropped[$N] = $true; return $null }
    # r4 (key luna r3 B1): SETTLED READS ONLY (see cacheSettleSec). The entry's read (read_utc = when that read began) must have begun at least cacheSettleSec after the updated_at it is
    # keyed on (equal to this run's listed updated_at, checked above); otherwise a change in that same second may be missing from it: not a hit, the PR is read live.
    $cut = ToUtc ([string]$script:prUpdated[$N])
    if ($null -eq $cut -or $null -eq $cv.read -or ($cv.read - $cut).TotalSeconds -lt $script:cacheSettleSec) { $script:cacheUnsettled[$N] = $true; return $null }
    # COS-SCAN-CACHE-HIT-TRUST-2 r1 (key luna r4 B1): the same test on GitHub's clock (see listMax). The entry's settled_by (a GitHub time a REST listing showed before its read began)
    # must be well formed, at least cacheSettleSec after its updated_at, and not later than this run's listing maximum. No settled_by (an r4 or older entry), or any failure: not a hit.
    $csb = [string]$cv.settled_by; $csbd = if ($csb -cmatch '\A\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z\z') { ToUtc $csb } else { $null }
    if ($null -eq $csbd -or ($csbd - $cut).TotalSeconds -lt $script:cacheSettleSec -or [string]$script:listMax -cnotmatch '\A\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z\z' -or [string]::CompareOrdinal($csb, [string]$script:listMax) -gt 0) { $script:cacheUnsettled[$N] = $true; return $null }
    $cage =([datetimeoffset]::UtcNow - $cv.read).TotalMinutes
    $cttl = if ([string]$cv.state -ceq 'OPEN') { [double]$CacheMaxAgeMin } else { 4.0 * $CacheMaxAgeMin }
    if ($cage -lt -5 -or $cage -gt $cttl) { return $null }
    #   was (r3): return @{ ok = $true; kind = ''; trunc = $false; err = ''; vt = $cv.vt; at = $cv.at; rt = $cv.rt; cached = $true }
    # COS-SCAN-CACHE-HIT-TRUST-1: a hit is a CANDIDATE only; the caller runs Test-LiveReadTrust on it (cachedRv = the entry's stored REST verification) before it is served.
    return @{ ok = $true; kind = ''; trunc = $false; err = ''; vt = $cv.vt; at = $cv.at; rt = $cv.rt; cached = $true; cachedRv = [bool]$cv.rv }
}
# Keeps one complete live read of PR $N (see WHAT above for what is never kept).
function Set-CachedLive([int]$N, $Lv) {
    if (-not $script:cacheOn -or $null -eq $Lv -or -not $Lv.ok -or $null -eq $script:prUpdated -or -not $script:prUpdated.ContainsKey($N)) { return }
    if ($null -ne $script:prListConflict -and $script:prListConflict.ContainsKey($N)) { return }   # r3: the listing's rows for N disagree, so no updated_at / head to bind: not stored
    if ([string]$Lv.at -ceq '[[]]' -and [string]$Lv.rt -ceq '[]') { $script:cacheEmptySkipped++; return }
    # r3 (key fable r2 B1): an EMPTY comments connection is stored only when REST confirmed zero issue comments in this run (Test-LiveReadTrust sets restVerified); r2 stored PR 721 with
    # at=[[]] and a non-empty review list while its bus record cites an issue comment, and served it until the TTL. A read Test-LiveReadTrust marked noCache is never stored.
    if ($Lv -is [hashtable] -and $Lv.ContainsKey('noCache') -and $Lv.noCache) { $script:cacheEmptySkipped++; return }
    if ([string]$Lv.at -ceq '[[]]' -and -not ($Lv -is [hashtable] -and $Lv.ContainsKey('restVerified') -and $Lv.restVerified)) { $script:cacheEmptySkipped++; return }
    $cst = Read-ViewStateStrict ([string]$Lv.vt)
    if ([Array]::IndexOf([string[]]@('OPEN', 'CLOSED', 'MERGED'), [string]$cst) -lt 0) { return }
    $cnow = [datetimeoffset]::UtcNow
    #   was (r3): $script:cacheMap[$N] = [pscustomobject]@{ updated_at = ...; read_utc = (Fmt $cnow); read = $cnow; state = [string]$cst; vt = ...; at = ...; rt = ... }
    # COS-SCAN-CACHE-HIT-TRUST-1: rv records that THIS read's empty comments connection was REST-verified in this run (the line above refuses any other empty-comments read).
    $crv = ([string]$Lv.at -ceq '[[]]' -and $Lv -is [hashtable] -and $Lv.ContainsKey('restVerified') -and [bool]$Lv.restVerified)
    # COS-SCAN-CACHE-HIT-TRUST-1 r2 (key luna r1 B1): the entry names the PR it was read for and the head this run's listing gave for it (the listing ran before the read, as for
    # updated_at). A PR the listing names with no well-formed head is not stored (it could never be served).
    $shd = if ($null -ne $script:prHead -and $script:prHead.ContainsKey($N)) { [string]$script:prHead[$N] } else { '' }
    if ($shd -cnotmatch '\A[0-9a-f]{40}(?:[0-9a-f]{24})?\z') { return }
    #   was (r1): $script:cacheMap[$N] = [pscustomobject]@{ updated_at = ...; read_utc = (Fmt $cnow); read = $cnow; state = [string]$cst; vt = ...; at = ...; rt = ...; rv = [bool]$crv }
    #   was (r3): $script:cacheMap[$N] = [pscustomobject]@{ updated_at = [string]$script:prUpdated[$N]; read_utc = (Fmt $cnow); read = $cnow; state = [string]$cst; vt = [string]$Lv.vt; at = [string]$Lv.at; rt = [string]$Lv.rt; rv = [bool]$crv; pr = [long]$N; head = $shd }
    # r4 (key luna r3 B1): SETTLED READS ONLY (see cacheSettleSec). The read's START (readStart, set by the caller just before Read-PrLive) must be at least cacheSettleSec after the
    # listed updated_at; a read with no recorded start, or one that began inside the window or before T, is not stored (the next scan reads the PR live). read_utc is now that start
    # (whole seconds, rounded down), so the TTL runs from the earliest moment the read could reflect and Get-CachedLive re-applies this test to the stored pair.
    $crs = if ($Lv -is [hashtable] -and $Lv.ContainsKey('readStart') -and $Lv.readStart -is [datetimeoffset]) { [datetimeoffset]$Lv.readStart } else { $null }
    $cut = ToUtc ([string]$script:prUpdated[$N])
    if ($null -eq $crs -or $null -eq $cut -or ($crs - $cut).TotalSeconds -lt $script:cacheSettleSec) { $script:cacheUnsettled[$N] = $true; return }
    $crsu = Fmt $crs; $crsd = ToUtc $crsu
    if ($null -eq $crsd -or ($crsd - $cut).TotalSeconds -lt $script:cacheSettleSec) { $script:cacheUnsettled[$N] = $true; return }   # the stored (rounded-down) start must pass the same test
    # COS-SCAN-CACHE-HIT-TRUST-2 r1 (key luna r4 B1): and on GitHub's clock. This run's listing (read before this read began) must hold a row at least cacheSettleSec after T; that
    # listed time is stored as settled_by. A failed or unread listing (listMax '') never gets here (prUpdated is set only from a good listing) and is refused all the same.
    $csm = [string]$script:listMax; $csmd = if ($csm -cmatch '\A\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z\z') { ToUtc $csm } else { $null }
    if ($null -eq $csmd -or ($csmd - $cut).TotalSeconds -lt $script:cacheSettleSec) { $script:cacheUnsettled[$N] = $true; return }
    #   was (r4): $script:cacheMap[$N] = [pscustomobject]@{ updated_at = [string]$script:prUpdated[$N]; read_utc = $crsu; read = $crsd; state = [string]$cst; vt = [string]$Lv.vt; at = [string]$Lv.at; rt = [string]$Lv.rt; rv = [bool]$crv; pr = [long]$N; head = $shd }
    $script:cacheMap[$N] = [pscustomobject]@{ updated_at = [string]$script:prUpdated[$N]; read_utc = $crsu; read = $crsd; state = [string]$cst; vt = [string]$Lv.vt; at = [string]$Lv.at; rt = [string]$Lv.rt; rv = [bool]$crv; pr = [long]$N; head = $shd; settled_by = $csm }
    $script:cacheStored++; $script:cacheDirty++
    if ($script:cacheDirty -ge 10) { Save-ScanCache }
}
# ---------------------------------------------------------------- COS-SCAN-REST-BUDGET-1 r3: an empty or citation-missing GraphQL read is not trusted
# WHY (keys luna r2 and fable r2, blockers): on 2026-12-14 GraphQL answered 0 / 0 / 0 comments / reviews / threads for PRs whose REST issue comments were there (#1073: REST 26; measure.md of the
# r2 run). r2 only declined to CACHE an all-empty read, so (luna) Read-PrLive's empty read still went through the parser and a green bus record printed NOASK, and (fable) a read with an empty
# comments connection but a review was cached and served until its TTL: PR 721 at=[[]] while its bus record cites issuecomment-6615883514; f3 printed NOASK pr=721 from it.
# RULE: a live read is used (and may be cached) only when both checks pass; otherwise the PR's row is UNKNOWN (exit 20) and the read is not cached:
#   (a) CITED: every `/pull/<N>#issuecomment-<id>` / `/pull/<N>#pullrequestreview-<id>` (also `/issues/<N>#...`) the bus record cites for THIS PR names an id the read holds (an issue comment
#       in the comments, a review in the reviews). Missing -> reason=graphql-cited-missing <kind>-<id>. No call. A cached read failing it is dropped and read live.
#   (b) EMPTY COMMENTS: a read whose comments connection is empty is cross-checked ONCE against REST, `gh api --paginate --slurp -X GET repos/<repo>/issues/<N>/comments -f per_page=100`
#       (kind rest_check, REST core: one request below 100 comments; counted in calls_rest_core and calls_by_kind). REST rows that GraphQL did not return -> reason=graphql-comments-empty
#       rest_comments=<n>; an unreadable or failed REST answer -> reason=graphql-comments-empty rest=failed <why>. REST zero -> trusted (restVerified; such a read may be cached).
#   The check runs under the run budget like every call: one the budget refused or cut short is a partial stop with NO row for that PR (as r2's live read).
#   ONE EXEMPTION from (b): this run's GH-PR-LIST guard returned a REST-confirmed EMPTY (REST itself answered that the repo has no PR). REST has then already said it knows no PR here, so it
#   cannot show a comment GraphQL missed; the read is used but NEVER cached (noCache). This keeps Test-GhPrListEmptyFailClosed row c2 [KEEP]. In the real repo such a run cannot read a PR
#   node at all, so its per-PR read fails closed on its own ('no pullRequest node').
$script:gqlDistrust = 0; $script:cacheCiteDropped = 0   # restCheckCalls / restCheckReq: beside Invoke-RestCommentCheck (above the single-PR mode)
$script:cacheUnverifiedDropped = 0   # COS-SCAN-CACHE-HIT-TRUST-1: cached empty-comments reads with no stored REST verification, dropped and read live (header ,unverified_dropped:<n> when > 0)
function Get-CitedIds([string]$Text, [int]$N) {
    $ids = [Collections.Generic.List[object]]::new()
    foreach ($m in [regex]::Matches([string]$Text, '/(?:pull|issues)/([0-9]{1,12})#(issuecomment|pullrequestreview)-([0-9]{1,20})')) {
        if (-not [string]::Equals($m.Groups[1].Value.TrimStart('0'), "$N", [StringComparison]::Ordinal)) { continue }
        $ids.Add(@{ kind = $m.Groups[2].Value; id = $m.Groups[3].Value.TrimStart('0') })
    }
    return , $ids
}
# '' = every cited id is in the read; else the reason (graphql-cited-missing <kind>-<id> | graphql-read-unparsable).
function Test-CitedInRead($Cited, $Lv) {
    if ($null -eq $Cited -or $Cited.Count -eq 0) { return '' }
    $ic = @{}; $rv = @{}
    try {
        $aDoc = [System.Text.Json.JsonDocument]::Parse([string]$Lv.at)
        foreach ($pg in $aDoc.RootElement.EnumerateArray()) {
            foreach ($row in $pg.EnumerateArray()) { $p = [System.Text.Json.JsonElement]::new(); if ($row.ValueKind -eq [System.Text.Json.JsonValueKind]::Object -and $row.TryGetProperty('id', [ref]$p) -and $p.ValueKind -eq [System.Text.Json.JsonValueKind]::Number) { $ic[$p.GetRawText()] = $true } }
        }
        $rDoc = [System.Text.Json.JsonDocument]::Parse($(if ([string]::IsNullOrWhiteSpace([string]$Lv.rt)) { '[]' } else { [string]$Lv.rt }))
        foreach ($row in $rDoc.RootElement.EnumerateArray()) {
            $p = [System.Text.Json.JsonElement]::new(); $s = [System.Text.Json.JsonElement]::new()
            if ($row.ValueKind -eq [System.Text.Json.JsonValueKind]::Object -and $row.TryGetProperty('state', [ref]$s) -and $row.TryGetProperty('id', [ref]$p) -and $p.ValueKind -eq [System.Text.Json.JsonValueKind]::Number) { $rv[$p.GetRawText()] = $true }   # a review row (Read-PrLive gives only reviews a state)
        }
    } catch { return 'graphql-read-unparsable' }
    foreach ($c in $Cited) {
        $have = if ($c.kind -ceq 'issuecomment') { $ic.ContainsKey([string]$c.id) } else { $rv.ContainsKey([string]$c.id) }
        if (-not $have) { return "graphql-cited-missing $($c.kind)-$($c.id)" }
    }
    return ''
}
# '' = trust the live read $Lv of PR $N (bus text $Text); 'budget' = the budget cut the check (a partial stop, no row); else the UNKNOWN reason. Marks $Lv restVerified / noCache.
function Test-LiveReadTrust([int]$N, [string]$Text, $Lv) {
    $cw = Test-CitedInRead (Get-CitedIds $Text $N) $Lv
    if ($cw) { $script:gqlDistrust++; return $cw }
    if ([string]$Lv.at -cne '[[]]') { return '' }
    # COS-SCAN-CACHE-HIT-TRUST-1 (key luna r3 B1): a CACHED read goes through this same test (r3 checked only (a) on a hit, so an r2 entry with empty comments, a review and REST comments
    # was served UNANSWERED). For a cached read, (b) is answered by the REST check made when the entry was stored (rv): it binds to the same REST updated_at the hit was matched on,
    # and an issue comment added since would have moved updated_at (a miss). No rv -> 'cache-unverified': the caller drops the entry and reads the PR live (pass 2, under the budget,
    # where (b) runs its REST check), or stops partial (no row) when the budget is spent. A cached read never makes a call here and never takes the guard-EMPTY exemption below.
    if ($Lv -is [hashtable] -and $Lv.ContainsKey('cached') -and $Lv.cached) { if ($Lv.ContainsKey('cachedRv') -and $Lv.cachedRv -is [bool] -and $Lv.cachedRv) { return '' }; return 'cache-unverified' }
    if ($script:cosGuardEmpty) { $Lv.noCache = $true; return '' }
    if (Test-BudgetSpent) { return 'budget' }
    $rc = Invoke-RestCommentCheck $N
    if ($rc.state -ceq 'not-started' -or ($rc.state -ceq 'failed' -and (Test-BudgetSpent))) { return 'budget' }
    if ($rc.state -ceq 'empty') { $Lv.restVerified = $true; return '' }
    $script:gqlDistrust++
    if ($rc.state -ceq 'has') { return "graphql-comments-empty rest_comments=$($rc.n)" }
    return "graphql-comments-empty rest=failed $($rc.err)"
}
$script:phaseMs['busread'] = [long]$script:busReadMs   # COS-SCAN-BUS-PHASE-BUDGET-1 r1: the record read alone (bus = it + rate_limit + the PR-state list, as before)
$script:phaseMs['bus'] = [long]$script:runClock.ElapsedMilliseconds
if ($script:cachePath -and -not $script:partial) {
    $script:cacheOn = $true
    $cl0 = Read-ScanCache $script:cachePath; $script:cacheMap = $cl0.map; $script:cacheLoad = [string]$cl0.state
    if ($script:budget.read -and $null -ne $script:budget.restRem -and $script:budget.restRem -lt 100) { $script:cacheList = 'rest-core-low' }   # leave the REST core budget to the other consumers of the token: every PR is a miss
    else {
        #   was (draft): GhCall 'rest_list' @('api', '--paginate', "repos/$Repo/pulls?state=all&per_page=100&sort=updated&direction=desc", '--jq', ...)   (an '&' in an argument splits the command line of a .cmd gh)
        # The query parameters go as -f fields of a GET (no '&' on the command line; verified 2026-12-14: 1095 rows, 7.7 s, the same rows as the URL form).
        #   was (r1): GhCall 'rest_list' @(... '--jq', '.[] | [.number, .updated_at] | @tsv')
        # COS-SCAN-CACHE-HIT-TRUST-1 r2: the same ONE listing also gives each PR's head sha (a third column; the same REST rows, no extra call), the head a cache entry is bound to.
        $rl2 = GhCall 'rest_list' @('api', '--paginate', '-X', 'GET', "repos/$Repo/pulls", '-f', 'state=all', '-f', 'per_page=100', '-f', 'sort=updated', '-f', 'direction=desc', '--jq', '.[] | [.number, .updated_at, .head.sha] | @tsv')
        if ($rl2.ok) {
            $um = @{}; $ubad = $false; $urows = 0; $uh = @{}; $ucf = @{}   # r3: $ucf = PRs whose listing rows disagree
            $umx = ''   # COS-SCAN-CACHE-HIT-TRUST-2 r1: the listing maximum (see listMax)
            foreach ($uln in ([string]$rl2.out -split "\n")) {
                $uln = $uln.TrimEnd("`r")
                if ($uln -ceq '') { continue }
                #   was (r1): $umm = [regex]::Match($uln, '\A([1-9][0-9]{0,8})\t(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z)\z')
                #   was (r2): # r2: an optional third column, the head sha (lowercase hex 40 / 64, or empty when REST gives none). A row without a well-formed head keeps its updated_at (a plain
                #   was (r2): # miss for the cache) but never hits: Get-CachedLive and Set-CachedLive need a head.
                # r2: an optional third column, the head sha (lowercase hex 40 / 64, or empty when REST gives none). A row with an EMPTY head keeps its updated_at but never hits and is never
                # stored (Get-CachedLive and Set-CachedLive need a head). r3 (key opus r2 N2): a NON-empty head that is not well formed (upper case, 39 / 41 / 63 hex) fails this regex, so the
                # WHOLE listing is 'malformed' and every PR is a miss, not only that row.
                $umm = [regex]::Match($uln, '\A([1-9][0-9]{0,8})\t(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z)(?:\t([0-9a-f]{40}(?:[0-9a-f]{24})?)?)?\z')
                if (-not $umm.Success) { $ubad = $true; break }
                $urows++; $uk = [int]$umm.Groups[1].Value; $uv = $umm.Groups[2].Value
                #   was (TRUST-2 r1): if ([string]::CompareOrdinal($uv, $umx) -gt 0) { $umx = $uv }   # TRUST-2 r1: the newest updated_at of ANY row (GitHub's clock; the fixed format orders ordinally)
                # TRUST-2 r2 (key luna r1 B1): listMax is no longer taken from every row here; it is taken after this loop, only from rows the scan would itself bind (see below).
                #   was (r1): if (-not $um.ContainsKey($uk) -or [string]::CompareOrdinal($uv, [string]$um[$uk]) -gt 0) { $um[$uk] = $uv }
                #   was (r2): if (-not $um.ContainsKey($uk) -or [string]::CompareOrdinal($uv, [string]$um[$uk]) -gt 0) { $um[$uk] = $uv; $uh[$uk] = [string]$umm.Groups[3].Value }   # the newer time (and its head)
                # r3 (key luna r2 B1): a PR updated while the pages were read can appear twice. Two rows that disagree on updated_at OR head (ordinal) put the PR in $ucf (a listing
                # conflict: never a hit, never stored), whatever their order; equal updated_at never breaks the tie by list order. prUpdated keeps the newer time (it only orders pass 2).
                $uhd = [string]$umm.Groups[3].Value
                if (-not $um.ContainsKey($uk)) { $um[$uk] = $uv; $uh[$uk] = $uhd }
                else {
                    if (-not [string]::Equals($uv, [string]$um[$uk], [StringComparison]::Ordinal) -or -not [string]::Equals($uhd, [string]$uh[$uk], [StringComparison]::Ordinal)) { $ucf[$uk] = $true }
                    if ([string]::CompareOrdinal($uv, [string]$um[$uk]) -gt 0) { $um[$uk] = $uv; $uh[$uk] = $uhd }
                }
            }
            $script:restCoreCalls = [Math]::Max(1, [int][Math]::Ceiling($urows / 100.0))
            #   was (r1): if ($ubad) { ... } elseif ($urows -eq 0) { ... } else { $script:prUpdated = $um; $script:cacheList = "ok:$urows" }
            #   was (r2): if ($ubad) { ... } elseif ($urows -eq 0) { ... } else { $script:prUpdated = $um; $script:prHead = $uh; $script:cacheList = "ok:$urows" }
            foreach ($ucn in @($ucf.Keys)) { $uh[$ucn] = '' }   # r3: a conflicted PR has no head to bind (belt and braces: an empty head never hits and is never stored either)
            # COS-SCAN-CACHE-HIT-TRUST-2 r2 (key luna r1 B1): the listing maximum is taken ONLY from rows the scan would itself bind a cache entry to: a PR whose listing rows agree (no
            # conflict), with a well-formed head (lowercase hex 40 / 64), and an updated_at that is a real date (ToUtc). CLASS: a listing row the scan does not accept as a PR's identity
            # established GitHub's clock. r1 took the maximum over EVERY row, so `1<TAB>T+301<TAB>` (an empty head) with GitHub really at T let 7020, read in second T, be stored and
            # served UNANSWERED after an ACK later in T. A row with an empty or missing head, a conflicted PR's rows, or a regex-shaped non-date (2026-12-99T99:99:99Z) now proves nothing;
            # listMax stays a real date or '' (both gates refuse ''). Narrowing only: every store / hit on this post was also one on r1.
            foreach ($umk in @($um.Keys)) {
                $umv = [string]$um[$umk]
                if ($ucf.ContainsKey($umk) -or [string]$uh[$umk] -cnotmatch '\A[0-9a-f]{40}(?:[0-9a-f]{24})?\z' -or [string]::CompareOrdinal($umv, $umx) -le 0 -or $null -eq (ToUtc $umv)) { continue }
                $umx = $umv
            }
            #   was (r4): if ($ubad) { ... } elseif ($urows -eq 0) { ... } else { $script:prUpdated = $um; $script:prHead = $uh; $script:prListConflict = $ucf; $script:cacheList = "ok:$urows" }
            if ($ubad) { $script:cacheList = 'malformed' } elseif ($urows -eq 0) { $script:cacheList = 'empty' } else { $script:prUpdated = $um; $script:prHead = $uh; $script:prListConflict = $ucf; $script:listMax = $umx; $script:cacheList = "ok:$urows" }
        } elseif ($rl2.PSObject.Properties['started'] -and -not $rl2.started) { $script:cacheList = 'not-started' }
        else { $script:cacheList = 'failed'; $script:restCoreCalls = 1 }
    }
}
$script:phaseMs['list'] = [long]$script:runClock.ElapsedMilliseconds

# COS-SCAN-REST-BUDGET-1: size the floor by the PRs that will actually be read live: not known CLOSED / MERGED, or CLOSED / MERGED with an explicit ACK request in the bus text (the classify rules below).
if ($script:budget.attempted) {
    $liveCount = 0; $livePrs = @{}
    foreach ($e0 in $files) {
        if ($e0.ContainsKey('err') -or $livePrs.ContainsKey($e0.pr)) { continue }   # COS-READERS-ALL-ADVISORS-1: one live read per PR, however many advisor files it has
        $st0 = if ($null -ne $stateMap -and $stateMap.ContainsKey($e0.pr)) { [string]$stateMap[$e0.pr] } else { '' }
        #   was: if ($st0 -notin @('CLOSED', 'MERGED') -or (HasAskText ([string]$e0.text) -ExplicitOnly)) { $liveCount++ }
        if (($st0 -notin @('CLOSED', 'MERGED') -or (HasAskText ([string]$e0.text) -ExplicitOnly)) -and $null -eq (Get-CachedLive $e0.pr)) { $liveCount++; $livePrs[$e0.pr] = $true }   # r2: a PR served from the cache costs no call
    }
    $script:budget.floor = Get-GraphqlFloor ($liveCount + [int][math]::Ceiling($mergedRecent.Count / 3.0))   # COS-READERS-ALL-ADVISORS-1: a merged thread is one call, not the three of a bus PR
}

# ---------------------------------------------------------------- classify
$busUnread = @{}; $busOpen = @{}   # COS-SCAN-ASK-EDIT-HISTORY-1 r6: bus PRs whose row is UNKNOWN only because of an unread edit history / whose row is UNANSWERED
$stateRead = @{}; $threadGot = @{}   # COS-READERS-ALL-ADVISORS-1 r2: the state a bus PR was read with; the comments the thread pass read (both for the list pass)
$reviewCache = @{}; $runLive = @{}   # COS-READERS-ALL-ADVISORS-1: a bus PR's reviews for the thread pass; one live read per PR per run, shared by its advisor files
$busAsk = @{}; $commentCache = @{}   #COS-SCAN-THREAD-ONLY-ASK-PR-ENUM-1: per bus PR, the ask time its row dated and the comments the bus pass read (the thread pass below reuses both)
# COS-SCAN-REST-BUDGET-1 r2: two passes over the same body. Pass 1 takes every file in PR order; with the cache on, a PR that needs a live read and has no fresh cached read is DEFERRED
# (no row yet; nothing before the live read below adds a row or a count) and read in pass 2. With the cache off there is one pass, exactly as before. The budget is checked at the top
# of every PR and before every live read: once it is spent the loop stops (a partial run) and the PR it was on gets NO row.
#   was: foreach ($e in ($files | Sort-Object { $_.pr })) {
$script:deferred = [Collections.Generic.List[object]]::new(); $busPass = 1
$busQueue = @($files | Sort-Object -Stable -Property @{ Expression = { $_.pr } }, @{ Expression = { [string]$_.agent } })   # pr-<N>.md first, then each advisor's file
$rowFrom = 0; $rowPr = 0; $rowFields = ''   # the agent / source fields of the file in hand
while ($null -ne $busQueue) {
foreach ($e in $busQueue) {
    Add-RowAgentFields $rowFrom $rowPr $rowFields   # the previous file may have ended at any continue: its rows are named before they are printed
    $rowFrom = $out.Count; $rowPr = [int]$e.pr; $rowFields = if ($e.agent) { " agent=$($e.agent) source=$($e.source)" } else { '' }
    Send-NewRows   # r2: the previous PR's rows, now
    if ($script:partial -or (Test-BudgetSpent)) { $script:partial = $true; break }
    $n = $e.pr
    if ($e.ContainsKey('err')) { $out.Add("UNKNOWN pr=$n reason=$($e.err)"); $counts.unknown++; continue }
    $p = ParseFeedback $e.text
    if (-not $p.ok -and $p.err -eq 'header-missing-reviewed_utc') {
        # MERGE-GATE-TIP-LEGS-1 r2: no reviewed_utc -> the file's bus commit time is the ask time (flagged ask_src=bus-commit on the row); no commit time -> UNKNOWN as before.
        $fbWhen = Get-FeedbackCommitTime $e
        if ($null -ne $fbWhen) { $p = ParseFeedback $e.text $fbWhen }
    }
    # MERGE-GATE-TIP-LEGS-1 r3 (sol MG-R2-04, fable MG-R2-05): the header's pr is read BEFORE any other parse check, and EVERY UNKNOWN row below carries header_pr=<n> when the header names a PR,
    # so a parse failure (missing verdict, unparsable reviewed_utc, repo mismatch) in a file misnamed for another PR cannot hide the PR the header really names. The gate treats a row naming
    # PR N anywhere (pr=N / header_pr=N) as blind for PR N. A file that could not be read at all (git-show-failed) or has no header at all has nothing to carry.
    $hp = HeaderPrField $p.h
    $nrBus = ''; $nrHp = ''   # COS-SCAN-OPEN-PR-NEEDS-READ-IS-UNANSWERED-1 r1: the needs-read record of THIS PR (its ref) and the header_pr field its old UNKNOWN row carried
    if (-not $p.ok -and $p.ContainsKey('needsRead') -and $p.needsRead) {
        # COS-SCAN-NO-HEADER-ADVISORY-PARSE-1 r2: an advisory-shaped record no form fits is NEEDS-READ (printed + counted), never skipped. The file's own per-PR row stays an UNKNOWN row, so the gate's
        # row accounting (footer unknown= = UNKNOWN rows, per-PR rows = files=) and exit 20 keep their meaning.
        $nrFile = if ($e.ContainsKey('path') -and $e.path) { Format-BusTok ([string]$e.path) } elseif ($e.agent) { Format-BusTok ([string]$e.source) } else { "pr-$n.md" }   # r3 (fable r2 hardening 1): printable ASCII (was: [string]$e.path)
        # COS-SCAN-OPEN-PR-NEEDS-READ-IS-UNANSWERED-1 r1: no row here. The PR's state (and on an OPEN PR its comments and reviews) is read below as for any ask; the rows are written there:
        # CLOSED / MERGED or nothing to read = these two old rows, byte for byte; OPEN = UNANSWERED / ANSWERED ask_src=needs-read (never in unknown=).
        #   was: $out.Add("NEEDS-READ pr=$n ref=$nrFile"); $counts.needs_read++
        #   was: $out.Add("UNKNOWN pr=$n reason=needs-read ref=$nrFile"); $counts.unknown++; continue
        $nrBus = $nrFile; $nrHp = ''
        $p = @{ ok = $true; err = ''; h = @{ verdict = 'needs-read' }; body = [string]$e.text; when = $null; src = 'needs-read' }
    }
    if (-not $p.ok) { $out.Add("UNKNOWN pr=$n reason=$($p.err)$hp"); $counts.unknown++; continue }
    $askSrcField = if ($p.src -eq 'bus-commit') { ' ask_src=bus-commit' } else { '' }
    $h = $p.h
    if ($h.ContainsKey('pr') -and $h['pr'] -match '(\d+)' -and [int]$Matches[1] -ne $n) {
        $out.Add("UNKNOWN pr=$n reason=header-pr-mismatch$hp"); $counts.unknown++; continue
    }
    # r1: the repo's former name (-RepoAlias) is the same repo, so its rows scan normally; a header naming any other repo stays UNKNOWN.
    $repoKnown = @($Repo) + @($RepoAlias | Where-Object { $_ })
    if ($h.ContainsKey('repo') -and $h['repo'].Contains('/') -and -not ($repoKnown | Where-Object { $_.ToLowerInvariant() -eq $h['repo'].ToLowerInvariant() })) {
        $out.Add("UNKNOWN pr=$n reason=header-repo-mismatch header_repo=$($h['repo']) scan_repo=$Repo$hp"); $counts.unknown++; continue
    }
    # COS-SCAN-DOT-BUS-FORMS-2 r1: a Form C record naming its repo with no owner (`# ADVISORY: MLV-App #847`) must name THIS repo: the name part of -Repo or of a -RepoAlias (ordinal, case forgiven).
    if ($h.ContainsKey('dbf.repoName') -and @($repoKnown | Where-Object { $_ -and [string]::Equals((([string]$_) -split '/')[-1], [string]$h['dbf.repoName'], [StringComparison]::OrdinalIgnoreCase) }).Count -eq 0) {
        $out.Add("UNKNOWN pr=$n reason=header-repo-mismatch header_repo=$($h['dbf.repoName']) scan_repo=$Repo$hp"); $counts.unknown++; continue
    }
    # COS-SCAN-DOT-BUS-FORMS-2 r1: a Form D record holds only a short sha. It is bound to PR <n>'s current head (a prefix of it) or the row is UNKNOWN (fail closed: never answered,
    # never UNANSWERED by guess); once bound, the row names that head.
    if ($h.ContainsKey('dbf.headPrefix')) {
        $adBind = Resolve-AdvisoryShapeHead $n ([string]$h['head'])
        if (-not $adBind.ok) { $out.Add("UNKNOWN pr=$n reason=advisory-head-unbound why=$($adBind.why)$hp"); $counts.unknown++; continue }
        $h['head'] = $adBind.head
    }
    $verdict = $h['verdict'].Trim().ToLowerInvariant()
    # r1: an ask is (a) a non-green header verdict, (b) an ACK request in the bus text, or (c) below, an ACK request in a newer owner-account PR comment (seen only on an OPEN PR when (a) and (b) are absent).
    #   was (r3): $askCand = ($verdict -ne 'merge-when-ci-green') -or (HasAskText $e.text)
    # r4 (key sol r3 S1 class sweep): ORDINAL, so a verdict carrying an ignorable code point ("merge-when-ci-green<U+00AD>", a NUL) is not taken for the green verdict (culture -ne
    # called them equal: no ask, NOASK); an unrecognised verdict is a non-green verdict, an ask, as any other. The owner-login compares below are OrdinalIgnoreCase for the same reason
    # (a seam login "layibabalola<NUL>" was the owner under -ieq; the live login is already ASCII-only by the GraphQL schema).
    # COS-SCAN-GROK-ASK-HEADER-R17-FIXTURES-1: the file is parsed once, here; every later question about its headings uses $busHeads. A file the parser refuses has no known headings or sections: UNKNOWN, never a guess.
    $busHeads = HasAskText $e.text -HeadingsOnly
    if ($null -eq $busHeads) { $out.Add("UNKNOWN pr=$n reason=markdown-unparsable$hp"); $counts.unknown++; continue }
    $askCand = (-not [string]::Equals([string]$verdict, 'merge-when-ci-green', [StringComparison]::Ordinal)) -or (HasAskText $e.text -Headings $busHeads)
    $explicit = HasAskText $e.text -ExplicitOnly -Headings $busHeads

    $headFull = if ($h.ContainsKey('head')) { $h['head'] } else { '' }
    $head8 = if ($headFull.Length -ge 8) { $headFull.Substring(0, 8) } elseif ($headFull) { $headFull } else { 'unknown' }

    # PR state (+ comments). fixture: <N>.state.txt and <N>.comments.json; live: the state map first, `gh pr view` only when the comments are needed.
    $state = ''; $comments = $null; $stateHint = ''; $haveData = $false; $lv = $null   # $lv: COS-SCAN-REST-BUDGET-1, this PR's live GraphQL read (null on every other path)
    if ($FixtureDir) {
        $sf = Join-Path $FixtureDir "$n.state.txt"; $cf = Join-Path $FixtureDir "$n.comments.json"
        if ((Test-Path -LiteralPath $sf) -and (Test-Path -LiteralPath $cf)) {
            #   was (r3 head 5d709d03): $state = ([IO.File]::ReadAllText($sf)).Trim().ToUpperInvariant()   (and a SECOND read of the file for the check below: adversary 5d709d03 A4)
            $stRawF = $null; $stRawF = [IO.File]::ReadAllText($sf); $state = $(if ($null -ne $stRawF) { $stRawF.Trim().ToUpperInvariant() } else { '' })   # r3 fix 2 (fb5690ce A2): reset per PR, so a failed read never reuses another PR's bytes   # r3 fix 1 (A4): ONE read; the check below validates these same bytes
            # r3 (key sol r2 B1 sibling, the -FixtureDir state seam; fable r2 A11): a state that is not OPEN, CLOSED or MERGED (ASCII letters, outer blanks and case forgiven) is UNKNOWN here,
            # before the no-ask shortcut below (was: "OPNE" with a green record was NOASK, as the PR-list hint was). The state text is never echoed (a newline in it would split the row).
            if ($null -eq $stRawF -or -not [regex]::IsMatch($stRawF <# r3 fix 1 (A4): the one read above; fix 2: an unread file is UNKNOWN too #>,'\A[ \t\r\n]*(?:[Oo][Pp][Ee][Nn]|[Cc][Ll][Oo][Ss][Ee][Dd]|[Mm][Ee][Rr][Gg][Ee][Dd])[ \t\r\n]*\z')) { <# explicit ASCII classes: (?i) would also match U+017F / U+212A #> $out.Add("UNKNOWN pr=$n reason=pr-state-unrecognised state=$((-join @($state.ToCharArray() | Select-Object -First 40)) -creplace '[^A-Za-z0-9_-]', '?')"); $counts.unknown++; continue }   # the row shape of the later check (suite row c7g); the state is echoed only as at most 40 chars of [A-Za-z0-9_-], anything else as '?', so it can never split the row
            #   was (r1): try { $comments = NormalizeComments (@((& { $cx = [IO.File]::ReadAllText($cf, [Text.Encoding]::UTF8); if ($cx.Trim() -ne '' -and -not (Test-StrictGqlJson $cx)) { throw 'seam-json-not-strict' }; $cx }) | ConvertFrom-Json)) }
            # r2 fix 1 (adversary pass 4defc525 A1 sibling; A7 advisory): strict UTF-8, then strict JSON with NO blank bypass (a blank or whitespace-only file is not an empty comment list)
            #   was (r5): try { $comments = NormalizeComments (@((& { $cx = Read-SeamUtf8 $cf; if ($null -eq $cx) { throw 'seam-not-strict-utf8' }; if (-not (Test-StrictGqlJson $cx)) { throw 'seam-json-not-strict' }; $cx }) | ConvertFrom-Json)) }
            # r6 (adversary pass 20a2d9ce A1 sibling :1429): the root must be a JSON array (ConvertFrom-SeamRowArray); a bare object or null root is unparsable, never one row
            try { $comments = NormalizeComments (ConvertFrom-SeamRowArray (& { $cx = Read-SeamUtf8 $cf; if ($null -eq $cx) { throw 'seam-not-strict-utf8' }; if (-not (Test-StrictGqlJson $cx)) { throw 'seam-json-not-strict' }; $cx })) }   # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1 (A2 sibling): strict JSON first (no duplicate / case-variant name)
            catch { $out.Add("UNKNOWN pr=$n reason=fixture-comments-unparsable"); $counts.unknown++; continue }
            # r6 (adversary pass 20a2d9ce A3, major): a bad row read here is UNKNOWN BEFORE the NOASK shortcuts below (was: state CLOSED + comments [null] took NOASK state=CLOSED, exit 0,
            # because the bad-row check ran only after them). Same row as the later check, so the reason a reader sees does not depend on the state.
            if (@($comments | Where-Object { $_.bad }).Count -gt 0) { $out.Add("UNKNOWN pr=$n reason=comments-unparsable$hp"); $counts.unknown++; continue }
            $haveData = $true; $stateHint = $state
        } elseif ($nrBus) {
            # COS-SCAN-OPEN-PR-NEEDS-READ-IS-UNANSWERED-1 r1: nothing to read: the old rows (never UNANSWERED / ANSWERED by guess)
            $out.Add("NEEDS-READ pr=$n ref=$nrBus"); $counts.needs_read++
            $out.Add("UNKNOWN pr=$n reason=needs-read ref=$nrBus$nrHp"); $counts.unknown++; continue
        } elseif ($askCand) {
            $out.Add("UNKNOWN pr=$n reason=fixture-state-or-comments-missing"); $counts.unknown++; continue
        }
    } elseif ($null -ne $stateMap -and $stateMap.ContainsKey($n)) { $stateHint = $stateMap[$n] }
    # nothing to read: no ask text and the PR is not (known to be) OPEN; or only a verdict-level ask on a PR known to be CLOSED / MERGED (the verdict alone is never an ask there)
    # sol SG-15: the state list is a hint, not proof. CLOSED / MERGED rows now say so (state=...), so the gate can refuse a PR it is merging that the
    # list called closed; a PR the list did not name at all is read live (state, comments, reviews) instead of being trusted as NOASK.
    # COS-SCAN-OPEN-PR-NEEDS-READ-IS-UNANSWERED-1 r1: a needs-read record on a PR the list (or the fixture state) calls CLOSED / MERGED keeps the old rows, with no read
    if ($nrBus -and $stateHint -in @('CLOSED', 'MERGED')) { $out.Add("NEEDS-READ pr=$n ref=$nrBus"); $counts.needs_read++; $out.Add("UNKNOWN pr=$n reason=needs-read ref=$nrBus$nrHp"); $counts.unknown++; continue }
    if (-not $askCand -and $stateHint -in @('CLOSED', 'MERGED')) { $out.Add("NOASK pr=$n verdict=$verdict state=$stateHint"); continue }
    if (-not $askCand -and $stateHint -ne 'OPEN' -and ($FixtureDir -or $stateHint -ne '')) { $out.Add("NOASK pr=$n verdict=$verdict"); continue }
    if ($askCand -and $stateHint -in @('CLOSED', 'MERGED') -and -not $explicit) { $out.Add("NOASK pr=$n verdict=$verdict state=$stateHint"); continue }
    # COS-SCAN-EDITED-COMMENT-ASK-1 (sol SG-10): the live read no longer takes comments from `gh pr view --json state,comments` (no edit time).
    # The PR state still comes from gh pr view; the comments come from the REST API, which carries updated_at. Kept for reference:
    #   $g = Exec 'gh' @('pr', 'view', "$n", '--repo', $Repo, '--json', 'state,comments') $GhTimeoutSec ; $comments = NormalizeComments @($j.comments)
    if (-not $haveData) {
        if ($GhDataDir) {
            $vf = Join-Path $GhDataDir "$n.view.json"; $af = Join-Path $GhDataDir "$n.api.json"
            #   was (r1): $vt = if (Test-Path -LiteralPath $vf) { [IO.File]::ReadAllText($vf, [Text.Encoding]::UTF8) } else { 'FAIL' }   (and the same for $at)
            # r2 fix 1 (adversary pass 4defc525 A1 sibling): strict UTF-8; a file that is not well-formed UTF-8 is a failed call (FAIL), as a live answer with such bytes is
            $vt = if (Test-Path -LiteralPath $vf) { $(if ($null -ne ($vx = Read-SeamUtf8 $vf)) { $vx } else { 'FAIL' }) } else { 'FAIL' }
            $at = if (Test-Path -LiteralPath $af) { $(if ($null -ne ($ax = Read-SeamUtf8 $af)) { $ax } else { 'FAIL' }) } else { 'FAIL' }
            $g = [pscustomobject]@{ ok = ($vt.Trim() -ne 'FAIL'); out = $vt; err = 'seam view FAIL' }
            $ga = [pscustomobject]@{ ok = ($at.Trim() -ne 'FAIL'); out = $at; err = 'seam api FAIL' }
        } else {
            # COS-SCAN-REST-BUDGET-1: the live read is GraphQL only (state + issue comments, reviews, review-thread comments), see Read-PrLive; no REST core call.
            #   was: $g = Exec $GhExe @('pr', 'view', "$n", '--repo', $Repo, '--json', 'state') $GhTimeoutSec
            #   was: $ga = if ($g.ok) { Exec $GhExe @('api', "repos/$Repo/issues/$n/comments", '--paginate', '--slurp') $GhTimeoutSec } else { $g }
            #   was: if (-not (Test-LiveBudget)) { $out.Add("UNKNOWN pr=$n reason=rate-limit$hp"); $counts.unknown++; continue }
            #   was: $lv = Read-PrLive $n
            # COS-SCAN-REST-BUDGET-1 r2: a fresh cached read is used as is; a miss is deferred to pass 2 (cache on) and read there under the budget. A read the budget cut short
            # (failed while the budget is spent) is a partial stop with NO row for this PR: an unfinished read is never printed as gh-failed / ANSWERED / NOASK.
            $lv = $null
            if ($script:cacheOn) { $lv = Get-CachedLive $n }
            # r3 (CITED check on a cached read): a cached read that lacks an id the bus record now cites for this PR is dropped and read live (pass 2), never served.
            #   was (r3): if ($null -ne $lv -and (Test-CitedInRead (Get-CitedIds $e.text $n) $lv)) { [void]$script:cacheMap.Remove($n); $script:cacheDirty++; $script:cacheCiteDropped++; $lv = $null }
            # COS-SCAN-CACHE-HIT-TRUST-1 (key luna r3 B1): a cached read is served only when Test-LiveReadTrust, the test every live read must pass, passes on it: (a) the cited ids, then (b)
            # an empty comments connection REST-verified (stored rv). Any other answer drops the entry and the PR is read live in pass 2 like any miss (a spent budget there is a partial
            # stop with no row, UNKNOWN pr=- scan-budget-exhausted): an unverified cached read is never NOASK / ANSWERED / UNANSWERED.
            if ($null -ne $lv) {
                $cTrust = Test-LiveReadTrust $n ([string]$e.text) $lv
                if ($cTrust) {
                    [void]$script:cacheMap.Remove($n); $script:cacheDirty++; $lv = $null
                    if ($cTrust -ceq 'cache-unverified') { $script:cacheUnverifiedDropped++ } else { $script:cacheCiteDropped++ }
                }
            }
            if ($null -ne $lv) { $script:cacheHits++ }
            elseif ($runLive.ContainsKey($n)) {
                # COS-READERS-ALL-ADVISORS-1: another advisor file of this PR already read it in this run; only the cited-id test is this file's own
                $lv = $runLive[$n]
                $trustWhy = Test-LiveReadTrust $n ([string]$e.text) $lv
                if ($trustWhy -ceq 'budget') { $script:partial = $true; break }
                if ($trustWhy) { $out.Add("UNKNOWN pr=$n reason=$trustWhy$hp"); $counts.unknown++; continue }
            }
            elseif ($script:cacheOn -and $busPass -eq 1) { $script:deferred.Add($e); continue }
            else {
                if (Test-BudgetSpent) { $script:partial = $true; break }
                if (-not (Test-LiveBudget)) { $out.Add("UNKNOWN pr=$n reason=rate-limit$hp"); $counts.unknown++; continue }
                if ($script:cacheOn) { $script:cacheMisses++ }
                #   was (r3): $lv = Read-PrLive $n
                $lvStart = [datetimeoffset]::UtcNow   # r4 (key luna r3 B1): when this read began (before its first GraphQL call); Set-CachedLive stores it only when it is settled
                $lv = Read-PrLive $n
                if ($lv -is [hashtable]) { $lv.readStart = $lvStart }
                if (-not $lv.ok -and (Test-BudgetSpent)) { $script:partial = $true; break }
                # r3 (keys luna r2 + fable r2 B1): a complete read is TRUSTED only after Test-LiveReadTrust (cited ids present; an empty comments connection cross-checked against REST).
                # Untrusted -> UNKNOWN for this PR, not cached, never NOASK / ANSWERED / UNANSWERED; a check the budget cut short is a partial stop with no row.
                if ($lv.ok) {
                    $trustWhy = Test-LiveReadTrust $n ([string]$e.text) $lv
                    if ($trustWhy -ceq 'budget') { $script:partial = $true; break }
                    if ($trustWhy) { $out.Add("UNKNOWN pr=$n reason=$trustWhy$hp"); $counts.unknown++; continue }
                }
                if ($script:cacheOn) { Set-CachedLive $n $lv }
                if ($lv.ok) { $runLive[$n] = $lv }
            }
            if (-not $lv.ok -and $lv.kind -eq 'comments') {
                $why = if ($lv.trunc) { "gh-truncated comments $($lv.err)" } else { "gh-failed comments $($lv.err)" }
                $out.Add("UNKNOWN pr=$n reason=$why$hp"); $counts.unknown++; continue
            }
            $g = [pscustomobject]@{ ok = $true; out = $lv.vt; err = '' }
            $ga = [pscustomobject]@{ ok = $true; out = $lv.at; err = '' }
        }
        if (-not $g.ok) { $out.Add("UNKNOWN pr=$n reason=gh-failed $(([string]$g.err).Trim() -replace '\s+', ' ')"); $counts.unknown++; continue }
        if (-not $ga.ok) { $out.Add("UNKNOWN pr=$n reason=gh-failed comments $(([string]$ga.err).Trim() -replace '\s+', ' ')"); $counts.unknown++; continue }
        #   was: try { $state = ([string](($g.out | ConvertFrom-Json).state)).Trim().ToUpperInvariant() }
        # r5 (folds adversary pass ab08b2b5 A2, same class as the key sol r4 blocker): the state must be a JSON string; an array ["CLOSED"] (or several objects' states) was [string] coerced to CLOSED
        #   was (r5): try { $st5 = ($g.out | ConvertFrom-Json).state; if ($st5 -isnot [string]) { throw 'state-not-a-json-string' }; $state = $st5.Trim().ToUpperInvariant() }
        # r6 (adversary pass 20a2d9ce A1, blocker): an array root ([null,{"state":"CLOSED"}], [{"state":"CLOSED"}]), a duplicate or case-variant name, a trailing comma or any other member is
        # unreadable (Read-ViewStateStrict), never a CLOSED that makes the verdict alone no ask (NOASK state=CLOSED, exit 0)
        #   was (r6): try { $st5 = Read-ViewStateStrict ([string]$g.out); if ($null -eq $st5) { throw 'view-not-one-state-object' }; $state = $st5.Trim().ToUpperInvariant() }
        # r7 (key fable r6 B2, blocker; opus r6 hardening 1): the state is taken EXACTLY as read, never trimmed or case-folded, so the ordinal OPEN / CLOSED / MERGED membership test below
        # sees the raw text: "CLO<U+017F>ED" (ToUpperInvariant made it CLOSED) and "<LF>CLOSED" (Trim made it CLOSED) are UNKNOWN pr-state-unrecognised, exit 20, never NOASK state=CLOSED.
        # The live $lv.vt state is the GraphQL PullRequestState enum value (already exact upper-case ASCII, checked by the strict schema), so nothing readable is lost.
        try { $st5 = Read-ViewStateStrict ([string]$g.out); if ($null -eq $st5) { throw 'view-not-one-state-object' }; $state = [string]$st5 }
        catch { $out.Add("UNKNOWN pr=$n reason=gh-json-unparsable"); $counts.unknown++; continue }
        $parsed = $null
        # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1 (A2 sibling): the -GhDataDir <N>.api.json seam text is strict JSON first (ConvertFrom-Json keeps the last of two equal names)
        # r4 (key sol r3 S1 class sweep): "is it blank" is IsNullOrWhiteSpace, not a culture -ne '' (which called a lone NUL / U+200B blank and skipped the strict check below)
        if (-not [string]::IsNullOrWhiteSpace([string]$ga.out) -and -not (Test-StrictGqlJson ([string]$ga.out))) { $out.Add("UNKNOWN pr=$n reason=gh-json-unparsable"); $counts.unknown++; continue }
        try { $parsed = ConvertFrom-Json -InputObject $ga.out -NoEnumerate } catch { $out.Add("UNKNOWN pr=$n reason=gh-json-unparsable"); $counts.unknown++; continue }
        $fl = Flatten-CommentPages $parsed
        if (-not $fl.ok) { $out.Add("UNKNOWN pr=$n reason=comments-unparsable$hp"); $counts.unknown++; continue }
        $comments = NormalizeComments @($fl.rows)
    }
    # COS-SCAN-REVIEW-SURFACE-ASK-1 (sol SG-11): owner asks can sit in a review body, an inline review comment or a review-thread reply.
    # Fixture / GhDataDir seam: <N>.reviews.json (missing = none; text FAIL = a failed read). Live: two REST reads, any failure is UNKNOWN.
    $reviews = @()
    $revText = $null; $revFail = ''
    if ($FixtureDir) {
        #   was (r1): $rvf = Join-Path $FixtureDir "$n.reviews.json"; if (Test-Path -LiteralPath $rvf) { $revText = @([IO.File]::ReadAllText($rvf, [Text.Encoding]::UTF8)) }   (and the same for -GhDataDir)
        # r2 fix 1 (adversary pass 4defc525 A1 sibling): strict UTF-8; a file that is not well-formed UTF-8 is a failed read (UNKNOWN), never U+FFFD text
        $rvf = Join-Path $FixtureDir "$n.reviews.json"; if (Test-Path -LiteralPath $rvf) { $rvx = Read-SeamUtf8 $rvf; if ($null -eq $rvx) { $revFail = 'seam-not-strict-utf8' } else { $revText = @($rvx) } }
    } elseif ($GhDataDir) {
        $rvf = Join-Path $GhDataDir "$n.reviews.json"; if (Test-Path -LiteralPath $rvf) { $rvx = Read-SeamUtf8 $rvf; if ($null -eq $rvx) { $revFail = 'seam-not-strict-utf8' } else { $revText = @($rvx) } }
    } elseif ($null -ne $lv) {
        # COS-SCAN-REST-BUDGET-1: reviews and review-thread comments were read through GraphQL with the comments (Read-PrLive): the same <N>.reviews.json text. A failed or truncated read is UNKNOWN.
        if (-not $lv.ok) {
            $revFail = if ($lv.trunc) { "TRUNCATED $($lv.err)" } else { ([string]$lv.err).Trim() }
            if (-not $revFail) { $revFail = 'no-diagnostic (non-zero exit, empty stderr)' }
        } else { $revText = @($lv.rt) }
    } else {
        # (unreachable since COS-SCAN-REST-BUDGET-1: a live run always has $lv; kept as the record of the REST reads it replaced)
        # sol SG-12: REST review objects carry no edit time, so reviews come from GraphQL (lastEditedAt). One page of 100; a longer list is UNKNOWN.
        #   was: $gr = Exec 'gh' @('api', "repos/$Repo/pulls/$n/reviews", '--paginate', '--slurp') $GhTimeoutSec
        $own, $nm = $Repo -split '/', 2
        $q = 'query($o:String!,$r:String!,$n:Int!){repository(owner:$o,name:$r){pullRequest(number:$n){reviews(first:100){pageInfo{hasNextPage} nodes{databaseId author{login} state submittedAt lastEditedAt body}}}}}'
        #   was (r1): $gr = Exec $GhExe @(...) $GhTimeoutSec; $gc = ... Exec $GhExe @(...) $GhTimeoutSec   (unreachable; r2 fix 1, adversary 4defc525 A1 sibling: strict UTF-8 like every gh answer)
        $gr = Exec $GhExe @('api', 'graphql', '-f', "query=$q", '-F', "o=$own", '-F', "r=$nm", '-F', "n=$n") $GhTimeoutSec -RawUtf8
        $gc = if ($gr.ok) { Exec $GhExe @('api', "repos/$Repo/pulls/$n/comments", '--paginate', '--slurp') $GhTimeoutSec -RawUtf8 } else { $gr }
        if (-not $gr.ok -or -not $gc.ok) { $revFail = (([string]$gr.err + ' ' + [string]$gc.err).Trim() -replace '\s+', ' ') } else { $revText = @($gr.out, $gc.out) }
        # sol gate key r16 SG-17: a failed read is decided by .ok, never by its diagnostic text. A read that exits non-zero with empty stderr left $revFail
        # empty, so the reviews were treated as read (none) and an owner review / inline ask became NOASK.
        if ((-not $gr.ok -or -not $gc.ok) -and -not $revFail) { $revFail = 'no-diagnostic (non-zero exit, empty stderr)' }
    }
    #   was: if ($revFail) { $out.Add("UNKNOWN pr=$n reason=gh-failed reviews $revFail"); $counts.unknown++; continue }
    if ($revFail -match '^TRUNCATED ') { $out.Add("UNKNOWN pr=$n reason=gh-truncated reviews $($revFail -replace '^TRUNCATED ', '')$hp"); $counts.unknown++; continue }   # COS-SCAN-REST-BUDGET-1: a connection that says hasNextPage and has no further page
    if ($revFail) { $out.Add("UNKNOWN pr=$n reason=gh-failed reviews $revFail"); $counts.unknown++; continue }
    $revBad = $false
    foreach ($t in @($revText)) {
        if ($null -eq $t) { continue }
        if (([string]$t).Trim() -eq 'FAIL') { $revBad = $true; break }
        $pv = $null
        # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1 (adversary pass 2c363d1d A2, introduced blocker): every seam reviews text is strict JSON BEFORE ConvertFrom-Json (which keeps the LAST of two equal
        # names: "lastEditedAt":"10:00Z","lastEditedAt":null read as unedited, and a REST row's second updated_at won), so a duplicate or case-variant name is comments-unparsable.
        #   was (r6): if (-not [string]::IsNullOrWhiteSpace([string]$t) -and -not (Test-StrictGqlJson ([string]$t))) { $revBad = $true; break }   # r4 (sol r3 S1 class): a lone NUL is not blank (was a culture -ne '')
        # r7 (key fable r6 B1, blocker): an empty or whitespace-only reviews text is a failed read, not "no reviews" (the live read always writes an array, "[]" when there is none, and a
        # missing seam file is the seam's "none"); it is never let past the strict check
        if ([string]::IsNullOrWhiteSpace([string]$t) -or -not (Test-StrictGqlJson ([string]$t))) { $revBad = $true; break }
        try { $pv = ConvertFrom-Json -InputObject $t -NoEnumerate } catch { $revBad = $true; break }
        # r7 (key fable r6 B1): a JSON null root is unreadable. It used to fall to `$pv.PSObject.Properties['data']`, whose error abandoned the whole if / elseif / else under
        # ErrorActionPreference Continue, so the closing `else { $revBad = $true }` never ran and zero rows were added: ANSWERED, exit 0. Every branch below now sees a non-null root.
        if ($null -eq $pv) { $revBad = $true; break }
        $rows = @()
        if ($pv -is [array] -and @($pv | Where-Object { $_ -is [array] }).Count -gt 0) { $fr = Flatten-CommentPages $pv; if (-not $fr.ok) { $revBad = $true; break }; $rows = @($fr.rows) }
        elseif ($pv -is [array]) { $rows = @($pv) }
        elseif ($pv.PSObject.Properties['data']) {
            # r6 (adversary pass 20a2d9ce A4, major, a false blind): the GraphQL-shaped seam answer is re-read with -DateKind String, as Invoke-Gql reads a live answer, so a valid body
            # that is only an ISO time stays a string (the default parse made it a [datetime] and the walker refused it: node-field-wrong-type body, UNKNOWN for a readable answer)
            try { $pv = ConvertFrom-Json -InputObject $t -NoEnumerate -DateKind String } catch { $revBad = $true; break }
            # sol SG-12: the GraphQL reviews answer. hasNextPage (a truncated list) or a missing reviews node is unparsable, never ANSWERED.
            $rvNode = $null
            try { $rvNode = $pv.data.repository.pullRequest.reviews } catch { $rvNode = $null }
            #   was (r3): if ($null -eq $rvNode -or $null -eq $rvNode.pageInfo -or [bool]$rvNode.pageInfo.hasNextPage) { $revBad = $true; break }
            # r4 (sol S1 / S2 seam sibling): a JSON boolean hasNextPage false only, and every review node carries every field the reviews query selects (a missing lastEditedAt is not "never edited").
            if ($null -eq $rvNode -or $null -eq $rvNode.pageInfo -or -not $rvNode.pageInfo.PSObject.Properties['hasNextPage'] -or $rvNode.pageInfo.hasNextPage -isnot [bool] -or $rvNode.pageInfo.hasNextPage) { $revBad = $true; break }
            # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1 (A2 / A3 seam): the GraphQL-shaped seam answer passes the SAME reviews schema as a live answer (object root, exact names, the state enum)
            if (-not (Test-StrictGqlJson ([string]$t) 'reviews')) { $revBad = $true; break }
            if ($pv.PSObject.Properties['errors']) { $revBad = $true; break }   # r1 fix 1 (adversary 17ba8fb6 A3, minor): an answer with errors is not a completed read, even beside data
            $wRv = Walk-GqlConn $rvNode '' @{} { param($d) $null } $script:GqlFieldsReview
            if (-not $wRv.ok) { $revBad = $true; break }
            foreach ($nd in @($rvNode.nodes)) {
                if ($null -eq $nd) { continue }
                $login = if ($nd.author) { [string]$nd.author.login } else { '' }
                #   was (r3): $edited = if ($nd.lastEditedAt) { $nd.lastEditedAt } else { $nd.submittedAt }
                $edited = if ($null -ne $nd.lastEditedAt) { $nd.lastEditedAt } else { $nd.submittedAt }
                $row = [pscustomobject]@{ id = $nd.databaseId; user = [pscustomobject]@{ login = $login }; state = [string]$nd.state; body = [string]$nd.body }
                if ($nd.submittedAt) { $row | Add-Member -NotePropertyName submitted_at -NotePropertyValue $nd.submittedAt }
                if ($edited) { $row | Add-Member -NotePropertyName updated_at -NotePropertyValue $edited }
                $rows += $row
            }
        }
        else { $revBad = $true; break }
        $reviews += @(Normalize-ReviewRows $rows)
    }
    if ($revBad) { $out.Add("UNKNOWN pr=$n reason=comments-unparsable$hp"); $counts.unknown++; continue }
    if (@($reviews | Where-Object { $_.bad }).Count -gt 0) { $out.Add("UNKNOWN pr=$n reason=comments-unparsable$hp"); $counts.unknown++; continue }
    # COS-SCAN-EDITED-COMMENT-ASK-1 (sol SG-10): a comment row with no created time or an unparsable updated time is UNKNOWN (it used to be dropped silently).
    if ($null -ne $comments -and @($comments | Where-Object { $_.bad }).Count -gt 0) { $out.Add("UNKNOWN pr=$n reason=comments-unparsable$hp"); $counts.unknown++; continue }
    $commentCache[[int]$n] = $comments   # COS-SCAN-THREAD-ONLY-ASK-PR-ENUM-1
    $reviewCache[[int]$n] = $reviews; $stateRead[[int]$n] = [string]$state   # COS-READERS-ALL-ADVISORS-1: a review ask is open beside the thread asks
    $script:headingToThread = ($state -ceq 'OPEN' -and $(if ($FixtureDir) { $of0 = Join-Path $FixtureDir 'open-prs.json'; (Test-Path -LiteralPath $of0) -and [IO.File]::ReadAllText($of0) -match "(?<![0-9])$n(?![0-9])" } else { $null -ne $stateMap -and $stateMap.ContainsKey([int]$n) -and $stateMap[[int]$n] -ceq 'OPEN' }))
    # MERGE-GATE-TIP-LEGS-1: a CLOSED / MERGED PR carrying an ask is scanned like an OPEN one (post-merge asks on #448 #451 #454 were invisible when this row was SKIP).
    # The state is its own trailing field, written only when the PR is not OPEN (absent = OPEN), so the OPEN row shape is unchanged for existing readers.
    #   was (r3): if ($state -notin @('OPEN', 'CLOSED', 'MERGED')) { $out.Add("UNKNOWN pr=$n reason=pr-state-unrecognised state=$state"); $counts.unknown++; continue }
    # r4 (key sol r3 S1 class sweep): ORDINAL membership (culture -notin took "CLOSED<NUL>" from a -GhDataDir view.json for CLOSED: NOASK state=CLOSED), and the state is echoed only as
    # at most 40 chars of [A-Za-z0-9_-] (anything else '?'), as the fixture seam does, so a newline in it can never split the row.
    if ([Array]::IndexOf([string[]]@('OPEN', 'CLOSED', 'MERGED'), [string]$state) -lt 0) { $out.Add("UNKNOWN pr=$n reason=pr-state-unrecognised state=$((-join @(([string]$state).ToCharArray() | Select-Object -First 40)) -creplace '[^A-Za-z0-9_-]', '?')"); $counts.unknown++; continue }
    $stateField = if ($state -ne 'OPEN') { " state=$state" } else { '' }
    # MERGE-GATE-TIP-LEGS-1 r2: on a CLOSED / MERGED PR the verdict alone is never an ask (a merged PR's 'merged' / 'merge-ready' / 'info' verdict made 11 false UNANSWERED rows at 14:28Z);
    # only an explicit ACK request in the text is (HasAskText -ExplicitOnly: 'ACK required', 'ACK: <plan', 'starting with ACK'; the loose 'ACK and DISTINGUISH on one line' rule is OPEN-only).
    # sol gate key r15 SG-16: the two early returns below skipped the owner comment / review asks on a CLOSED / MERGED PR and the first dropped state=,
    # so a PR read as CLOSED and reopened later passed the gate with an unanswered owner ask. Kept as comments; now the bus file is an ask on a non-OPEN PR only
    # through an explicit request (as before), and the flow continues to the owner comment / review reads, whose NOASK row carries state= too.
    #   if (-not $askCand -and $state -ne 'OPEN') { $out.Add("NOASK pr=$n verdict=$verdict"); continue }   (old)
    #   if ($state -ne 'OPEN' -and -not $explicit) { $out.Add("NOASK pr=$n verdict=$verdict$stateField"); continue }   (old)
    if ($nrBus -and -not [string]::Equals([string]$state, 'OPEN', [StringComparison]::Ordinal)) { $out.Add("NEEDS-READ pr=$n ref=$nrBus"); $counts.needs_read++; $out.Add("UNKNOWN pr=$n reason=needs-read ref=$nrBus$nrHp"); $counts.unknown++; continue }   # COS-SCAN-OPEN-PR-NEEDS-READ-IS-UNANSWERED-1 r1: CLOSED / MERGED (read): the old rows
    if ($state -ne 'OPEN') { $askCand = [bool]$explicit }

    # COS-SCAN-NO-HEADER-ADVISORY-PARSE-1 r2: a Form A advisory record has no time. Date it from the OLDEST owner comment that opens with a parsable advisory header naming this PR (its created_at),
    # else the file's bus commit time (ask_src=bus-commit), else NEEDS-READ (the file's row is UNKNOWN reason=needs-read; nothing is guessed).
    if ($p.src -eq 'advisory-pending') {
        $advC = @(@($comments) | Where-Object {
                $null -ne $_ -and $null -ne $_.created -and [string]::Equals(([string]$_.author).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase) -and ($ld = Parse-AdvisoryLead $_.body) -and $ld.ok -and $ld.pr -eq $n
            } | Sort-Object { $_.created }) | Select-Object -First 1
        # COS-SCAN-DOT-BUS-FORMS-2 r1 (adversary pass A1): a Form C / D record is rewritten in place for every later review (bus pr-847.md: 4 commits, pr-838.md: 6+), so the OLDEST owner
        # advisory comment would date every rewrite and an ACK to the first review would answer them all. Such a record is dated ONLY by the newest bus commit of its file (below).
        if ($p.h.ContainsKey('dbf.busDated')) { $advC = $null }
        if ($null -ne $advC) { $p.when = $advC.created; $p.src = 'advisory-comment' }
        else {
            $fbW = Get-FeedbackCommitTime $e
            if ($null -ne $fbW) { $p.when = $fbW; $p.src = 'bus-commit' }
            else {
                $nrFile = if ($e.ContainsKey('path') -and $e.path) { Format-BusTok ([string]$e.path) } elseif ($e.agent) { Format-BusTok ([string]$e.source) } else { "pr-$n.md" }   # r3 (fable r2 hardening 1): printable ASCII (was: [string]$e.path)
                # COS-SCAN-OPEN-PR-NEEDS-READ-IS-UNANSWERED-1 r1: on an OPEN PR (the state was read above) the record is an unread ask, rowed below ($nrBus); else the old rows
                if ([string]::Equals([string]$state, 'OPEN', [StringComparison]::Ordinal)) { $nrBus = $nrFile; $nrHp = $hp }
                else {
                $out.Add("NEEDS-READ pr=$n ref=$nrFile"); $counts.needs_read++
                $out.Add("UNKNOWN pr=$n reason=needs-read ref=$nrFile$hp"); $counts.unknown++; continue
                }
            }
        }
    }
    # COS-SCAN-NO-HEADER-ADVISORY-PARSE-1 r2: an owner comment whose first word is ADVISORY but whose header does not parse (or names another PR) cannot be dated or read: NEEDS-READ pr=<n> ref=comment-<id>.
    # The PR keeps its normal row below, except that an ANSWERED / NOASK row is replaced by UNKNOWN reason=needs-read (a record nobody could read must not look settled).
    $nrRef = ''
    foreach ($c0 in @($comments | Where-Object { $null -ne $_ -and [string]::Equals(([string]$_.author).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase) -and $_.body -cmatch '^\s*ADVISORY\b' })) {
        $ld0 = Parse-AdvisoryLead $c0.body
        if ($null -eq $ld0 -or -not $ld0.ok -or $ld0.pr -ne $n) {
            $out.Add("NEEDS-READ pr=$n ref=comment-$($c0.id)"); $counts.needs_read++
            if (-not $nrRef) { $nrRef = "comment-$($c0.id)" }
        }
    }

    # COS-SCAN-OPEN-PR-NEEDS-READ-IS-UNANSWERED-1 r1: a needs-read record on an OPEN PR. Its time is the newest bus commit of the file (fixture: <N>.latest-committed.txt, else
    # <N>.committed.txt), raised to the newest owner comment / owner review that asks (its newest edit: no history is read, so an edit only ever makes the ask later). Only an OWNER
    # `ACK:` / `DISTINGUISH:` comment strictly newer than that answers it. A time that cannot be read answers nothing: UNANSWERED ask_utc=UNKNOWN (named, exit 10, never ANSWERED).
    if ($nrBus) {
        $nrAsk = $null
        $nrLc = Get-FeedbackLatestCommitTime $e
        if ($nrLc.state -eq 'ok') { $nrAsk = $nrLc.when } elseif ($nrLc.state -eq 'skip') { $nrAsk = Get-FeedbackCommitTime $e }
        if ($null -ne $nrAsk) {
            foreach ($nc in @($comments | Where-Object { $null -ne $_ -and $null -ne $_.created -and [string]::Equals(([string]$_.author).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase) -and $_.body -notmatch '^\s*(ACK|DISTINGUISH):' -and (Test-OwnerCommentAsk $_.body $false) })) {
                $nct = if ($null -ne $nc.updated) { $nc.updated } else { $nc.created }
                if ($nct -gt $nrAsk) { $nrAsk = $nct }
            }
            foreach ($nv in @($reviews | Where-Object { $null -ne $_ -and $null -ne $_.created -and [string]::Equals(([string]$_.author).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase) -and (HasAskText $_.body) })) {
                $nvt = if ($null -ne $nv.updated) { $nv.updated } else { $nv.created }
                if ($nvt -gt $nrAsk) { $nrAsk = $nvt }
            }
        }
        $nrHit = $null; $nrKind = ''
        if ($null -ne $nrAsk) {
            foreach ($nc in @($comments | Where-Object { $null -ne $_ -and $null -ne $_.created -and [string]::Equals(([string]$_.author).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase) } | Sort-Object { $_.created })) {
                if (-not ($nc.created -gt $nrAsk)) { continue }   # strictly newer
                $nm = [regex]::Match([string]$nc.body, '^\s*(ACK|DISTINGUISH):')
                if ($nm.Success -and -not (Test-ReplyFitsBusAsk ([string]$nc.body) $n ([string]$e.text) $(if ($e.agent) { "pr-$n-$($e.agent).md" } else { "pr-$n.md" }))) { continue }   # COS-READERS-ALL-ADVISORS-1 r2
                if ($nm.Success) { $nrHit = $nc; $nrKind = $nm.Groups[1].Value; break }
            }
        }
        $out.Add("NEEDS-READ pr=$n ref=$nrBus"); $counts.needs_read++
        # COS-READERS-ALL-ADVISORS-1: an answer to the newest ask leaves any other counted ask open (dated by the newest one still open)
        if ($nrHit) {
            $nrPer = Get-OpenBusAsks $comments $reviews @($comments | Where-Object { $null -ne $_ -and $null -ne $_.created -and [string]::Equals(([string]$_.author).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase) -and $_.body -cmatch '^\s*(ACK|DISTINGUISH):' }) $state $n
            if ($nrPer.open.Count -gt 0 -or $nrPer.unread.Count -gt 0) { $nrHit = $null; $nrAsk = if ($nrPer.open.Count -gt 0) { $nrPer.open[-1].at } else { $nrAsk } }
            elseif ($null -ne $nrPer.hit -and $nrPer.hit.created -gt $nrAsk) { $nrHit = $nrPer.hit; $nrKind = [regex]::Match([string]$nrHit.body, '^\s*(ACK|DISTINGUISH):').Groups[1].Value }
        }
        if ($nrHit -and $nrRef) { $out.Add("UNKNOWN pr=$n reason=needs-read ref=$nrRef$hp"); $counts.unknown++ }   # an unreadable owner ADVISORY comment may be a newer ask (same rule as below)
        elseif ($nrHit) { $out.Add("ANSWERED pr=$n by=$($nrHit.id) $(Fmt $nrHit.created) author=$($nrHit.author) kind=$nrKind ref=$nrBus ask_src=needs-read"); $counts.answered++; Set-BusAsk $n $nrAsk }
        else {
            $nrDl = Get-AskDeadline $nrAsk
            $out.Add("UNANSWERED pr=$n head=$head8 ask_utc=$(Fmt $nrAsk) deadline=$nrDl ref=$nrBus ask=$(Get-NeedsReadAskTok ([string]$e.text)) ask_src=needs-read"); $counts.unanswered++; $busOpen[[int]$n] = $true
            if ($null -ne $nrAsk) { Set-BusAsk $n $nrAsk }
        }
        continue
    }
    # COS-SCAN-LATEST-ASK-1 r1: the ask time is the NEWEST ask, not the first. Candidates, newest wins: the bus header time (ask_src=header, or bus-commit when the header has no reviewed_utc), a stamped
    # section of the bus file that holds an ACK request (section), an owner-account PR comment newer than that which holds one (comment). On a CLOSED / MERGED PR only explicit requests count in all three.
    $explicitOnly = ($state -ne 'OPEN')
    $askUtc = $p.when; $askSrc = if ($p.src -eq 'bus-commit') { 'bus-commit' } elseif ($p.src -eq 'advisory-comment') { 'comment' } else { 'header' }
    $stamps = Get-StampedAskTimes $e.text $explicitOnly $busHeads
    foreach ($st in $stamps) { if ($st -gt $askUtc) { $askUtc = $st; $askSrc = 'section' } }
    $ownComments = @($comments | Where-Object { $null -ne $_.created -and [string]::Equals(([string]$_.author).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase) } | Sort-Object { $_.created })
    # COS-HEADER-AHEAD-OF-ASK-COMMENT-1 r2: the bus header is written minutes AFTER the CoS ask comment it names (#468 r10 +7 min, #465 r7 +11 min, #470 +58 s), so an ACK posted in between read as older than the ask.
    # When the header's `asks:` URL (`.../pull/<N>#issuecomment-<id>`, same PR) resolves to an OWNER-account comment of this PR, the ask time is min(header reviewed_utc, that comment's created_at).
    # Only a header that is not in the future against the scan clock ($now) is moved (a forged future header must not turn an ask into ANSWERED), only while the ask is still dated by the header, and an outsider / absent / other-PR comment resolves to nothing (today's behaviour).
    # created_at, not the edit time: an owner ask comment edited later is still a newer ask by the SG-10 loop below.
    if ($p.src -eq 'header' -and $askSrc -eq 'header' -and $p.when -le $now -and $h.ContainsKey('asks')) {
        $am = [regex]::Match([string]$h['asks'], '/pull/(\d+)#issuecomment-(\d+)\s*$')
        if ($am.Success -and [int]$am.Groups[1].Value -eq $n) {
            $ac = @($ownComments | Where-Object { [string]::Equals([string]$_.id, $am.Groups[2].Value, [StringComparison]::Ordinal) }) | Select-Object -First 1   # r4 (sol r3 S1 class): ordinal (was -eq: a seam id "<digits><NUL>" matched)
            #   was (r1): if ($null -ne $ac -and $ac.created -lt $askUtc) { $askUtc = $ac.created }   (adversary 1e1ecaac:A13: a comment that asks nothing moved the ask before an older reply)
            if ($null -ne $ac -and $ac.created -lt $askUtc -and ((Test-CountedAsk ([string]$ac.body) 'OPEN') -or (Test-OwnerCommentAsk ([string]$ac.body) $false))) { $askUtc = $ac.created }
        }
    }
    $ownAnswers = @($ownComments | Where-Object { $_.body -cmatch '^\s*(ACK|DISTINGUISH):' })   # r8b (adversary 3c003dc2 A2): -cmatch, as the answer match below ([regex]::Match); 'ack:' answers nothing, so it never causes a read   # COS-SCAN-ASK-EDIT-HISTORY-1: the answers an edited ask could be hiding
    $askLow = $askUtc; $lowSrc = $askSrc; $unread = @()   # COS-SCAN-ASK-EDIT-HISTORY-1 r6
    # r9 (adversary pass c69ac6ab A6): the newest ask of this row that is proven WITHOUT a history read, from the same predicates the loops below use. An owner ask comment counts at its created time
    # (its lo bound is never earlier), an owner review ask at its updated time (reviews are never history-read), the newest bus commit at its time (read here, before any history read: it was read
    # after the comment loop, the same call, the same UNKNOWN when unreadable). Each later loop only RAISES the bounds to these times, so an edit older than $laterAsk decides nothing.
    $lcPre = $null
    $refused = [Collections.Generic.List[object]]::new()   # COS-SCAN-GROK-ASK-HEADER-R17-FIXTURES-1: times of the owner comments / reviews the parser refuses: each may hold a heading ask
    if ($p.src -ne 'bus-commit' -and (HasAskText $e.text -ExplicitOnly:$explicitOnly -Headings $busHeads)) {
        $lcPre = Get-FeedbackLatestCommitTime $e
        if ($lcPre.state -eq 'unreadable') { $out.Add("UNKNOWN pr=$n reason=latest-commit-time-unreadable$hp"); $counts.unknown++; continue }
    }
    $laterTimes = @($ownComments | Where-Object { $_.body -cnotmatch '^\s*(ACK|DISTINGUISH):' -and (Test-OwnerCommentAsk $_.body $explicitOnly) } | ForEach-Object { $_.created })
    $laterTimes += @($reviews | Where-Object { $null -ne $_.created -and $null -ne $_.updated -and [string]::Equals(([string]$_.author).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase) -and (HasAskText $_.body -ExplicitOnly:$explicitOnly) } | ForEach-Object { $_.updated })
    if ($null -ne $lcPre -and $lcPre.state -eq 'ok' -and @($stamps | Where-Object { $_ -ge $lcPre.when }).Count -eq 0) { $laterTimes += @($lcPre.when) }
    $laterAsk = if ($laterTimes.Count -gt 0) { @($laterTimes | Sort-Object)[-1] } else { $null }
    # r2 fix 2 (adversary 28253086 A1): the answer floor = the newest proven ask: $laterAsk, or the header / section ask time when the bus file itself asks ($askCand; a green header is no ask, SG-13)
    $floorAsk = $laterAsk
    if ($askCand -and $null -ne $askLow -and ($null -eq $floorAsk -or $askLow -gt $floorAsk)) { $floorAsk = $askLow }
    foreach ($c in $ownComments) {
        # a comment that itself starts with ACK: / DISTINGUISH: is an answer, never an ask, even when it quotes 'ACK required'
        # SG-13: with no ask in the bus file ($askCand false) the green header time is no floor, so the first owner ask found counts at its own time.
        $cFloorOff = (-not $askCand -and $askSrc -notin @('comment', 'review'))
        #   was: if (($cFloorOff -or $c.updated -gt $askUtc) -and $c.body -notmatch '^\s*(ACK|DISTINGUISH):' -and ((HasAskText $c.body -ExplicitOnly:$explicitOnly) -or (Test-FollowUpAsk $c.body))) { $askUtc = $c.updated; $askSrc = 'comment' }   # SG-10: dated by the newest edit (was created)
        # COS-SCAN-ASK-EDIT-HISTORY-1: the ask is dated by Resolve-AskEditTime ($c.updated unless its trusted history proves every later edit formatting-only).
        # r6: the newest ask time is tracked twice: $askUtc = the latest it can be, $askLow = the earliest it can be. They differ only when an edit history could not be read.
        $isAsk = $false
        if (($cFloorOff -or $c.updated -gt $askLow) -and $c.body -cnotmatch '^\s*(ACK|DISTINGUISH):') {
            $isAsk = Test-OwnerCommentAsk $c.body $explicitOnly
            if ($null -eq $isAsk) { $refused.Add($c.updated) }
        }
        if ($isAsk) {
            $ct =Resolve-AskEditTime $c $ownAnswers $laterAsk $floorAsk   # r9 (A6): was Resolve-AskEditTime $c $ownAnswers   r2 fix 2 (A1): + the proven-ask floor
            #   was (r1): if ($ct.err) { $unread += @(@{ id = $c.id; err = $ct.err }) }   r2 (A6): a comment with no numeric id is named by its node id
            if ($ct.err) { $unread += @(@{ id = $(if ([string]$c.id) { $c.id } else { $c.node_id }); err = $ct.err }) }
            if ($cFloorOff -or $ct.hi -gt $askUtc) { $askUtc = $ct.hi; $askSrc = 'comment' }
            if ($cFloorOff -or $ct.lo -gt $askLow) { $askLow = $ct.lo; $lowSrc = 'comment' }
            # COS-SCAN-ASK-EDIT-HISTORY-2 r3 (adversary pass e4b4624d A5, introduced major): this comment asks at $ct.lo or later (proven: a read history, or its created time), so the
            # row's ask is never earlier: the floor rises for the NEXT comment (r2 fixed it before the loop, so a read that proved a newer ask still let an irrelevant history spend the cap).
            if ($null -ne $ct.lo -and ($null -eq $floorAsk -or $ct.lo -gt $floorAsk)) { $floorAsk = $ct.lo }
        }
    }
    # COS-SCAN-REVIEW-SURFACE-ASK-1 (sol SG-11): an owner review body / inline review comment / thread reply holding an ACK request is an
    # ask dated by its newest edit. Reviews never answer (answers are issue comments only, strict), so `ACK:` in a review is not an answer.
    foreach ($rv in @($reviews | Where-Object { $null -ne $_.created -and [string]::Equals(([string]$_.author).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase) })) {
        $rFloorOff = (-not $askCand -and $askSrc -notin @('comment', 'review'))   # SG-13: the green header time is no floor
        #   was: if (($rFloorOff -or $rv.updated -gt $askUtc) -and (HasAskText $rv.body -ExplicitOnly:$explicitOnly)) { $askUtc = $rv.updated; $askSrc = 'review' }
        $isAsk = $false
        if ($rFloorOff -or $rv.updated -gt $askLow) {
            $isAsk = Test-OwnerAsk $rv.body $explicitOnly
            if ($null -eq $isAsk) { $refused.Add($rv.updated) }
        }
        if ($isAsk) {   # COS-SCAN-ASK-EDIT-HISTORY-1 r6: both bounds
            if ($rFloorOff -or $rv.updated -gt $askUtc) { $askUtc = $rv.updated; $askSrc = 'review' }
            $askLow = $rv.updated; $lowSrc = 'review'
        }
    }
    # COS-SCAN-UNDATED-ASK-1 r1b (sol SG-08): one more candidate, the newest bus commit that changed this file, for a follow-up ask under an UNSTAMPED heading. Only a file whose text holds an ACK request is read
    # (a header-time commit of the same file has no ask to date), only when the header did not already fall back to the commit time, and not when a stamped ask section already dates the file at or after that commit.
    # A commit time that cannot be read is UNKNOWN: an unread file never reads as ANSWERED.
    if ($null -ne $lcPre) {   # the same condition as above the comment loop ($lcPre is read exactly then)
        #   was: $lc =Get-FeedbackLatestCommitTime $e; if ($lc.state -eq 'unreadable') { ...UNKNOWN reason=latest-commit-time-unreadable...; continue }   (r9: read once, above the comment loop)
        $lc = $lcPre
        #   was: if ($lc.state -eq 'ok' -and $lc.when -gt $askUtc -and @($stamps | Where-Object { $_ -ge $lc.when }).Count -eq 0) { $askUtc = $lc.when; $askSrc = 'bus-commit-latest' }
        if ($lc.state -eq 'ok' -and $lc.when -gt $askLow -and @($stamps | Where-Object { $_ -ge $lc.when }).Count -eq 0) {   # COS-SCAN-ASK-EDIT-HISTORY-1 r6: both bounds
            if ($lc.when -gt $askUtc) { $askUtc = $lc.when; $askSrc = 'bus-commit-latest' }
            $askLow = $lc.when; $lowSrc = 'bus-commit-latest'
        }
    }
    # A refused comment / review newer than the newest known ask (or any, when no ask is known) may be the ask: UNKNOWN. An older one cannot change the row. Decided here, against the final
    # ask time, so the order the rows arrive in never matters (adversary 465a382d:A4). An owner ACK: / DISTINGUISH: strictly newer than the refused one answers it, ask or not.
    $noAskKnown = (-not $askCand -and $askSrc -notin @('comment', 'review'))
    $lastReply = @($ownAnswers | ForEach-Object { $_.created })[-1]   # $ownAnswers is sorted by created (a filter of $ownComments)
    if (@($refused | Where-Object { ($noAskKnown -or $_ -gt $askUtc) -and -not ($null -ne $lastReply -and $lastReply -gt $_) }).Count -gt 0) { $out.Add("UNKNOWN pr=$n reason=markdown-unparsable$hp"); $counts.unknown++; continue }
    # green header, no ask text: the row stays NOASK unless an owner comment turned out to be the ask
    if (-not $askCand -and $askSrc -notin @('comment', 'review')) {
        if ($nrRef) { $out.Add("UNKNOWN pr=$n reason=needs-read ref=$nrRef$hp"); $counts.unknown++; continue }   # COS-SCAN-NO-HEADER-ADVISORY-PARSE-1 r2
        $out.Add("NOASK pr=$n verdict=$verdict$stateField"); continue
    }   # SG-11: a review ask counts too; SG-16: state= kept on a CLOSED / MERGED PR
    # sol gate key r8 SG-09 (2026-10-16T22:15Z): EVERY ask source is now strict. An ACK in the same second as the ask cannot be shown
    # to have read it (a new ask committed within that second kept the old ANSWERED row), so an ACK must be strictly newer than the ask.
    $strictOld = ($askSrc -ne 'header' -and $askSrc -ne 'bus-commit')
    $strict = $true   # was $strictOld: a section / comment / newest-commit ask is answered only by something strictly NEWER; the header time kept the original 'ator after'
    $hit = $null; $kind = ''
    $busOwnAsk = ($askSrc -in @('header', 'section', 'bus-commit', 'bus-commit-latest')); $busLeaf = $(if ($e.agent) { "pr-$n-$($e.agent).md" } else { "pr-$n.md" })   # COS-READERS-ALL-ADVISORS-1 r2
    # MERGE-GATE-TIP-LEGS-1 r3 (sol MG-R2-05, fable MG-R2-06): only the OWNER account (the hub posts under it) can answer; an outside commenter's 'ACK:' discharges nothing.
    foreach ($c in $ownComments) {
        if (-not (($strict -and $c.created -gt $askUtc) -or (-not $strict -and $c.created -ge $askUtc))) { continue }
        $mm = [regex]::Match($c.body, '^\s*(ACK|DISTINGUISH):')
        if ($mm.Success -and $busOwnAsk -and -not (Test-ReplyFitsBusAsk ([string]$c.body) $n ([string]$e.text) $busLeaf)) { continue }   # r2: it names other comments only
        if ($mm.Success) { $hit = $c; $kind = $mm.Groups[1].Value; break }
    }
    # COS-SCAN-ASK-EDIT-HISTORY-1 r6: no answer is newer than the latest possible ask time, but one is newer than the earliest: the verdict hangs on an unread history, so it is UNKNOWN.
    # With no answer newer than even the earliest time the ask is open whatever the history says: UNANSWERED, dated by the newest PROVEN ask ($askLow; equal to $askUtc when every history was read).
    $lowHit = (-not $hit -and $unread.Count -gt 0 -and @($ownAnswers | Where-Object { $_.created -gt $askLow -and $_.body -cmatch '^\s*(ACK|DISTINGUISH):' }).Count -gt 0)
    if ($lowHit) {
        # r8 (key opus r7 hardening 1): header_pr=<n> always. The unread comment was read from PR <n>'s own thread, so the row is about PR <n> alone; with a header that has no pr: line
        # r7 wrote no header_pr and the merge gate read the row as blind for every PR (the thread row below writes header_pr=$n for the same reason). A header pr equals $n here (mismatch is UNKNOWN above).
        #   was: $out.Add("UNKNOWN pr=$n reason=$(Format-EditUnread $unread)$hp"); ...
        $out.Add("UNKNOWN pr=$n reason=$(Format-EditUnread $unread) header_pr=$n"); $counts.unknown++; Set-BusAsk $n $askLow; $busUnread[[int]$n] = $true
    } elseif ($hit -and $nrRef) {
        $out.Add("UNKNOWN pr=$n reason=needs-read ref=$nrRef$hp"); $counts.unknown++   # COS-SCAN-NO-HEADER-ADVISORY-PARSE-1 r2: an unreadable advisory comment may be a newer ask; the answer cannot be trusted to settle it
    } elseif ($hit -and ($per = Get-OpenBusAsks $comments $reviews $ownAnswers $state $n).open.Count -gt 0) {
        # COS-READERS-ALL-ADVISORS-1: the newest ask has an answer but another counted ask does not: the row stays UNANSWERED, dated by the newest ask still open
        $oa = $per.open[-1]
        $out.Add("UNANSWERED pr=$n head=$head8 ask_utc=$(Fmt $oa.at) deadline=$(Get-AskDeadline $oa.at) verdict=$verdict$stateField ask_src=$($oa.src)"); $counts.unanswered++; Set-BusAsk $n $askUtc; $busOpen[[int]$n] = $true
    } elseif ($hit -and $per.unread.Count -gt 0) {
        $out.Add("UNKNOWN pr=$n reason=$(Format-EditUnread $per.unread) header_pr=$n"); $counts.unknown++; Set-BusAsk $n $askLow; $busUnread[[int]$n] = $true
    } elseif ($hit) {
        if ($null -ne $per.hit -and $per.hit.created -gt $askUtc) { $hit = $per.hit; $kind = [regex]::Match([string]$hit.body, '^\s*(ACK|DISTINGUISH):').Groups[1].Value }
        $out.Add("ANSWERED pr=$n by=$($hit.id) $(Fmt $hit.created) author=$($hit.author) kind=$kind$stateField ask_src=$askSrc"); $counts.answered++; Set-BusAsk $n $askUtc
    } else {
        $out.Add("UNANSWERED pr=$n head=$head8 ask_utc=$(Fmt $askLow) deadline=$(Get-AskDeadline $askLow) verdict=$verdict$stateField ask_src=$lowSrc");$counts.unanswered++; Set-BusAsk $n $askLow; $busOpen[[int]$n] = $true
    }
}
# COS-SCAN-REST-BUDGET-1 r2: after pass 1, the deferred misses (pass 2); after pass 2, or once the budget is spent, done.
#   was (draft): ... else { $busPass = 2; $busQueue = @($script:deferred) }   (PR order: a cold or partial run spent its budget on the OLDEST PRs, #72 #98 ..., and never reached the
#   open ones; measured live 2026-12-14T17:01Z, read=120 of=499, all of them the lowest PR numbers)
# The misses are read NEWEST ACTIVITY FIRST: REST updated_at descending (the cache-key listing), then PR number descending, so a budget that runs out leaves the least active PRs unread.
if ($script:partial -or $busPass -ge 2 -or $script:deferred.Count -eq 0) { $busQueue = $null } else { $busPass = 2; $busQueue = @($script:deferred | Sort-Object -Descending -Property @{ Expression = { if ($null -ne $script:prUpdated -and $script:prUpdated.ContainsKey([int]$_.pr)) { [string]$script:prUpdated[[int]$_.pr] } else { '' } } }, @{ Expression = { [int]$_.pr } }, @{ Expression = { [string]$_.agent }; Descending = $false }) }
}
Add-RowAgentFields $rowFrom $rowPr $rowFields
Send-NewRows
$script:phaseMs['buspass'] = [long]$script:runClock.ElapsedMilliseconds
$script:headingToThread = $false

# ---------------------------------------------------------------- thread pass (COS-SCAN-THREAD-ONLY-ASK-PR-ENUM-1)
# Which PRs: every OPEN PR, then the recently merged ones with no bus record ($mergedRecent). Live: from the PR-state list the scan already fetched (`gh pr list --state all --json number,state,mergedAt`, one call, so no new call and the existing call-count tests keep their shape).
#   If that list could not be read the scan already wrote UNKNOWN pr=- reason=pr-state-list-failed (exit 20) and the thread pass has nothing to enumerate.
#   Fixture: <FixtureDir>\open-prs.json (array of numbers or { number }); absent = the thread pass is off, so every existing fixture dir keeps its old output byte for byte.
# A PR with a bus record keeps its bus row; a thread row is added only when the thread holds an ask NEWER than the ask the bus row dated ($busAsk). Comments of a bus PR come from $commentCache (read once by the bus pass).
# A PR with no bus record is read here (live: one GraphQL `comments` connection; fixture: <N>.comments.json; -GhDataDir: <N>.api.json). Unreadable = UNKNOWN (never "no ask").
# Rows: UNANSWERED pr=<n> head=unknown ask_utc= deadline= ask_comment=<id> ask_src=thread   /   ANSWERED pr=<n> by=<id> <utc> author=<login> kind=<ACK|DISTINGUISH> ask_src=thread
#       (no verdict= field: merge-gate-tip-legs reads verdict= as "Dot's verdict"). A thread-only PR with no ask adds NO row (no NOASK noise). Every row names pr=<n>, so $threadRows is added to files= (the gate checks files= against the per-PR row count).
$threadRows = 0
$openNums = $null
if ($FixtureDir) {
    $opf = Join-Path $FixtureDir 'open-prs.json'
    if (Test-Path -LiteralPath $opf) {
        #   was (r5): try { $openNums = @(@([IO.File]::ReadAllText($opf, [Text.Encoding]::UTF8) | ConvertFrom-Json) | ForEach-Object { if ($_ -is [ValueType]) { [int]$_ } else { [int]$_.number } }) }
        # r6 (adversary pass 20a2d9ce A10, same class): the root is a JSON array and each entry a positive whole number or an object whose number is one ([int] made null PR 0 and 1.5 PR 2,
        # so the scan read an invented PR); anything else throws (UNKNOWN pr=- reason=open-prs-unparsable).
        # (the array is assigned first: @(<the function call>) wrapped the returned array as ONE element, so every list read as malformed)
        #   was (r6 head e6be9c09): try { $opArr = ConvertFrom-SeamRowArray ([IO.File]::ReadAllText($opf, [Text.Encoding]::UTF8)); $openNums = @($opArr | ForEach-Object {
        # r6 (adversary pass 8 e6be9c09 A1, blocker): strict UTF-8 and strict JSON first, as every other seam file (ConvertFrom-Json kept the LAST of two equal names, so
        # [{"number":2501,"number":2502}] read as PR 2502 and the thread pass skipped 2501); a blank, duplicate-name or case-variant-name list throws (open-prs-unparsable)
        try { $opTxt = Read-SeamUtf8 $opf; if ($null -eq $opTxt -or -not (Test-StrictGqlJson $opTxt)) { throw 'open-prs-not-strict' }; $opArr = ConvertFrom-SeamRowArray $opTxt; $openNums = @($opArr | ForEach-Object { $ov = $(if ($_ -is [System.Management.Automation.PSCustomObject] -and $null -ne $_.PSObject.Properties['number'] -and $_.PSObject.Properties['number'].Name -ceq 'number') { $_.number } else { $_ }); if (-not (($ov -is [int] -or $ov -is [long]) -and $ov -ge 1 -and $ov -le [int]::MaxValue)) { throw 'open-prs-entry-malformed' }; [int]$ov }) }
        catch { $out.Add('UNKNOWN pr=- reason=open-prs-unparsable'); $counts.unknown++ }
    }
} elseif ($null -ne $stateMap) {
    $openNums = @($stateMap.Keys | Where-Object { $stateMap[$_] -eq 'OPEN' } | Sort-Object)
}
$busPrs = @{}
foreach ($e1 in $files) { $busPrs[[int]$e1.pr] = $true }
#   was (draft): $script:threadTotal = @($openNums | Where-Object { $null -ne $_ }).Count   (counted an open PR with a bus record twice)
$threadNums = @(@($openNums | Where-Object { $null -ne $_ } | ForEach-Object { [int]$_ }) + @($mergedRecent | ForEach-Object { [int]$_ } | Where-Object { @($openNums) -notcontains $_ }))   # open PRs first, then the recently merged ones
$script:threadTotal = @($threadNums | Where-Object { -not $busPrs.ContainsKey([int]$_) }).Count; $script:threadSeen = 0   # COS-SCAN-REST-BUDGET-1 r2: of= / read= of a partial run: the PRs WITHOUT a bus record (a bus PR is counted once, by its bus row)
$threadOnly = @($threadNums | Where-Object { -not $busPrs.ContainsKey([int]$_) })
foreach ($n in $threadNums) {
    $isMerged = $mergedRecent -contains $n
    Send-NewRows   # COS-SCAN-REST-BUDGET-1 r2
    if ($script:partial -or (Test-BudgetSpent)) { $script:partial = $true; break }   # r2: a partial bus pass (or a spent budget) ends the thread pass too; the pr=- partial row makes the run blind
    if (-not $busPrs.ContainsKey([int]$n)) { $script:threadSeen++ }   # r2: read= counts this thread-only PR (taken back below when its read is cut short)
    $n = [int]$n
    $isBus = $busPrs.ContainsKey($n)
    $cm = $null
    if ($isBus) {
        if (-not $busUnread.ContainsKey($n) -and @($out | Where-Object { $_ -match "^UNKNOWN pr=$n\b" }).Count -gt 0) { continue }   # the bus row is already blind for this PR (r6: an unread edit history does not hide a proven thread ask)
        if (-not $commentCache.ContainsKey($n)) { continue }                                     # the bus pass read no comments (nothing to add)
        $cm = $commentCache[$n]
    } elseif ($FixtureDir) {
        $cf = Join-Path $FixtureDir "$n.comments.json"
        if (-not (Test-Path -LiteralPath $cf)) { $out.Add("UNKNOWN pr=$n reason=thread-comments-missing"); $counts.unknown++; $threadRows++; continue }
        #   was (r1): try { $cm = NormalizeComments (@((& { $cx = [IO.File]::ReadAllText($cf, [Text.Encoding]::UTF8); if ($cx.Trim() -ne '' -and -not (Test-StrictGqlJson $cx)) { throw 'seam-json-not-strict' }; $cx }) | ConvertFrom-Json)) }
        # r2 fix 1 (adversary pass 4defc525 A1 sibling; A7 advisory, thread sibling): strict UTF-8, then strict JSON with NO blank bypass
        #   was (r5): try { $cm = NormalizeComments (@((& { $cx = Read-SeamUtf8 $cf; if ($null -eq $cx) { throw 'seam-not-strict-utf8' }; if (-not (Test-StrictGqlJson $cx)) { throw 'seam-json-not-strict' }; $cx }) | ConvertFrom-Json)) }
        # r6 (adversary pass 20a2d9ce A1 sibling :1744): the root must be a JSON array (ConvertFrom-SeamRowArray); a bare object or null root is unparsable, never one row
        try { $cm = NormalizeComments (ConvertFrom-SeamRowArray (& { $cx = Read-SeamUtf8 $cf; if ($null -eq $cx) { throw 'seam-not-strict-utf8' }; if (-not (Test-StrictGqlJson $cx)) { throw 'seam-json-not-strict' }; $cx })) }   # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1 (A2 sibling): strict JSON first (no duplicate / case-variant name)
        catch { $out.Add("UNKNOWN pr=$n reason=fixture-comments-unparsable"); $counts.unknown++; $threadRows++; continue }
    } elseif ($GhDataDir) {
        $af = Join-Path $GhDataDir "$n.api.json"
        if (-not (Test-Path -LiteralPath $af)) { $out.Add("UNKNOWN pr=$n reason=thread-comments-missing"); $counts.unknown++; $threadRows++; continue }
        #   was (r1): $atxt = [IO.File]::ReadAllText($af, [Text.Encoding]::UTF8)
        $atxt = Read-SeamUtf8 $af; if ($null -eq $atxt) { $atxt = 'FAIL' }   # r2 fix 1 (adversary pass 4defc525 A1 sibling): not well-formed UTF-8 = a failed read
        $pj = $null
        #   was: if ($atxt.Trim() -ne 'FAIL') { try { $pj = ConvertFrom-Json -InputObject $atxt -NoEnumerate } catch { $pj = $null } }
        if ($atxt.Trim() -ne 'FAIL' -and ([string]::IsNullOrWhiteSpace($atxt) <# r4 (sol r3 S1 class): was a culture -eq '' #> -or (Test-StrictGqlJson $atxt))) { try { $pj = ConvertFrom-Json -InputObject $atxt -NoEnumerate } catch { $pj = $null } }   # COS-SCAN-GQL-RESPONSE-SCHEMA-1 r1 (A2 sibling): strict JSON first
        $fl1 = if ($null -ne $pj) { Flatten-CommentPages $pj } else { @{ ok = $false } }
        if (-not $fl1.ok) { $out.Add("UNKNOWN pr=$n reason=gh-failed thread-comments"); $counts.unknown++; $threadRows++; continue }
        $cm = NormalizeComments @($fl1.rows)
    } else {
        if (-not (Test-LiveBudget)) { $out.Add("UNKNOWN pr=$n reason=rate-limit"); $counts.unknown++; $threadRows++; continue }
        $own1, $nm1 = $Repo -split '/', 2
        Read-ThreadsAhead $n $threadOnly   # r2: up to 10 PRs in one call (list on only)
        #   was (r3): $tc1 = Read-GqlConn 'comments' $script:GqlQComments @{ o = $own1; r = $nm1; n = $n } { param($d) $d.repository.pullRequest.comments }
        #   was (r4): $tc1 = Read-GqlConn 'comments' $script:GqlQComments @{ o = $own1; r = $nm1; n = $n } { param($d) $d.repository.pullRequest.comments } $script:GqlFieldsComment   # r4 (sol S2 sibling: the thread pass)
        $tc1 = Read-GqlConn 'comments' $script:GqlQComments @{ o = $own1; r = $nm1; n = $n } { param($d) $d.repository.pullRequest.timelineItems } $script:GqlFieldsComment   # CACHE-NEVER-STORES-1 r2 (thread pass sibling)
        if (-not $tc1.ok -and (Test-BudgetSpent)) { $script:partial = $true; $script:threadSeen--; break }   # COS-SCAN-REST-BUDGET-1 r2: a read the budget cut short gets no row (partial stop)
        if (-not $tc1.ok) {
            $why1 = if ($tc1.trunc) { "gh-truncated thread-comments $($tc1.err)" } else { "gh-failed thread-comments $($tc1.err)" }
            $out.Add("UNKNOWN pr=$n reason=$why1"); $counts.unknown++; $threadRows++; continue
        }
        # COS-READERS-ALL-ADVISORS-1: an EMPTY thread read is trusted only as a bus read is (Test-LiveReadTrust: REST confirms there is no issue comment)
        # r2: on a seam run without a list only a merged thread is cross-checked (suite row T1p: an open thread-only PR makes no REST call there); a live run checks every one
        if (@($tc1.nodes | Where-Object { $null -ne $_ }).Count -eq 0 -and ($isMerged -or $script:askListOn -or $GhExe -ceq 'gh')) {
            $tw = Test-LiveReadTrust $n '' @{ at = '[[]]' }
            if ($tw -ceq 'budget') { $script:partial = $true; $script:threadSeen--; break }
            if ($tw) { $out.Add("UNKNOWN pr=$n reason=$tw"); $counts.unknown++; $threadRows++; continue }
        }
        #   was (wrong: @() around the helper's List nested it as ONE element, so every live row read as bad): $cm = NormalizeComments @(ConvertTo-LiveCommentRows $tc1.nodes)
        $cm = NormalizeComments (ConvertTo-LiveCommentRows $tc1.nodes)
    }
    if (@($cm | Where-Object { $_.bad }).Count -gt 0) { $out.Add("UNKNOWN pr=$n reason=comments-unparsable"); $counts.unknown++; $threadRows++; continue }
    if (-not $isBus) { $threadGot[$n] = $cm }   # r2: for the list pass
    if (-not $isBus -and -not $isMerged) {   # a merged PR's thread is read for explicit asks only
        # an owner comment opening with ADVISORY that does not parse (or names another PR) cannot be read: NEEDS-READ, same rule as a bus PR
        $nrT = ''
        foreach ($c0 in @($cm | Where-Object { $null -ne $_ -and [string]::Equals(([string]$_.author).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase) -and $_.body -cmatch '^\s*ADVISORY\b' })) {
            $ld0 = Parse-AdvisoryLead $c0.body
            if ($null -eq $ld0 -or -not $ld0.ok -or $ld0.pr -ne $n) { $out.Add("NEEDS-READ pr=$n ref=comment-$($c0.id)"); $counts.needs_read++; if (-not $nrT) { $nrT = "comment-$($c0.id)" } }
        }
        if ($nrT) { $out.Add("UNKNOWN pr=$n reason=needs-read ref=$nrT"); $counts.unknown++; $threadRows++; continue }
    }
    #   was: $asks = @($cm | Where-Object { $null -ne $_.created -and (Test-ThreadAsk $_.body) } | Sort-Object { $_.updated })
    #   was: $ask = $asks[$asks.Count - 1]; $askT = $ask.updated   # dated by the newest edit, like every other comment ask (SG-10)
    # COS-SCAN-ASK-EDIT-HISTORY-1: each thread ask is dated by Resolve-AskEditTime (its updated time unless its edit history shows a later edit only reformatted it); the newest wins, as before.
    $tAns = @($cm | Where-Object { $null -ne $_.created -and [string]::Equals(([string]$_.author).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase) -and $_.body -cmatch '^\s*(ACK|DISTINGUISH):' })   # r8b: -cmatch (adversary 3c003dc2 A2)
    # r6: lo / hi as in the bus pass: $askT = the latest the newest ask can be, $askLow = the earliest (its comment is the newest PROVEN ask); equal unless a history could not be read.
    #   was (r8b): $asks = @($cm | Where-Object { $null -ne $_.created -and (Test-ThreadAsk $_.body) } | ForEach-Object { $rt = Resolve-AskEditTime $_ $tAns; [pscustomobject]@{ c = $_; lo = $rt.lo; hi = $rt.hi; err = $rt.err } })
    # r9 (adversary pass c69ac6ab A6, thread sibling): the newest thread ask's created time is proven with no read (its lo bound is never earlier); an edit older than it decides nothing, so it is not read.
    $tAskCs = @($cm | Where-Object { $null -ne $_.created -and $(if ($isMerged) { (Test-ThreadAsk (Remove-FencedBlocks ([string]$_.body))) -or (Test-CountedAsk ([string]$_.body) 'MERGED') } else { Test-ThreadAsk $_.body }) })
    # COS-READERS-ALL-ADVISORS-1: a bus PR's owner review asks are open beside its thread asks, so one nameless reply does not answer both
    $tRevs = @(if ($isBus -and $reviewCache.ContainsKey($n)) { $reviewCache[$n] | Where-Object { $null -ne $_ -and $null -ne $_.created -and [string]::Equals(([string]$_.author).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase) -and (Test-CountedAsk ([string]$_.body) 'OPEN') } })
    $tAll = @(@($tAskCs | ForEach-Object { [pscustomobject]@{ id = [string]$_.id; kind = 'comment' } }) + @($tRevs | ForEach-Object { [pscustomobject]@{ id = [string]$_.id; kind = 'review' } }))
    $tLater = if ($tAskCs.Count -gt 0) { @($tAskCs | ForEach-Object { $_.created } | Sort-Object)[-1] } else { $null }
    #   was (r1): $asks = @($tAskCs | ForEach-Object { $rt = Resolve-AskEditTime $_ $tAns $tLater; [pscustomobject]@{ c = $_; lo = $rt.lo; hi = $rt.hi; err = $rt.err } })
    # COS-SCAN-ASK-EDIT-HISTORY-2 r2 (adversary pass a40ab9b5 A2, introduced major): on a bus PR whose bus row already dated an ask ($busAsk) at or after this thread ask's last edit, every
    # time this comment can have (from its created time to its last edit) is covered by the bus row, so its history decides nothing: it is NOT read (no cap spent, no breaker tripped). Its
    # bounds are kept as the plain facts lo = created, hi = last edit (no read needed for either), so a NEWER thread ask of the same PR is still judged on its own bounds; every row this
    # comment alone could make is dropped as covered below.
    #   was (r2): $asks = @($tAskCs | ForEach-Object { $rt = if (...) { ... } else { Resolve-AskEditTime $_ $tAns $tLater $tLater }; [pscustomobject]@{ ... } })   (a floor fixed before the loop)
    # COS-SCAN-ASK-EDIT-HISTORY-2 r3 (adversary pass e4b4624d A5, thread sibling): the floor starts at the newest thread ask's created time and RISES to each comment's proven lo, oldest
    # comment first, so a read that proves a newer thread ask spares the later histories it makes irrelevant.
    $tFloor = $tLater
    $asks = @(foreach ($tc in @($tAskCs | Sort-Object { $_.created })) {
        $rel = if ($tAll.Count -gt 1) { Get-AskReplies $tc $tAll $tAns $n } else { $null }   # COS-READERS-ALL-ADVISORS-1: a reply names an ask, so each ask's own replies decide what is read
        $shadowed = ($tAll.Count -gt 1 -and $null -ne $tc.updated -and @($tAns | Where-Object { $_.created -gt $tc.created -and $_.created -le $tc.updated }).Count -gt 0 -and @($tAns | Where-Object { $_.created -gt $tc.updated }).Count -gt 0)
        $rt = if ($null -ne $rel) { Resolve-AskEditTime $tc (Get-EditAnswers $tc $rel) } elseif ($shadowed) { Resolve-AskEditTime $tc (Get-EditAnswers $tc $tAns) } elseif ($isBus -and $busAsk.ContainsKey($n) -and $null -ne $tc.updated -and $tc.updated -le $busAsk[$n]) { @{ lo = $tc.created; hi = $tc.updated; err = '' } } else { Resolve-AskEditTime $tc $tAns $tLater $tFloor }   # r2 fix 2 (A1): the thread row's answer floor
        if ($null -ne $rt.lo -and ($null -eq $tFloor -or $rt.lo -gt $tFloor)) { $tFloor = $rt.lo }
        [pscustomobject]@{ c = $tc; lo = $rt.lo; hi = $rt.hi; err = $rt.err }
    })
    if ($asks.Count -eq 0) { continue }
    $askT = @($asks | Sort-Object { $_.hi })[-1].hi
    $lowAsk = @($asks | Sort-Object { $_.lo })[-1]; $ask = $lowAsk.c; $askLow = $lowAsk.lo
    #   was (r1): $unread = @($asks | Where-Object { $_.err } | ForEach-Object { @{ id = $_.c.id; err = $_.err } })   r2 (A6): a comment with no numeric id is named by its node id
    $unread = @($asks | Where-Object { $_.err } | ForEach-Object { @{ id = $(if ([string]$_.c.id) { $_.c.id } else { $_.c.node_id }); err = $_.err } })
    $isCovered = { param($t) return ($isBus -and $busAsk.ContainsKey($n) -and $t -le $busAsk[$n]) }   # the bus row already covers an ask at least this new
    $hit = $null; $kind = ''
    foreach ($c in @($cm | Where-Object { $null -ne $_.created -and [string]::Equals(([string]$_.author).Trim(), [string]$OwnerLogin, [StringComparison]::OrdinalIgnoreCase) } | Sort-Object { $_.created })) {
        if ($c.created -le $askT) { continue }   # strictly newer than the ask
        $mm = [regex]::Match($c.body, '^\s*(ACK|DISTINGUISH):')
        if ($mm.Success) { $hit = $c; $kind = $mm.Groups[1].Value; break }
    }
    # r6: UNKNOWN when the verdict hangs on an unread history. header_pr=<n> is this PR itself, so the merge gate does not read the row as blind for every PR. No UNKNOWN row is added to a PR whose
    # bus row is already UNANSWERED or already UNKNOWN for an unread history; that bus row stands. A proven thread ask newer than what the bus row dated is always printed.
    $lowHit = (-not $hit -and $unread.Count -gt 0 -and @($tAns | Where-Object { $_.created -gt $askLow -and $_.body -cmatch '^\s*(ACK|DISTINGUISH):' }).Count -gt 0)
    # COS-READERS-ALL-ADVISORS-1: every ask has its own answer (Get-OpenAsks). An ask still open keeps the PR UNANSWERED however new the last reply is; the row names the newest open ask.
    $loAsks = @($asks | ForEach-Object { [pscustomobject]@{ id = [string]$_.c.id; kind = 'comment'; created = $_.c.created; at = $_.lo; c = $_.c; reminder = (Test-Reminder ([string]$_.c.body)) } })
    $hiAsks = @($asks | ForEach-Object { [pscustomobject]@{ id = [string]$_.c.id; kind = 'comment'; created = $_.c.created; at = $_.hi; c = $_.c; reminder = (Test-Reminder ([string]$_.c.body)) } })
    $rvAsks = { @($tRevs | ForEach-Object { [pscustomobject]@{ id = [string]$_.id; kind = 'review'; created = $_.created; at = $_.updated; c = $null } }) }
    # an open review ask is the bus row's to print: it is left out of the thread row, but it was open when the replies were counted
    $oLo = Get-OpenAsks @($loAsks + @(& $rvAsks)) $tAns $n   # assigned first: piping the call would pass the returned array as ONE object
    $oHi = Get-OpenAsks @($hiAsks + @(& $rvAsks)) $tAns $n
    $openLo = @($oLo | Where-Object { $null -ne $_.c })
    $openHi = @($oHi | Where-Object { $null -ne $_.c })
    if ($openLo.Count -eq 0 -and $openHi.Count -eq 0 -and $hit -and $tAll.Count -gt 1) {
        $closer = @($hiAsks | Where-Object { $null -ne $_.by } | Sort-Object { $_.at })[-1].by   # by= / kind= name the reply that answered the newest ask
        if ($null -ne $closer) { $hit = $closer; $kind = [regex]::Match([string]$hit.body, '^\s*(ACK|DISTINGUISH):').Groups[1].Value }
    }
    if ($openLo.Count -gt 0) {
        $oa = @($openLo | Sort-Object { $_.at })[-1]; $ask = $oa.c; $askLow = $oa.at; $hit = $null; $lowHit = $false
    } elseif ($openHi.Count -gt 0) {
        $hit = $null; $lowHit = ($unread.Count -gt 0)
        if (-not $lowHit) { $oa = @($openHi | Sort-Object { $_.at })[-1]; $ask = $oa.c; $askLow = @($asks | Where-Object { $_.c -eq $oa.c })[0].lo }
    }
    if ($lowHit) {
        #   was (r6..r2): if ((& $isCovered $askT) -or $busOpen.ContainsKey($n) -or $busUnread.ContainsKey($n)) { continue }
        # COS-SCAN-ASK-EDIT-HISTORY-2 r3 (adversary pass 28253086 A2, fail-closed): an UNANSWERED bus row no longer hides the thread UNKNOWN (the thread ask may be a separate, newer ask
        # whose answer hangs on the unread history), so the run exits 20. A bus row that is already UNKNOWN for this PR still stands alone (the PR is blind through it).
        if ((& $isCovered $askT) -or $busUnread.ContainsKey($n)) { continue }
        $out.Add("UNKNOWN pr=$n reason=$(Format-EditUnread $unread) header_pr=$n"); $counts.unknown++
    } elseif ($hit) {
        #   was (r6..r2 pkg-r2): if ((& $isCovered $askT) -or $busUnread.ContainsKey($n)) { continue }
        # r2 fix 1 (adversary pass e7c12180 A7, introduced major): a thread ask that is PROVEN answered (an owner ACK newer than every thread ask's latest time) and newer than the bus row's
        # earliest ask is printed even when the bus row is UNKNOWN for an unread history (the PR stays blind through that UNKNOWN row; the proven thread row is counted in files= and answered=).
        if (& $isCovered $askT) { continue }
        $out.Add("ANSWERED pr=$n by=$($hit.id) $(Fmt $hit.created) author=$($hit.author) kind=$kind ask_src=thread"); $counts.answered++
    } else {
        # COS-READERS-ALL-ADVISORS-1: only a bus row that itself says the PR is open (or blind) stands for this one; an ANSWERED bus row does not hide an open thread ask
        if ((& $isCovered $askLow) -and ($busOpen.ContainsKey($n) -or $busUnread.ContainsKey($n))) { continue }
        $out.Add("UNANSWERED pr=$n head=unknown ask_utc=$(Fmt $askLow) deadline=$(Get-AskDeadline $askLow) ask_comment=$($ask.id) ask_src=thread");$counts.unanswered++
    }
    $threadRows++
}

# ---------------------------------------------------------------- the list pass (COS-READERS-ALL-ADVISORS-1 r2; only when the open-ask list is on)
# Every ask with an id that is open on a thread read in this run goes into the list; every listed ask is read again until its answer is proven. Then the recovery pass reads merged PRs older than
# the window, oldest first, -RecoveryPerRun per run, from the list's marker on. Reads, in this order: the listed PRs, the reviews of open PRs with no bus record, the recovery pass, the reviews of
# recently merged PRs with no bus record, the threads of recently merged PRs with one. The run's budget stops them; what was not read is printed, never passed over.
#   OPEN_ASK pr=<n> kind=<comment|review> id=<id> ask_utc=<utc> url=<url>      every open ask that has an id (a PR's row names only the newest)
#   COS_BUS_ASK pr=<n> file=<bus file> commit=<bus commit> state=<open|answered>     an ask of a bus record has no id: it is named by its file and commit
#   COS_SCAN_NOT_COVERED pr=<n> surface=<review|thread> why=<reason>
#   COS_RECOVERY pr=<n> complete=<yes|no> left=<k> read=<r>       pr = the last PR read (yes) or the next one (no); "no" also adds UNKNOWN pr=<n> reason=recovery-incomplete left=<k> header_pr=<n>
# An open ask of a PR with no UNANSWERED row gets one in the thread row's form. Every new line names a PR, so the merge gate's digest of another PR does not move.
$listTail = ''
if ($script:askListOn) {
    Send-NewRows
    $runStart = $now.UtcDateTime.ToString("yyyy-MM-dd'T'HH:mm:ss.fffffff'Z'", $inv)
    if (-not $PSBoundParameters.ContainsKey('RecoveryPerRun') -and $PSBoundParameters.ContainsKey('BudgetSec')) { $RecoveryPerRun = 0 }   # as BusSharePct: a caller with its own budget wants its answer, not the backlog
    $haveList = [bool](Get-Command Save-AskList -ErrorAction SilentlyContinue)
    $askList = if ($haveList) { Read-AskList $script:askListPath $Repo } else { @{ state = 'unreadable'; gen = ''; markAt = ''; markPr = 0; asks = @{} } }
    $listTrust = (@('new', 'loaded') -ccontains $askList.state)
    if (-not $listTrust) { $out.Add("UNKNOWN pr=- reason=ask-list-$($askList.state)$(if (-not $haveList) { ' why=CosAskList.ps1-missing' })"); $counts.unknown++ }
    $listedOf = @{}; foreach ($a in @($askList.asks.Values)) { $lp = [int]$a.pr; if (-not $listedOf.ContainsKey($lp)) { $listedOf[$lp] = @() }; $listedOf[$lp] += $a }
    $openAsks = [Collections.Generic.List[object]]::new(); $closedAsks = [Collections.Generic.List[object]]::new(); $judged = @{}; $reviewReads = 0
    $openSet = @{}; foreach ($x in @($openNums)) { if ($null -ne $x) { $openSet[[int]$x] = $true } }
    $addUnknown = { param([int]$P, [string]$Why) $out.Add("UNKNOWN pr=$P reason=$(($Why -replace '[^\x20-\x7E]', '?')) header_pr=$P"); $counts.unknown++; $script:listRows++ }
    $notCovered = { param([int]$P, [string]$Surface, [string]$Why) $out.Add("COS_SCAN_NOT_COVERED pr=$P surface=$Surface why=$(($Why.Trim() -replace '[^\x21-\x7E]+', '_') -replace '=', ':')") }
    $script:listRows = 0
    # Reads what is still missing of PR $P and judges its asks. '' = done; 'stop' = the budget is spent; else the reason. $Must: a review that cannot be read fails the PR (listed, recovery).
    $judge = {
        param([int]$P, [bool]$Must)
        if ($judged.ContainsKey($P)) { return $(if ($Must -and $judged[$P] -ceq 'no-reviews') { 'reviews-not-read' } else { '' }) }
        # Judging a thread that was read costs no call but some seconds: it may go on for a tenth of the budget (at most 20 s) past its end, so the list is written before the hub stops the process.
        if ((Get-BudgetLeftSec) -lt -([Math]::Min(20.0, [double]$BudgetSec * 0.1))) { return 'stop' }
        $cs = $null; $rv = $null; $st = ''
        if ($commentCache.ContainsKey($P) -and $null -ne $commentCache[$P]) { $cs = $commentCache[$P] } elseif ($threadGot.ContainsKey($P)) { $cs = $threadGot[$P] }
        if ($reviewCache.ContainsKey($P)) { $rv = $reviewCache[$P]; if ($null -eq $rv) { $rv = @() } }
        $why = ''
        if ($null -eq $cs -or $null -eq $rv) {
            $t = if ($script:partial) { @{ ok = $false; stop = $true; why = 'budget'; comments = $null; reviews = $null; state = '' } } else { Read-ThreadsAhead $P $listOrder; Read-ListThread $P ($null -eq $cs) ($null -eq $rv) }
            if ($null -eq $cs) { $cs = $t.comments }; if ($null -eq $rv) { $rv = $t.reviews }; $st = [string]$t.state
            if (-not $t.ok) { $why = $(if ($t.stop) { 'stop' } else { [string]$t.why }) }
            if ($null -eq $cs -or ($why -and $Must)) { return $why }
        }
        if ($stateRead.ContainsKey($P)) { $st = $stateRead[$P] } elseif ($openSet.ContainsKey($P)) { $st = 'OPEN' } elseif (-not $st -or $FixtureDir) { $st = 'MERGED' }
        $s = Get-ThreadAskStates $cs $rv $st $P $(if ($listedOf.ContainsKey($P)) { $listedOf[$P] } else { @() })
        foreach ($a in $s.open) { $openAsks.Add($a); $out.Add("OPEN_ASK pr=$P kind=$($a.kind) id=$($a.id) ask_utc=$($a.utc) url=$($a.url)") }
        foreach ($a in $s.closed) { $closedAsks.Add($a) }
        $hung = @($s.unknown | Where-Object { $_.err -cne 'reminder' })
        foreach ($a in $hung) { $openAsks.Add($a) }
        if ($hung.Count -gt 0 -and @($out | Where-Object { $_ -match "^UNKNOWN pr=$P " }).Count -eq 0) { & $addUnknown $P (Format-EditUnread @($hung | ForEach-Object { @{ id = $_.id; err = $_.err } })) }
        if ($s.open.Count -gt 0 -and @($out | Where-Object { $_ -match "^UNANSWERED pr=$P " }).Count -eq 0) {
            $a = $s.open[-1]
            $out.Add("UNANSWERED pr=$P head=unknown ask_utc=$($a.utc) deadline=$(Get-AskDeadline $a.at) ask_comment=$($a.id) ask_src=$(if ($a.kind -ceq 'review') { 'review' } else { 'thread' })"); $counts.unanswered++; $script:listRows++
        }
        if (@($s.unread).Count -gt 0) { & $addUnknown $P "listed-ask-unread ids=$(@($s.unread | ForEach-Object { $_.id }) -join ',')" }
        $judged[$P] = $(if ($null -eq $rv) { 'no-reviews' } else { 'yes' })
        return $why
    }
    # 1. the listed PRs ($listOrder: the PRs of the step that need a call, for Read-ThreadsAhead)
    $listOrder = @($listedOf.Keys | Sort-Object | Where-Object { -not ($commentCache.ContainsKey($_) -and $null -ne $commentCache[$_] -and $reviewCache.ContainsKey($_)) })
    foreach ($p in @($listedOf.Keys | Sort-Object)) {
        Send-NewRows
        $w = & $judge $p $true; if ($w -ceq 'stop') { $w = 'budget' }
        if ($w) { & $addUnknown $p "listed-ask-unread ids=$(@($listedOf[$p] | ForEach-Object { $_.id }) -join ',') why=$(($w.Trim() -replace '[^\x21-\x7E]+', '_') -replace '=', ':')" }
    }
    # 2. bus PRs that were read (no call), then the reviews of open PRs with no bus record
    foreach ($p in @($commentCache.Keys | Sort-Object)) { if ($null -ne $commentCache[$p] -and (& $judge $p $false) -ceq 'stop' -and -not $judged.ContainsKey([int]$p)) { & $notCovered $p 'thread' 'budget' } }
    $revStop = $false
    $readReviews = {
        param($Prs)
        $listOrder = @($Prs | Where-Object { -not $judged.ContainsKey([int]$_) })
        foreach ($p in @($Prs)) {
            if ($judged.ContainsKey([int]$p)) { continue }
            Send-NewRows
            $w = ''
            if ($revStop) { $w = 'budget' } elseif ($reviewReads -ge $ReviewReadMax -and -not ($null -ne $script:gqlAhead -and $script:gqlAhead.ContainsKey("revboth $p"))) { $w = 'review-read-limit' }
            else { if ($null -eq $script:gqlAhead -or -not $script:gqlAhead.ContainsKey("revboth $p")) { $reviewReads++ }; $w = & $judge ([int]$p) $false; if ($w -ceq 'stop') { $revStop = $true; $w = 'budget' } }
            if (-not $judged.ContainsKey([int]$p) -and $threadGot.ContainsKey([int]$p)) { $reviewCache[[int]$p] = @(); $late = & $judge ([int]$p) $false; $reviewCache.Remove([int]$p); if ($late -cne 'stop') { $judged[[int]$p] = 'no-reviews' } }   # its comments are judged without the reviews
            if ($w) { & $notCovered ([int]$p) $(if ($judged.ContainsKey([int]$p)) { 'review' } else { 'thread' }) $w }
        }
    }
    . $readReviews @($threadGot.Keys | Where-Object { $openSet.ContainsKey([int]$_) } | Sort-Object -Descending)
    # 3. the recovery pass
    $markAt = [string]$askList.markAt; $markPr = [int]$askList.markPr; $recRead = 0; $recWhy = ''
    $older = @($mergedWhen.Keys | Where-Object { $mergedWhen[$_] -lt $mergedSince } | ForEach-Object { [pscustomobject]@{ pr = [int]$_; at = (Fmt $mergedWhen[$_]) } } | Where-Object { $c = [string]::CompareOrdinal($_.at, $markAt); $c -gt 0 -or ($c -eq 0 -and $_.pr -gt $markPr) } | Sort-Object -Property @{ Expression = { $_.at } }, @{ Expression = { $_.pr } })
    $ri = 0; $listOrder = @($older | Select-Object -First $RecoveryPerRun | ForEach-Object { $_.pr } | Where-Object { -not $judged.ContainsKey($_) })
    while ($listTrust -and $ri -lt $older.Count -and $recRead -lt $RecoveryPerRun) {
        Send-NewRows
        $w = & $judge $older[$ri].pr $true
        if ($w) { $recWhy = $(if ($w -ceq 'stop') { 'budget' } else { ($w.Trim() -replace '[^\x21-\x7E]+', '_') -replace '=', ':' }); break }
        $markAt = $older[$ri].at; $markPr = $older[$ri].pr; $ri++; $recRead++
    }
    $recLeft = $older.Count - $ri
    if ($recLeft -gt 0) {
        $np = $older[$ri].pr
        $out.Add("COS_RECOVERY pr=$np complete=no left=$recLeft read=$recRead$(if ($recWhy) { " why=$recWhy" })")
        & $addUnknown $np "recovery-incomplete left=$recLeft"
    } elseif ($null -ne $stateMap -or $FixtureDir) { $out.Add("COS_RECOVERY pr=$markPr complete=yes left=0 read=$recRead") }
    # 4. recently merged PRs: the reviews of those with no bus record, then the threads of those with one (the bus pass does not read them)
    . $readReviews @($threadGot.Keys | Where-Object { -not $openSet.ContainsKey([int]$_) } | Sort-Object -Descending)
    . $readReviews @($mergedWhen.Keys | Where-Object { $mergedWhen[$_] -ge $mergedSince -and $busRecPrs.ContainsKey([int]$_) } | Sort-Object -Descending)
    # 5. the asks of the bus records
    foreach ($l in @($out)) {
        $bm = [regex]::Match($l, '^(UNANSWERED|ANSWERED) pr=(\d+) .*ask_src=(?:header|section|bus-commit|bus-commit-latest|needs-read)$')
        if (-not $bm.Success) { continue }
        $bf = [regex]::Match($l, ' (?:source|ref)=(\S+)'); $bn = if ($bf.Success) { $bf.Groups[1].Value } else { "pr-$($bm.Groups[2].Value).md" }
        if ($bn -notmatch '/' -and -not $FixtureDir) { $bn = "$FeedbackPath/$bn" }
        $out.Add("COS_BUS_ASK pr=$($bm.Groups[2].Value) file=$bn commit=$busCommit state=$(if ($bm.Groups[1].Value -ceq 'ANSWERED') { 'answered' } else { 'open' })")
    }
    # 6. the list is written before the footer, so a list that could not be written is in the footer's count
    $saveWhy = 'CosAskList.ps1-missing'
    if ($haveList) {
        $sv = Save-AskList $script:askListPath $Repo $askList $openAsks $closedAsks $runStart $markAt $markPr (Get-AskListWaitMs ([Math]::Max(0.0, (Get-BudgetLeftSec)) + $script:budgetReserveSec / 2))
        $saveWhy = if ($sv.ok) { '' } else { [string]$sv.why }
    }
    if ($saveWhy) { $out.Add("UNKNOWN pr=- reason=ask-list-unsaved why=$saveWhy"); $counts.unknown++ }
    $threadRows += $script:listRows
    $listTail = ";ask_list=$($askList.state),read:$($askList.asks.Count),open:$($openAsks.Count),kept:$(if (-not $saveWhy) { $sv.list.asks.Count } else { 'unsaved' });recovery=read:$recRead,left:$recLeft"
}

# ---------------------------------------------------------------- emit
#   was: $scan = "SCAN bus_ref=$refLabel bus_commit=$busCommit committed=$busCommitted at=$(Fmt $now) files=$($files.Count)"
# COS-SCAN-REST-BUDGET-1: the budget and the scan's own API cost ride INSIDE the at= token (no spaces), because Get-MergeGateScanDigest strips exactly `\sat=\S+` and these numbers change every run. Live runs only.
$script:phaseMs['thread'] = [long]$script:runClock.ElapsedMilliseconds
# COS-SCAN-REST-BUDGET-1 r2: a partial run. read = the bus records that got their row plus the open PRs WITHOUT a bus record the thread pass examined; of = every bus record ls-tree
# listed (or the fixture's files) plus every open PR without a bus record (each PR counted once). The scan-level UNKNOWN pr=- row makes the run blind for every PR (exit 20, never 0 and never 10), as the merge gate reads a pr=- row; the
# typed COS_SCAN_PARTIAL line is printed once, after the rows and before the SCAN header / footer.
$partialLine = ''
#   was (r0): if ($script:partial) { $perPrRows = ...; $busDone = $perPrRows - $threadRows; $pRead = $busDone + [int]$script:threadSeen; ...; pr=- row; COS_SCAN_PARTIAL }
# COS-SCAN-BUS-PHASE-BUDGET-1 r1: a bus record the bus share left unread has an UNKNOWN row of its own (reason=bus-share-exhausted) but was NOT read: such a run is typed partial
# (COS_SCAN_PARTIAL) even when the whole budget did not run out, read= keeps its r0 meaning (per-PR rows printed, that row included) and the SCAN header counts the unread records as
# ;bus_unread=<k>; the scan-level pr=- row stays the whole budget's (the per-PR UNKNOWN rows already make those PRs blind, exit 20).
$busShareRows = @($out | Where-Object { $_ -match '^UNKNOWN pr=\d+ reason=bus-share-exhausted ' }).Count
if ($script:partial -or $busShareRows -gt 0) {
    $perPrRows = @($out | Where-Object { $_ -match '^(UNANSWERED|ANSWERED|NOASK|UNKNOWN|SKIP) pr=\d+' }).Count
    $busDone = $perPrRows - $threadRows   # read= keeps its r0 meaning (the per-PR rows printed; Test-CosScanBudget a4 / a5 pin it): a bus-share-exhausted row is a row; the unread records are counted in the header's ;bus_unread=<k>
    #   was (r1 / r2): $pRead = $busDone + [int]$script:threadSeen   (read= counted a record the share left unread: read=251 of=251 bus_unread=193, key opus r2 note)
    $pRead = $busDone - $busShareRows + [int]$script:threadSeen   # r3 (H7): a record the share left unread is in bus_unread= only (0 on every r0-shaped partial, so its line is unchanged)
    $pOf = [Math]::Max([int]$files.Count, [int]$script:busPaths) + [int]$script:threadTotal
    if ($script:partial) { $out.Add("UNKNOWN pr=- reason=scan-budget-exhausted read=$pRead of=$pOf budget_s=$BudgetSec"); $counts.unknown++ }
    #   was (r1): $partialLine = "COS_SCAN_PARTIAL read=$pRead of=$pOf budget_s=$BudgetSec"
    # r2 (H2, key fable r1 H2): the unread records are a field of the typed line itself (only when > 0, so every other partial line keeps its r0 text, pinned by Test-CosScanBudget a4 / d3)
    $partialLine = "COS_SCAN_PARTIAL read=$pRead of=$pOf budget_s=$BudgetSec$(if ($busShareRows -gt 0) { " bus_unread=$busShareRows" })"
}
$budgetTail = ''
if ($script:budget.attempted) {
    $b = $script:budget
    $budgetTail = if ($b.read) { ";rest_core=$($b.restRem)/$($b.restLim);graphql=$($b.gqlRem)/$($b.gqlLim);floor=$($b.floor)" } else { ";rest_core=unknown;graphql=unknown;floor=$($b.floor)" }
    $gqlCalls = 0; foreach ($k in @('list', 'comments', 'reviews', 'threads', 'pages', 'edits')) { $gqlCalls += [int]$script:apiCalls[$k] }   # edits: COS-SCAN-ASK-EDIT-HISTORY-1
    $kinds = (@('list', 'comments', 'reviews', 'threads', 'pages') | ForEach-Object { "${_}:$([int]$script:apiCalls[$_])" }) -join ','
    if ([int]$script:apiCalls['batch'] -gt 0) { $kinds += ",batch:$([int]$script:apiCalls['batch'])"; $gqlCalls += [int]$script:apiCalls['batch'] }   # COS-READERS-ALL-ADVISORS-1 r2: calls that read up to 10 PRs
    if ([int]$script:apiCalls['edits'] -gt 0) { $kinds += ",edits:$([int]$script:apiCalls['edits'])" }   # COS-SCAN-ASK-EDIT-HISTORY-1: only when the scan read an edit history (old header shape otherwise)
    if ($script:editSkipped -gt 0) { $kinds += ",edits_skipped:$($script:editSkipped)" }   # COS-SCAN-ASK-EDIT-HISTORY-1 r2: comments the cap or the breaker left dated by their edit (only when > 0)
    #   was: $budgetTail += ";calls_rest_core=0;calls_graphql=$gqlCalls;calls_by_kind=$kinds;calls_rate_limit=$([int]$script:apiCalls['rate_limit'])"
    # COS-SCAN-REST-BUDGET-1 r2: calls_rest_core = the REST core requests of the cache-key listing (0 with the cache off, so every cache-off header keeps its old text); with the cache on,
    # its counters and the phase clock ride in the same at= token (merge-gate-tip-legs strips exactly \sat=\S+, so they never move the scan digest).
    #   was (r2): $budgetTail += ";calls_rest_core=$([int]$script:restCoreCalls);calls_graphql=$gqlCalls;calls_by_kind=$kinds;calls_rate_limit=$([int]$script:apiCalls['rate_limit'])"
    # r3: the REST comment cross-checks (Test-LiveReadTrust) are REST core requests too: counted in calls_rest_core, and calls_by_kind gains `,rest_check:<n>` only when n > 0 (a run that made
    # none keeps its header byte for byte).
    if ($script:restCheckCalls -gt 0) { $kinds += ",rest_check:$($script:restCheckCalls)" }
    $budgetTail += ";calls_rest_core=$([int]$script:restCoreCalls + [int]$script:restCheckReq);calls_graphql=$gqlCalls;calls_by_kind=$kinds;calls_rate_limit=$([int]$script:apiCalls['rate_limit'])"
    if ($script:cacheOn) {
        #   was (r2): $budgetTail += ";cache=...,empty_not_stored:$($script:cacheEmptySkipped)"   (r3 appends ,cite_dropped:<n> only when > 0)
        #   was (r3): $budgetTail += ";cache=...,empty_not_stored:$($script:cacheEmptySkipped)$(if ($script:cacheCiteDropped -gt 0) { ",cite_dropped:$($script:cacheCiteDropped)" })"
        # COS-SCAN-CACHE-HIT-TRUST-1 appends ,unverified_dropped:<n> only when > 0 (a run that dropped none keeps the r3 text byte for byte).
        #   was (r1): $budgetTail += ";cache=...$(if ($script:cacheUnverifiedDropped -gt 0) { ",unverified_dropped:$($script:cacheUnverifiedDropped)" })"
        # COS-SCAN-CACHE-HIT-TRUST-1 r2 appends ,identity_dropped:<n> (scanned PRs whose entry had no, a bad or a mismatched pr / head) only when > 0 (none dropped: the r1 text byte for byte).
        #   was (r2): $budgetTail += ";cache=...$(if ($script:cacheIdDropped.Count -gt 0) { ",identity_dropped:$($script:cacheIdDropped.Count)" })"
        # COS-SCAN-CACHE-HIT-TRUST-1 r3 appends ,list_conflict:<n> (scanned PRs whose listing rows disagree on updated_at or head) only when > 0 (none: the r2 text byte for byte).
        $budgetTail += ";cache=$($script:cacheLoad),list:$($script:cacheList),hit:$($script:cacheHits),miss:$($script:cacheMisses),stored:$($script:cacheStored),empty_not_stored:$($script:cacheEmptySkipped)$(if ($script:cacheCiteDropped -gt 0) { ",cite_dropped:$($script:cacheCiteDropped)" })$(if ($script:cacheUnverifiedDropped -gt 0) { ",unverified_dropped:$($script:cacheUnverifiedDropped)" })$(if ($script:cacheIdDropped.Count -gt 0) { ",identity_dropped:$($script:cacheIdDropped.Count)" })$(if ($script:cacheListConflict.Count -gt 0) { ",list_conflict:$($script:cacheListConflict.Count)" })$(if ($script:cacheUnsettled.Count -gt 0) { ",unsettled:$($script:cacheUnsettled.Count)" })"
        #   was (r3): the line above without its last $(...): COS-SCAN-CACHE-HIT-TRUST-1 r4 appends ,unsettled:<n> (scanned PRs whose read began less than cacheSettleSec after its listed
        #   updated_at, so it was not stored, or whose entry on disk was refused for that reason) only when > 0 (none: the r3 text byte for byte).
        #   was (r0): $budgetTail += ";phase_ms=" + (...) + ";budget_s=$BudgetSec"
        $budgetTail += ";phase_ms=" + ((@($script:phaseMs.Keys) | ForEach-Object { "${_}:$($script:phaseMs[$_])" }) -join ',') + ";budget_s=$BudgetSec;bus_share_pct=$BusSharePct"   # COS-SCAN-BUS-PHASE-BUDGET-1 r1
    }
    # COS-SCAN-BUS-PHASE-BUDGET-1 r1: the bus read cache, typed (only when it is on, or when it was asked for and the rev-parse gave no full sha: no-commit).
    if ($busShareRows -gt 0) { $budgetTail += ";bus_unread=$busShareRows" }   # COS-SCAN-BUS-PHASE-BUDGET-1 r1: records the bus share left unread (only when > 0)
    if ($script:busCacheOn -or $script:busCacheState -ceq 'no-commit') { $budgetTail +=";bus_cache=$($script:busCacheState),hit:$($script:busCacheHits),miss:$($script:busCacheMisses),stored:$($script:busCacheStored)$(if ($script:busCacheSaveErr) { ',save:failed' })$(if ($script:busCacheOidMismatch -gt 0) { ",oid_mismatch:$($script:busCacheOidMismatch)" })$(if ($script:busCacheNotStored -gt 0) { ",not_stored:$($script:busCacheNotStored)" })$(if ($script:busCacheTmpCleaned -gt 0) { ",tmp_cleaned:$($script:busCacheTmpCleaned)" })" }   # r2: B3 / B3 / H4 counters
}
$nrTail = if ($counts.needs_read -gt 0) { " needs_read=$($counts.needs_read)" } else { '' }   # COS-SCAN-NO-HEADER-ADVISORY-PARSE-1 r2: only when > 0, so a scan with nothing to read keeps its header byte for byte
$budgetTail += $listTail   # COS-READERS-ALL-ADVISORS-1 r2: inside the at= token too
$scan = "SCAN bus_ref=$refLabel bus_commit=$busCommit committed=$busCommitted at=$(Fmt $now)$budgetTail$nrTail files=$($files.Count + $threadRows)"   # COS-SCAN-THREAD-ONLY-ASK-PR-ENUM-1: files= is the per-PR row count (merge-gate-tip-legs.ps1 checks it); thread rows name pr=<n>
if ($script:partial) { $scan = $scan -creplace ' files=\d+\z', " files=$perPrRows" }   # COS-SCAN-REST-BUDGET-1 r2: files= = the per-PR rows this partial run printed (the merge gate checks it)
$final = "COS_OPEN_ASKS unanswered=$($counts.unanswered) answered=$($counts.answered) skipped=$($counts.skipped) unknown=$($counts.unknown)"
$exit = if ($counts.unknown -gt 0) { 20 } elseif ($counts.unanswered -gt 0) { 10 } else { 0 }
#   was: $all = @($scan) + @($out) + @($final)
#   was: $all | ForEach-Object { Write-Output $_ }
$all = @($scan) + @($out) + @(if ($partialLine) { $partialLine }) + @($final)
if ($script:streamRows) {
    # COS-SCAN-REST-BUDGET-1 r2: the rows were streamed; what is left of them, then the partial line, the SCAN header and the footer
    Send-NewRows
    if ($partialLine) { Write-Output $partialLine }
    Write-Output $scan
    Write-Output $final
} else { $all | ForEach-Object { Write-Output $_ } }
Save-ScanCache   # COS-SCAN-REST-BUDGET-1 r2: after the output (a no-op with the cache off or nothing new)

if ($OutFile) {
    try {
        $dir = Split-Path -Parent $OutFile
        if ($dir -and -not (Test-Path -LiteralPath $dir)) { New-Item -ItemType Directory -Path $dir -Force | Out-Null }
        $md = [Collections.Generic.List[string]]::new()
        $md.Add('# CoS open asks (cos-open-ask-scan.ps1)')
        $md.Add('')
        $md.Add("generated_utc: $(Fmt $now)")
        $md.Add('stale_after: 30 minutes from generated_utc; an older file is UNKNOWN, not "unchanged"')
        $md.Add("bus_ref: $refLabel (commit $busCommit, committed $busCommitted)")
        $md.Add("repo: $Repo")
        $md.Add("exit: $exit (0 none unanswered, 10 at least one UNANSWERED, 20 UNKNOWN: scan blind)")
        $md.Add('')
        $md.Add('```text')
        foreach ($l in $all) { $md.Add($l) }
        $md.Add('```')
        # LF endings: line-anchored matches ('^key: v$') by the hub and by the tests must work on this view.
        [IO.File]::WriteAllText($OutFile, (($md -join "`n") + "`n"), [Text.UTF8Encoding]::new($false))
    } catch { Write-Output "UNKNOWN pr=- reason=outfile-write-failed $($_.Exception.Message)"; if ($exit -eq 0) { $exit = 20 } }
}
exit $exit
