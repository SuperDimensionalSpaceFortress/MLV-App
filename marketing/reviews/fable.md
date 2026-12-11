<!-- Reviewer: Fable (Claude subagent, model alias `fable`), product champion. Reviewed draft 1 (marketing/guide.html + .render page images). Saved verbatim. -->

# Champion review: MLV App product guide (draft 1)

## 1. First impression (cover, pages 2–3)

A Canon shooter would keep reading, but because of page 3, not the cover.

- **Cover:** the tagline "Open the raw. Grade it. Ship it." is strong. The image is not: a dark, soft crop of a pool handrail that reads as noisy and low-resolution. A guide that promises to rescue raw footage should not lead with it.
- **Page 2:** the reader meets a table of contents and a stats wall (25 / 9 / 13 / 12 / 4+1) before learning what the product does. The stats are accurate but only mean something to someone already sold.
- **Page 3:** "Your Canon shoots raw. Now you can see it." is the best line in the guide, and the Space / slider / Ctrl+E paragraph is the pitch. But the screenshot's toolbar reads "Playback: Quality Quarter res [CPU]", so the hero image is a quarter-resolution preview and looks soft.

## 2. Clarity

- **p2:** the tag legend ("This fork", upstream) is inside-baseball for a newcomer on their second page. They do not yet know there are two builds.
- **p3:** "receipt" is used before it is explained. Add "(MLV App's name for a saved grade)".
- **p5, Story 2:** "alias map", "full-resolution blending" and "deflicker" are jargon in a story meant to sell emotion.
- **p8:** the 23-chip control wall and the gamut list read as a spec sheet. Two outcome sentences should come first.
- **p9:** "CropRec modes", "RBF denoise" and "fast pass" are unexplained.
- **p12:** it names DLL files and "paused warm's textures". This is the slowest page for a shooter and reads like a changelog.
- **p11:** it cites `claude/batch-cli-spec.md`, an internal-looking path. Point to `MLVApp.exe --help` first.
- **p6:** the caption apologises for the image ("older macOS styling"). Replace the image or drop the apology.

## 3. Use cases, ranked

1. **Story 2, Dual ISO sunset.** The unique rescue. Lead with it.
2. **Story 3, one look across forty clips.** Universal and instantly understood.
3. **Story 5, overnight batch.** Concrete command, clear payoff.
4. **Story 1, rushes by lunch.** A good "see it today" story.
5. **Story 8, trim before you copy.** A real pain point (40 GB for 12 seconds).
6. **Story 4, Resolve hand-off.** Solid, but overlaps Story 9.
7. **Story 6, archive.** Useful but low emotion.
8. **Story 7, anamorphic.** Niche; three settings and no drama.
9. **Story 9, FCPXML.** The thinnest, with no detail on how it works.

Changes:
- Merge 4 and 9 into one "hand-off and round-trip to your editor" story.
- Merge 6 and 8 into "keep less, lose nothing".
- Cut 7 to a feature bullet on page 10.
- That leaves six stories on one page and frees page 6 for a full-size Dual ISO before/after.

## 4. Missing hooks (all shipped)

- **A Dual ISO before/after pair.** The guide's biggest claim has no picture. Show the test clip with Dual ISO Off (striped) and On, captured at full resolution.
- **Look Assist flavours as a five-up strip.** Classic, Cinematic, Film grade, Kodak Vision3 50D and ARRI Alexa exist in `MainWindow.ui` (line 2846). One clip in five looks would sell on sight.
- **MotionCam `.mcraw`.** It is buried in a bullet. Android raw shooters are a second audience (`MainWindow.cpp` 3713, 13004).
- **Runs on modest machines.** Playback resolution down to 1/8 and "Prioritize Smoothness" deserve a line on page 3, not only in the FAQ.
- **Export-finished notification** (`actionNotificationExportFinished`). Use it as "start the export and walk away".
- **Export Current Frame** (Ctrl+Shift+E), pitched as "pull a still for the director".
- **Android via Winlator** is in the user guide's platform table. It is a curiosity hook for the FAQ.

## 5. Accuracy flags

- **"Download today" versus the fork (p13, p16).** Page 13 says "Pre-built releases include Qt and ffmpeg", which `docs/01-user-guide.md` line 85 says of releases. Page 16 says this fork is "Build from source". So the batch CLI, Look Assist (step 7) and playback priority cannot be had by unpacking a download. Say so plainly on pages 13 and 16.
- **`--skip-errors` (p4, p5, p11).** `main.cpp` help text is "Skip corrupt frames instead of aborting". The guide says it skips bad *clips*. The spec's exit code 1 ("some failures occurred") does not settle it. Verify, or reword to "keeps going past corrupt frames".
- **`--resume` (p11).** Help text is "Skip clips whose DNG output already matches expected frame count". Story 5 uses CinemaDNG and is fine. The flags table implies it works for rendered exports too, which I did not confirm.
- **CUDA DLLs "shipped next to the app" (p12).** `docs/gpu-lane-playback-export-roadmap.md` (about line 110) says a staged release tree without `igpu_recon_cuda.dll` is expected to fall back. I found no evidence the DLLs ship. Soften to "loaded from beside the app when present".
- **"You turn it on from the Performance Profiling dialog" (p12).** The dialog exists (`MainWindow.cpp` 13813), but I did not confirm it holds the CUDA switch. No `.ui` file mentions CUDA and the user guide does not document it. Cite a source or drop the sentence.
- **"Are my edits destructive? Never." (p15).** Fine, but the MLV export modes write new files. Say "your original is never modified".

Verified: 25 codecs (`ExportCodecIds.h`), 9 debayers, 13 profiles, 12 gamuts, stretch 1.33x–2.0x, every shortcut cited, 0.9 s to 0.15 s (`CHANGELOG.md` line 23), 13 CineForm levels, Resolve naming, section 17.3, forum topic 20025.

## 6. Top 5 changes

1. **Replace the cover and page 3 images.** Use full-resolution captures and put a split Dual ISO Off/On frame on the cover. Add the caption: "Same file. Left: what other tools show. Right: MLV App with Dual ISO On."
2. **Be honest about how to get it (p16, p13).** Replace the fork card with: "This fork adds the batch CLI, Look Assist, playback priority modes and an experimental CUDA route. Today you build it from source (`docs/10-build-windows.md`). For a ready-made download, start with the official release at mlv.app." Tag step 0:00 on page 13 as "official release".
3. **Swap pages 2 and 3.** Pitch first, contents second. Move the tag legend to the foot of page 4 and reword it: "Some features are only in the layibabalola fork. We tag them."
4. **Cut nine stories to six** (the merges in section 3). Rewrite Story 2's close as: "He sets Dual ISO to On. The stripes vanish, the sky holds and the faces come up out of the shadows." Leave the settings to the "how" line.
5. **Fix the two CLI wordings and de-jargon page 12.** Use "`--skip-errors`: keep going past corrupt frames" and "`--resume`: skip clips whose CinemaDNG output is already complete". On page 12, replace the DLL bullet with "Raw reconstruction and the AMaZE debayer can run on the GPU" and delete the "paused warm" bullet.
