# Grok CoS ask header fixtures (COS-SCAN-GROK-ASK-HEADER-R17-FIXTURES-1)

SYNTHETIC records, not bus copies. Run `cos-open-ask-scan.ps1 -FixtureDir <this folder>`; its rows must equal
`expected.txt`, in order (`tests/coordination/test_hub_cos_open_ask_scan.py`, class `TestGrokAskHeader`).
The scanner is a detector: a Grok header ask is one more UNANSWERED / ANSWERED row, never a gate (bus f493e27d, R18).

| PR | Surface | Case | Expected |
|---|---|---|---|
| 9101 | bus | (a) the only ask is a `## Grok CoS ask` heading (green verdict, no ACK wording) | UNANSWERED ask_src=header |
| 9102 | bus | (b) the `### Grok CoS ask` form | UNANSWERED ask_src=header |
| 9103 | bus | (c) heading AND `**ACK REQUIRED:**` | ONE UNANSWERED row |
| 9104 | bus | (d) heading only inside ``` / ~~~~ fences, a `>` quote and indented code | NOASK |
| 9105 | bus | (e) heading ask, later owner `ACK:` reply | ANSWERED |
| 9106 | bus | (a) heading ask on a MERGED PR (the heading is an explicit request) | UNANSWERED state=MERGED |
| 9107 | comment | heading-only owner comment, green bus record | UNANSWERED ask_src=comment |
| 9108 | comment | R17.1: a review that closes one ask (G8) and raises another (G9) | UNANSWERED at the new review |
| 9109 | comment | R17.1: a legacy ask answered by an `ACK:` that names no item id | ANSWERED |
| 9110 | comment | R17.1: two asks, the reply (between them) cites only the first | UNANSWERED at the second ask |
| 9111 | comment | (d) a non-ACK owner comment that only quotes the heading | NOASK |
| 9112 | bus | (d) a STAMPED heading inside a fence never re-dates the ask | ANSWERED ask_src=header |
| 9113 | comment | (c) heading AND `ACK REQUIRED` in one comment | ONE UNANSWERED row |
| 9114 | bus | adversary A1: a fenced stamped heading never borrows the visible `###` ask below the fence | ANSWERED ask_src=header |
| 9115 | bus | adversary A1: a fenced `## Example` does not end the stamped `## Review` section | UNANSWERED ask_src=section |
| 9116 | bus | adversary A2: a heading in a fence inside a list item is code | NOASK |
| 9117 | bus | adversary A2: the list item and its fence end at the unindented heading | UNANSWERED ask_src=header |
| 9118 | bus | adversary A3: a heading indented three spaces carries its stamp | UNANSWERED ask_src=section |
| 9119 | bus | adversary A3: an indented Grok heading ends the stamped Notes section | ANSWERED ask_src=header |
| 9120 | comment | adversary A4: `## Grok CoS ask-response templates` is no ask | NOASK |

Headings are read by ONE CommonMark parse (Markdig, shipped with PowerShell 7): only a top-level ATX `##` / `###`
heading counts, and the same headings delimit the stamped sections.

Known limit (not pinned here): this scanner closes asks by time, not by item id, so a reply posted AFTER two asks
that cites only the first reads as ANSWERED for both. R17.1 wants the second to stay OPEN; that needs per-id closing.
