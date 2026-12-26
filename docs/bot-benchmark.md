# Bot AI benchmark

Run the benchmark from the repository with a native Linux build environment and
the original game data. Each match runs the stock engine headlessly and as fast
as it can simulate. It runs for 18,000 ticks, or ten minutes at 30 ticks per
second. NBlood plays Bloodbath and Rednukem plays Dukematch. Use `--map` to
choose an arena by filename or by ID without the extension. Repeat it to
compare the same two policies across a suite with one build. The runner
checks the map reported by the engine and verifies a consistent checksum
for every match on each arena.

For Duke user maps, pass `--map-file` with a path to the `.map` file. Repeat
it for multiple custom arenas or combine it with `--map` for a mixed suite.
Filenames identify the arenas in the seed file and the report, ignoring case.
The runner archives the supplied bytes with the report, stages that copy for
each match, and checks its checksum against the map loaded by the engine.

| Game | Arena | Map | Stock checksum |
| --- | --- | --- | --- |
| NBlood | Bodies (default) | `BB3.MAP` | `a964adff` |
| NBlood | The Stronghold | `BB1.MAP` | `42a3417f` |
| NBlood | Winter Wonderland | `BB2.MAP` | `f524aca4` |
| NBlood | Midgard | `BB7.MAP` | `feda2517` |
| NBlood | Fun With Heads | `BB8.MAP` | `2fe9526a` |
| NBlood | Area 15 | `DM3.MAP` | `ebeccafa` |
| NBlood | Power! | `DM2.MAP` | `05a4041b` |
| NBlood | Monolith Building 11 | `DM1.MAP` | `b88d91c5` |
| NBlood | Click! | `BB5.MAP` | `1bd7d03a` |
| NBlood | Cradle to Grave | `E1M1.MAP` | `76937196` |
| Rednukem | Faces of Death (default) | `E1L7.MAP` | `9608519b` |
| Rednukem | Hollywood Holocaust | `E1L1.MAP` | `371b3e95` |
| Rednukem | Red Light District | `E1L2.MAP` | `ef093850` |
| Rednukem | L.A. Rumble | `E3L4.MAP` | `f509d69b` |
| Rednukem | Launch Facility | `E1L6.MAP` | `cf2ea5a0` |
| Rednukem | Spin Cycle | `E2L10.MAP` | `71a339ab` |
| Rednukem | Lunatic Fringe | `E2L11.MAP` | `d07eb88b` |
| Rednukem | Stadium | `E3L9.MAP` | `1a597ecb` |
| Rednukem | Hotel Hell | `E3L8.MAP` | `b9fec71a` |
| Rednukem | Duke-Burger | `E4L2.MAP` | `568403cd` |

```sh
python3 tests/network/bot-benchmark.py nblood --map BB7 --map DM3 --map E1M1 \
  --assets /path/to/blood-1.21 --work-dir /path/to/bot-benchmarks
python3 tests/network/bot-benchmark.py rednukem --map E3L4 --map E1L6 --map E4L2 \
  --assets /path/to/duke3d-atomic --work-dir /path/to/bot-benchmarks
python3 tests/network/bot-benchmark.py rednukem \
  --map-file /path/to/DANZIG06.MAP --map-file /path/to/iod2.map \
  --assets /path/to/duke3d-atomic --work-dir /path/to/bot-benchmarks
```

The runner builds the checkout’s current AI and the saved champion into one
binary in the work directory. On the first run it reads the original bot AI
from commit `520cfd9941b3edce1d5632ce8e5e276cff8a4e6a`. Use the same work
directory on subsequent runs to compare against the most recently accepted AI.
Each game has its own champion. The runner reads Git for source provenance.
The same champion is used on every arena for that game. To check for
regressions, compare a candidate on earlier arenas without `--promote`
before promoting it on the new suite.

The default five seeds each run twice per arena, once with the champion in
slot 0 and once in slot 1. Pass `--seeds 11 22 33 44 55` to use the same
custom seed set across the selected arenas. Pass `--seed-file` with a JSON
object such as `{"BB7.MAP":[11,22,33],"BB8.MAP":[44,55,66]}` to assign a
different list to each selected arena. For each arena, the report lists
matches in seed input order with champion slot 0 before slot 1. The sum of
both games determines the seed pair’s win, loss, or draw from the
candidate’s perspective.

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
rejected runs. Suite promotion also requires the same number of seed pairs per
arena and more arenas won than lost by total score. Each arena’s scores and
paired outcomes are listed separately in the suite report.

When tuning a policy, use one seed set for quick comparisons as you iterate,
then run promising candidates on fresh paired seeds with `--promote`. Keep
the starting policy available if you want to measure the combined gain after
several promotions. Use separate work directories for concurrent series and
divide the available CPU jobs between them.

The work directory retains a copy of the tested executable, the two AI sources
and their shared aiming header, game data checksums, build and launch commands,
and the structured `result.json` report. The game’s `champion.json` points to
the exact saved source and header for its next comparison. Promotion updates
that work-directory reference.

Set `NETBOT_BENCHMARK_TRACE=1` before the command to record periodic per-bot
samples in each match’s `console.log`. The engine’s stderr output is saved
alongside it in `stderr.log`. Tick, slot, coordinates, and sector show
how bots move through the map. Weapon, health, and score show combat and
scoring changes. Both games report opponent kills and self-frags separately
in the match result. Rednukem also labels each bot’s role and includes ammo and
cumulative kills and self-frags in its samples. In NBlood, compare the sampled
slot to the match’s `baseline_slot` to identify the champion.

For a quick check, use `--seeds 101 --ticks 120`. To run against a comparison
binary already built with `BOT_BENCHMARK_BASELINE`, pass `--binary /path/to/binary`.
Promotion requires the runner-built binary and the full comparison.

To check Duke navigation independently of match scores, run the following
test with the Rednukem benchmark binary. It generates short slime crossings
with different ledge heights and checks whether the candidate reaches the
shotgun on a safe bank and stays out of traps.

```sh
python3 tests/rednukem-network/bot-navigation.py \
  --binary /path/to/bot-benchmarks/obj/rednukem-benchmark --assets /path/to/duke3d-atomic
```
