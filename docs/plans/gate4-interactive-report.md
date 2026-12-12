# Gate-4 interactive play session + cockpit-radar investigation

Date: 2026-12-09. Host: Apple M2 Pro / MoltenVK. Driven via background GUI input (computer-use) following
the Game8 tutorial-skip sequence (Plus → Quit → confirm → campaign select), since blind fixed-timing
keyscripts cannot adaptively clear the training controls/pause menus. Evidence: /tmp/spaceanimals-interactive.SJs0AN.

> **Correction 2026-12-10 (spawn path):** the fps figures below were measured via **direct spawn**
> (detached subprocess), which macOS timer-coalesces / App-Naps to ~half fps (~30 instead of 60) with
> inflated GPU times. Via LaunchServices (.app / `tools/lancer_macos.py`) the same scenes run ~60 fps
> (combat median ~53, GPU ~9 ms). Treat absolute fps here as throttled-spawn lower bounds; the
> correctness / crash / audio / save verdicts are unaffected. See recomp/DARWIN-DEFERRED.md §9.

## Gameplay reached (verified by screenshots + oracles)
- Title → prologue (hold A) → training VR room → pause → Quit → NEW CAMPAIGN (Normal) → Great Fox cutscene
  → Corneria mission flight → active combat (HITS +N, enemy Arwings, explosions, boost rings) → CHECK POINT.
- 41 perf windows >150 draws, up to frame 33600 (1704 draws/frame); 113 full-res snapshots; 23-52 fps.
- SAVE: save_game_data.save grew 13400 → 33412 bytes across 6 writes (checkpoints persist).
- AUDIO: mix.wav 78.5M float32 samples, peak 0.4224 (NON-SILENT); stream lines show frames written/played,
  0 underruns. Content oracle PASS.
- CRASH markers: 0 (no access violation / svcBreak / DEVICE_LOST / PANIC).

## Cockpit-radar verdict: NOT a bug (not reproduced)
- The radar is the bottom-left "STATUS" wireframe-Arwing display. In every gameplay screenshot it renders
  coherently (green outline, red = damage state); never garbled.
- RECOMP_TEX_AUDIT=10 flagged 8 STALE images total, ALL with refs 0 (orphaned images whose guest source was
  reused after the texture object was destroyed — tutorial/mission package unload). None is a live, displayed
  texture. The rewrite-detection path works: 37 re-uploads over the session; "kept source sampled" rechecks fire.
- Conclusion: the earlier "garbled cockpit-radar" note was a transient/misattribution (likely a texture-unload
  moment), not a persistent deswizzle/retype defect. No fix warranted. The GOB single-read fix (6ffbd56) and
  flush_recheck already cover genuine rewrites.

## Not reached (needs more play time)
- Full mission completion, alternate routes, credits: the mission is long; this session reached active combat +
  a checkpoint but did not finish Corneria. These remain open for a longer interactive session (owner or agent
  can continue; the game process is left running).

## Perf note (Class B reconfirmed)
- First Corneria load stalled ~13 s (interval max 13045 ms) on cold full-pipeline compiles
  (main_no_decal.frag 1004 ms, holo_advanced_fur 348/399 ms, etc.). A warm pipelines.cache mitigates this
  (Class B); not a correctness issue.