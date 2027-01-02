<!-- Reviewer: Astra (codex lane via tools/coordination/Invoke-Lane.ps1 -Lane astra, resolved model gpt-6-astra, read-only, exit 0), product champion. Reviewed draft 1. Saved verbatim from the lane's last message. -->

**1. First impression — cover and pages 2–3**

A Magic Lantern shooter would probably keep reading; a curious Canon owner needs a stronger invitation. “Open the raw. Grade it. Ship it.” is memorable, and page 3 identifies the problem immediately: footage your editor cannot open.

The typography and amber/teal palette feel coherent. The imagery undermines them. The dark, visibly noisy pool frame resembles a processing problem, and its repeated use makes that impression stronger. Page 8’s “after” looks more saturated rather than clearly better. The attractive coastal image on page 6 offers more reason to want this app.

Page 2 sells specifications before results. “Nine debayers” is less compelling than “Watch your footage before converting it.”

**2. Clarity**

- **Page 3:** Shorten the opening paragraph and explain “receipt” immediately: “a saved set of adjustments.” “Press Ctrl+E and you have…” skips choosing settings and waiting for export.
- **Pages 4–6:** Personas followed by nine stories repeat the audience pitch. Move more quickly into three compelling workflows.
- **Pages 8–10:** Gamuts, debayers and codec variants overwhelm the benefits. Keep a beginner route prominent; make specialist choices secondary.
- **Page 11:** Windows-looking commands use Unix-style `\` line continuations. Provide single-line commands and spell out complete option names.
- **Page 12:** DLL names, texture reuse and toolchain versions belong in technical documentation.
- **Page 16:** “Download and unpack” followed by “build from source” creates uncertainty about which product delivers the advertised features. The destinations are plain text in the HTML; make them clickable.

**3. Use cases — strongest to weakest**

1. **Story 2, Dual ISO rescue:** Most distinctive emotional payoff. Lead with it; show an actual correction.
2. **Story 3, one look across forty clips:** Concrete, broadly useful time saving. Keep.
3. **Story 1, rushes reviewed by lunch:** Excellent first-use story. Clarify the audio playback mode.
4. **Story 4, Resolve hand-off:** Strong destination. Explain why someone would choose ProRes versus CinemaDNG.
5. **Story 7, anamorphic:** Specific enthusiast appeal. Add a correctly proportioned visual.
6. **Story 5, overnight batch:** Strong fork differentiator. Move the command to page 11; present the 299 successes as an illustrative scenario.
7. **Story 9, proxy to master:** Useful advanced workflow. Clarify that it finds source clips, rather than recreating the edited timeline.
8. **Story 8, trimming:** Merge with the archive story around keeping useful frames.
9. **Story 6, archiving:** Weakest download motivator. Retain as a short advanced tip; avoid promising every file shrinks.

Cut the separate persona page before cutting the strongest stories.

**4. Missing hooks**

- **“Fix the pink dots without leaving your grade.”** Add a magnified before/after showing focus-pixel correction.
- **“Grade one clip. Apply that look to the whole selection.”** Show the three actions: adjust, copy, paste.
- **“Keep the useful take, including its audio.”** Demonstrate Cut In/Out and export.

All three are documented existing capabilities in [README.md](C:/!Layi%20Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/README.md:67). Use real app output, with the settings disclosed.

**5. Accuracy flags**

- **Pages 3 and 13 — unconditional audio:** The user guide says audio requires Drop Frame Mode; high-frame-rate conform also mutes it. Add those conditions to the first-play instructions. [User guide, playback](C:/!Layi%20Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/docs/01-user-guide.md:647).
- **Page 8 — “Every slider works on the raw data”:** Too broad. Sharpening explicitly occurs after debayer. Say adjustments are non-destructive and applied when developing/exporting footage. [User guide, sharpening](C:/!Layi%20Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/docs/01-user-guide.md:481).
- **Page 12 — debayer reuse:** The changelog says warm-output reuse is **off by default**, with no observed venue-run hit. Remove the unconditional “does not run twice.” The 0.15-second figure is documented, but needs measurement context rather than presentation as a universal result. [CHANGELOG.md](C:/!Layi%20Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/CHANGELOG.md:149).
- **Pages 13 and 16 — availability:** Separate downloadable upstream capabilities from fork additions. Repository code alone does not establish inclusion in upstream release packages. [README.md](C:/!Layi%20Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/README.md:1).
- **Pages 5 and 14 — unsupported framing:** “Stories from the field” suggests customer evidence; the comparison generalizes other workflows without evidence. Label these “Illustrative workflows” and describe this app’s benefits without universal competitor claims. [Guide source](C:/!Layi%20Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/marketing/guide.html:124).

**6. Top five changes**

1. **Replace the cover and grading example** with compelling, authentic MLV App output. Show a clearly useful correction.
2. **Clarify availability near the front:** “Official downloads provide the core MLV workflow. Features marked ‘This fork’ require the separate fork build described on page 16.”
3. **Replace page 3’s opening:** “Your editor won’t open your Magic Lantern MLV files? Open them in MLV App, adjust the image, and export ProRes for your edit—without converting to DNG first.”
4. **Move the quick start immediately after the pitch.** Include Drop Frame Mode for audio; replace the guaranteed ten-minute outcome with “Start with one clip.”
5. **Replace specification-heavy repetition with proof:** lead with Dual ISO rescue, batch grading and editor hand-off; reduce GPU internals to a brief experimental-feature note.