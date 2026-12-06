<!-- Reviewer: Sol (codex lane via tools/coordination/Invoke-Lane.ps1 -Lane sol, resolved model gpt-6.1-sol, read-only, exit 0), product champion. Reviewed draft 1. Saved verbatim from the lane's last message. -->

**1. First impression — cover through page 3**

A Magic Lantern shooter would probably keep reading. “Open the raw. Grade it. Ship it.” gives a clear promise, and page 3 identifies the real frustration: footage your editor cannot open directly.

The visual evidence undersells that promise. The dark, noisy pool frame feels like diagnostic footage; repeating it across the guide makes the app seem less capable than the scenic image on page 6 suggests. Keep authentic app imagery, but lead with the strongest picture.

Page 2 interrupts the momentum with algorithm counts and jargon. Put “play your MLV directly,” “reuse your grade” and “export for your editor” ahead of numerical specifications.

**2. Clarity**

- **Page 3:** The pitch paragraph does too much. Separate opening/playback, grading and delivery into three short paragraphs.
- **Pages 3–5:** Define “receipt” immediately: **“a saved set of grading and correction settings.”**
- **Page 4:** “DIT,” “debayer” and “gamut” assume professional knowledge. Lead each card with the task, then introduce the terminology.
- **Page 8:** The controls and colour-science lists read like documentation. Group controls by purpose: exposure and colour, repairs, finishing.
- **Page 11:** Move the long flag table into the reference guide. Keep one working command, its expected output and a link.
- **Page 12:** DLL names and texture reuse bury the benefit. Most readers need compatibility, experimental status and realistic expectations.

**3. Use cases — strongest to weakest**

1. **Story 2, Dual ISO rescue:** Most distinctive reason to choose this app. Add a matched striped/reconstructed comparison.
2. **Story 3, one look across forty clips:** Immediate, broadly useful time saving. Keep.
3. **Story 1, rushes reviewed by lunch:** Relatable first-day success. Keep; mention the audio requirement below.
4. **Story 4, Resolve hand-off:** Strong destination and clear deliverables. Explain when to choose ProRes versus CinemaDNG.
5. **Story 7, anamorphic:** Excellent niche hook. A squeezed/de-squeezed pair would communicate faster.
6. **Story 8, trim before copying:** Concrete storage benefit. Keep the desktop workflow; move CLI detail to page 11.
7. **Story 9, proxy to master:** Valuable advanced workflow. Clarify that the assistants find/select source clips; avoid implying a complete timeline conform.
8. **Story 5, overnight batch:** Strong for specialists, but duplicates page 11. Merge there.
9. **Story 6, archive:** Least urgent download motivation. Reduce to a sidebar alongside trimming.

Label these **“example workflows”** unless actual customer accounts support the named stories.

**4. Missing hooks**

- Add an early **“Try it on one clip”** box: import, adjust exposure/white balance, export ProRes HQ. The existing beginner recipe supports this. [User guide §4.5](</C:/!Layi Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/docs/01-user-guide.md:303>)
- Demonstrate **one grade applied to multiple clips**, with the saved receipt shown beside the result. Copy/paste and batch paste already exist. [Receipt workflow](</C:/!Layi Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/docs/01-user-guide.md:284>)
- Add **“Your original footage stays unchanged”** beside that demonstration; explain that sessions store settings and clip paths. [Session documentation](</C:/!Layi Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/docs/01-user-guide.md:768>)
- Make download, tutorial and community destinations clickable. Page 16 currently prints addresses without hyperlinks. [Guide source](</C:/!Layi Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/marketing/guide.html:485>)

**5. Accuracy flags**

- **Pages 3 and 13 — sound:** “Press Space” needs qualification. Audio requires Drop Frame Mode and a clip containing audio. [Audio limitations](</C:/!Layi Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/docs/01-user-guide.md:654>)
- **Pages 8 and 14 — processing:** “Every slider works on the raw data” and “before debayer” overstate the pipeline. Sharpening occurs after debayer; curves follow profile/gamma conversion. [Processing order](</C:/!Layi Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/docs/01-user-guide.md:467>)
- **Page 12 — GPU reuse:** Automatic reuse of the warmed debayer output is presented as normal behaviour, but the changelog says it is disabled by default and has no demonstrated venue hit. [Changelog](</C:/!Layi Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/CHANGELOG.md:149>)
- **Pages 5 and 11 — resume:** Explain that `--resume` skips completed DNG outputs matching the expected frame count; “picks up where it stopped” suggests finer-grained recovery. [CLI definition](</C:/!Layi Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/platform/qt/main.cpp:448>)
- **Page 15 — session extension:** `.masxml` conflicts with the user guide’s `.marsx`; reconcile before publication. [Session format](</C:/!Layi Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/docs/01-user-guide.md:298>)
- **Pages 13 and 16 — availability:** The effortless download promise conflicts with instructions to build the fork. Explicitly distinguish upstream downloads from fork capabilities. [README distinction](</C:/!Layi Wkspc/MLV-App/.claude/worktrees/cranky-einstein-bcaad0/README.md:1>)

**6. Top five changes, in priority order**

1. **Resolve the download journey.** Add: “Download upstream releases at mlv.app. Features marked ‘This fork’ require the fork build described here.”
2. **Replace the cover hero and enlarge visual proof.** Use stronger existing footage, plus matched Dual ISO and grading comparisons.
3. **Move the first success earlier.** Place the short import–grade–export exercise immediately after the pitch.
4. **Correct the core promise:** “Develop and grade directly from your MLV originals. Save your settings, reuse them across clips, and export for your editor.”
5. **Reduce repetition.** Merge story 5 into batch export, condense archiving, and use the space for larger screenshots and clearer captions.