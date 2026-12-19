# Bot AI benchmark

Run the benchmark from the repository with a native Linux build environment and
the original game data. Each match runs the stock engine headlessly and as fast
as it can simulate. It runs for 18,000 ticks, or ten minutes at 30 ticks per
second. NBlood uses Bloodbath on **Bodies** (`BB3.MAP`). Rednukem uses Dukematch
on **Faces of Death** (`E1L7.MAP`). The runner verifies that every match in a
comparison uses the same map checksum. For reference, the supplied Blood 1.21
and Duke Nukem 3D 1.5 Atomic Edition maps report `a964adff` and `9608519b`,
respectively.

```sh
python3 tests/network/bot-benchmark.py nblood \
  --assets /path/to/blood-1.21 --work-dir /path/to/bot-benchmarks
python3 tests/network/bot-benchmark.py rednukem \
  --assets /path/to/duke3d-atomic --work-dir /path/to/bot-benchmarks
```

The runner builds the checkout’s current AI and the saved champion into one
binary in the work directory. On the first run it reads the original bot AI
from commit `520cfd9941b3edce1d5632ce8e5e276cff8a4e6a`. Use the same work
directory on subsequent runs to compare against the most recently accepted AI.
Each game has its own champion. The runner reads Git for source provenance.

The default five seeds each run twice, once with the champion in slot 0 and
once in slot 1. Pass `--seeds 11 22 33 44 55` to choose a different set. The
report lists matches in seed input order, with champion slot 0 before slot 1.
It shows each match’s score and outcome from the candidate’s perspective, then
sums the scores for each AI to determine the seed pair’s win, loss, or draw.

Each match runs in a separate process and working directory. `--jobs N` sets
the maximum number of matches that run concurrently and the parallelism of the
isolated build. It defaults to two. Use one job per CPU available to the
benchmark, accounting for any VM or container CPU quota. Pass `--jobs 1` to
build and run matches serially. The report's `match_wall_seconds` records the
elapsed time for the match series.

Use `--promote` to save a winning candidate for future comparisons. Promotion
requires full ten-minute matches in at least three distinct seed pairs. The
candidate must win a strict majority of the pairs, finish with a higher total
score, and win more individual matches than it loses. A failed gate leaves the
champion in place. The report and match logs are available for both accepted and
rejected runs.

The work directory retains a copy of the tested executable, the two AI sources
and their shared aiming header, game data checksums, build and launch commands,
and the structured `result.json` report. The game’s `champion.json` points to
the exact saved source and header for its next comparison. Promotion updates
that work-directory reference.

Set `NETBOT_BENCHMARK_TRACE=1` before the command to record periodic per-bot
samples in each match’s `console.log`. The engine’s stderr output is saved
alongside it in `stderr.log`. Tick, slot, coordinates, and sector show
how bots move through the map. Weapon, health, and score show combat and
scoring changes. Rednukem also labels each bot’s role and reports its current
weapon’s ammo. In NBlood, compare the sampled slot to the match’s
`baseline_slot` to identify the champion.

For a quick check, use `--seeds 101 --ticks 120`. To run against a comparison
binary already built with `BOT_BENCHMARK_BASELINE`, pass `--binary /path/to/binary`.
Promotion requires the runner-built binary and the full comparison.
