# Champion review: what was adopted and what was rejected

Three champions reviewed draft 1 against the same brief (`review-brief.md`). Their reviews are
saved verbatim: `fable.md` (Claude subagent, model alias `fable`), `sol.md` (codex lane through
`tools/coordination/Invoke-Lane.ps1 -Lane sol`, resolved to `gpt-6.1-sol`) and `astra.md` (the same
script with `-Lane astra`, resolved to `gpt-6-astra`). Both codex lanes ran read-only and exited 0.

Every accuracy flag was checked against `master` (c72a247) before it was acted on.

## Adopted

| # | Change | Raised by | Where |
|---|---|---|---|
| 1 | Replaced the soft, full-bleed pool frame on the cover with the sharp app-window capture on a dark, blurred backdrop. | Fable, Sol, Astra | p1 |
| 2 | Stated availability plainly: official releases have the core workflow, and features tagged "This fork" need the fork built from source. Added to the contents page, quick-start step 1 and the back page. | Fable, Sol, Astra | p3, p13, p16 |
| 3 | Pitch now comes before contents and stats (pages 2 and 3 swapped). The tag legend moved into the availability box. | Fable | p2, p3 |
| 4 | Defined "receipt" at first use: "MLV App's name for a saved set of grading and correction settings". | Fable, Sol, Astra | p2 |
| 5 | Audio is qualified everywhere: sound plays in Drop Frame Mode (`docs/01-user-guide.md` section 8). | Sol, Astra | p2, p5, p7, p13, p14 |
| 6 | Dropped "every slider works on the raw data / before debayer". It now says each frame is developed from the original raw with your settings, and the original is never changed. | Sol, Astra | p8, p14 |
| 7 | `--skip-errors` is now "skip corrupt frames instead of aborting", and `--resume` is "skip clips whose CinemaDNG output already has the expected frame count". Both match the help text in `platform/qt/main.cpp`. | Fable, Sol | p4, p6, p11 |
| 8 | GPU page: removed the DLL file names and the "first frame does not debayer twice" claim (warm-output reuse is off by default per `CHANGELOG.md`). "Shipped next to the app" became "when the CUDA libraries are present". The on-switch is named as the *Scoped CUDA playback profiling preset* (`MainWindow.cpp:13928`). The 0.9 to 0.15 s figure is attributed to the changelog. Toolchain versions are off the page. | Fable, Sol, Astra | p12 |
| 9 | Nine stories became six. 4+9 merged into "hand-off and round-trip", and 6+8 into "keep less, lose nothing". Anamorphic became an export bullet. Dual ISO now leads. | Fable (Sol and Astra suggested similar merges) | p5, p6, p10 |
| 10 | Stories are labelled "illustrative scenarios, not customer accounts". | Sol, Astra | p5 |
| 11 | The FCPXML assistant is described as finding source clips, explicitly not rebuilding the timeline. | Sol, Astra | p5, p14, p15 |
| 12 | Story 2 (Dual ISO) rewritten for emotion; the settings jargon moved to the "how" line. | Fable | p5 |
| 13 | Added a "Try it on one clip" box: open, adjust, export. | Sol, Astra | p5 |
| 14 | Batch commands are now single lines; there are no Unix `\` continuations in a Windows example. The guide points at `MLVApp.exe --help` and no longer at the internal spec path. | Astra, Fable | p11 |
| 15 | Back-page and contents links are now real hyperlinks in the PDF. | Sol, Astra | p3, p16 |
| 16 | FAQ: "Is my original footage changed? Never." Exports, including MLV exports, are new files. | Fable, Sol | p15 |
| 17 | New hooks, all shipped: "plays on modest machines" (1/8 resolution, Prioritize Smoothness), "start it and walk away" (export notification), "pull a still for the director" (Export Current Frame), Winlator in the FAQ. | Fable | p2, p10, p15 |
| 18 | The grading section is grouped by purpose (exposure and colour / shaping / finishing) instead of a 23-chip wall. Short definitions added for focus dots, CropRec and fast pass. | Fable, Sol, Astra | p8, p9, p10 |
| 19 | The comparison table is framed as a general convert-first pattern, "not any one product". Absolute competitor claims are softened ("usually", "if at all", "depends on the tools you choose"). | Astra | p14 |
| 20 | Removed the apologetic "older macOS styling" caption on the in-app help image. | Fable | p6 |
| 21 | The quick start opens with "Start with one clip. The times are a guide." | Astra | p13 |

## Rejected or deferred, and why

| # | Suggestion | Raised by | Decision |
|---|---|---|---|
| R1 | Change the session extension `.masxml` to `.marsx` to match the user guide. | Sol | **Rejected.** The code opens and saves `.masxml` (`platform/qt/MainWindow.cpp:3529, 3622, 3666`). The user guide's `.marsx` is the stale text, which is a docs follow-up, not a guide error. |
| R2 | New full-resolution captures: a Dual ISO Off/On split, a five-flavour Look Assist strip, a focus-dot before/after, an anamorphic pair, and a stronger "after" grade. | Fable, Sol, Astra | **Partly adopted.** Every app screenshot was retaken at full resolution on Ultra-Magnus (MLVApp never runs on PC-MINI3). Adopted: the Dual ISO Off/On split (p9) and a stronger grade (p8). **Not captured, and why:** the Look Assist strip, because on the only repository fixtures (both Dual ISO) the colour-cast safety guard restores the baseline, so every flavour renders the same frame and the status bar reads "Look: Baseline (fallback)". The focus-dot and anamorphic pairs, because no repository fixture has focus pixels or an anamorphic squeeze. Owner footage on the venue is not authorised for this use. |
| R3 | Cut the separate persona page. | Astra | **Rejected.** The brief requires a who-it-is-for section; the stories were trimmed instead. |
| R4 | Move the CLI flag table out of the guide. | Sol | **Rejected.** The pipeline-builder persona needs it. It is now 11 accurate rows, with `--help` as the full reference. |
| R5 | Fold the overnight-batch story into the CLI page. | Sol, Astra | **Rejected.** Fable ranked it third-strongest, and it is the fork's clearest differentiator. It was shortened instead. |
| R6 | Replace the page-2 headline with "Your editor won't open your Magic Lantern MLV files?". | Astra | **Rejected** in favour of keeping "Your Canon shoots raw. Now you can see it." (Fable called it the best line). Astra's "without converting to DNG first" phrasing was adopted into the pitch. |
| R7 | Swap in the coastal in-app help image as the hero. | Sol, Astra (implied) | **Rejected.** It is an upstream help asset showing older UI, so it cannot stand in for the current build on the cover. It stays as supporting art on p6. |
| R8 | Split the pitch into three paragraphs (open / grade / deliver). | Sol | **Partly adopted.** Two paragraphs, which keeps it short. |
