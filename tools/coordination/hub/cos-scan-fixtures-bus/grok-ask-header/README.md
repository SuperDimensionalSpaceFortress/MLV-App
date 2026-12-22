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
| 9121 | comment | adversary 3db707c6:A1: lone CRs: the heading sits inside a `~~~` fence | NOASK |
| 9122 | comment | adversary 3db707c6:A1: lone CRs: a real heading after a paragraph line | UNANSWERED ask_src=comment |
| 9123 | comment | adversary 3db707c6:A2: `ask&#45;response` renders as a compound word | NOASK |
| 9124 | comment | adversary 3db707c6:A2: `## Grok **CoS** ask` renders as "Grok CoS ask" | UNANSWERED ask_src=comment |
| 9125 | bus | adversary 3db707c6:A4: a stamp only in a link destination never dates the ask | ANSWERED ask_src=header |
| 9126 | bus | adversary 3db707c6:A5: a stamp with no representable +24 h deadline is no ask time | UNANSWERED ask_src=header |
| 9127 | comment | adversary 3db707c6:A5: an ask time with no representable +24 h prints `deadline=UNKNOWN` | UNANSWERED deadline=UNKNOWN |
| 9128 | comment | adversary 414aa1cd:A1: `Gr&#111;k` renders as "Grok" | UNANSWERED ask_src=comment |
| 9129 | comment | adversary 414aa1cd:A1: `**Gr**ok` renders as "Grok" | UNANSWERED ask_src=comment |
| 9130 | bus | adversary 414aa1cd:A1: the entity spelling is an explicit ask on a MERGED PR | UNANSWERED state=MERGED |
| 9131 | bus | adversary 414aa1cd:A2 input: the heading is a reference link defined under a later heading | UNANSWERED ask_src=section |
| 9132 | bus | A2 class: only one word is the reference link | UNANSWERED ask_src=section |
| 9133 | bus | A2 class: the whole document renders a compound word, so the stamp dates nothing | ANSWERED ask_src=header |
| 9134 | bus | A2 class: the reference-link ask is a sub-heading of the stamped section | UNANSWERED ask_src=section |
| 9135 | bus | rendered text: a `[` that opens no link stays a `[`, so the stamp keeps its left edge | UNANSWERED ask_src=section |
| 9136 | comment | adversary 0799ec51:A1: a literal `[` comes before the words | NOASK |
| 9137 | comment | adversary 0799ec51:A1: a non-breaking hyphen makes a compound word | NOASK |
| 9138 | bus | adversary 0799ec51:A3: `10:00Zebra` is no UTC stamp | ANSWERED ask_src=header |
| 9139 | comment | adversary 0799ec51:A5: `<br-widget>` is no line break | NOASK |
| 9140 | comment | adversary 465a382d:A1: the words are only an image's alt text | NOASK |
| 9141 | bus | adversary 465a382d:A1: the stamp is only in an image's alt text | ANSWERED ask_src=header |
| 9142 | comment | adversary 465a382d:A2: a letter beyond U+FFFF makes a longer word | NOASK |
| 9143 | bus | adversary 465a382d:A2: the same letter after the time: no UTC stamp | ANSWERED ask_src=header |
| 9144 | bus | adversary 465a382d:A3: an unusable first stamp does not hide the second | UNANSWERED ask_src=section |
| 9145 | bus | adversary b83666c0:A2: a spacing mark (U+093E) after the time: no UTC stamp | ANSWERED ask_src=header |
| 9146 | bus | adversary b83666c0:A2: an enclosing mark (U+20DD) after the time: no UTC stamp | ANSWERED ask_src=header |
| 9147 | comment | adversary b83666c0:A1: a lowercase `ack:` first line is no reply, so the heading below it is an ask | UNANSWERED ask_src=comment |
| 9148 | bus | adversary 56a75683:A2: U+06DD is a format character that shows, so it separates the stamp from the letter before it | UNANSWERED ask_src=section |

Headings are read by one CommonMark parse per document (Markdig, shipped with PowerShell 7), inside `HasAskText` (which
`Post-CosReply.ps1` loads alone): only a top-level ATX `##` / `###` heading whose rendered text is "Grok CoS ask(s)"
counts, and the same headings (`HasAskText -HeadingsOnly`) delimit and date the stamped sections. The whole file is
parsed, never a section on its own: a link reference used in a heading may be defined anywhere in the file. A document the parser refuses (nested deeper than 128) has no known
headings, so its PR reads `UNKNOWN reason=markdown-unparsable` (test k38; not in this folder, where every row is readable).
A refused bus file reads so even when it holds no `#`; a refused owner comment or review with no `#` holds no heading and reads as no ask.

Known limit (not pinned here): this scanner closes asks by time, not by item id, so a reply posted AFTER two asks
that cites only the first reads as ANSWERED for both. R17.1 wants the second to stay OPEN; that needs per-id closing.
