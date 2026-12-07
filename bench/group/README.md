# strata::group latency benches

## checkpoint_latency (journal-binding.md C5)

Quorum write latency under periodic checkpoints with an install in flight. Three voters on
in-memory faultfs with inline schedulers (test/group/world.hh). A learner's fetches fail, so a peer
always awaits an install. Every voter checkpoints every 20 writes. A write's time runs from
propose to its quorum answer, including the chore work pumped meanwhile. The device is memory, so
the bench measures the chore's CPU, not fsync.

```sh
sh bench/group/ab.sh build BUILD_DIR             # light hold: fix and the merge base's headers
sh bench/group/ab.sh run BUILD_DIR 5 2000 20     # strict or exclusive: rounds, writes, every
```

`run` times base, fix, base, fix in each round. Comparing the round's two base runs gives the A/A.

### Result: D5 at strata:888d24b5 against the merge base 539fa10e

Job 261125-040332-16209b ran under quiet exclusive on macOS arm64, Release, with 5 rounds of 2000
writes per run. Each run published 100 leader checkpoints, refused 50 learner fetches, and
installed nothing.

| | base median [range] | fix median [range] | fix / base | pairs with fix above base |
|---|---|---|---|---|
| p50 | 97.2 us [90.4, 141.1] | 92.7 us [89.8, 120.7] | 0.95 | 3 of 10 |
| p99 | 1931 us [1728, 2723] | 2208 us [2038, 2757] | 1.14 | 9 of 10 |

The A/A p99 differences were -434, -37, +68, +203 and -382 us, so a single run's p99 spans about
55% (the base runs range from 1.73 to 2.72 ms).

At this noise the bench cannot resolve the 10% threshold. Ten percent of p99 is 0.19 ms, and one
run's A/A difference reaches 0.43 ms. A run's p99 is its 20th-slowest write. The pairs still lean
one way: the fix's p99 was above the base run before it in 9 of 10 pairs (a two-sided sign test
gives p = 0.02). Their median difference is +0.27 ms, or +14%. p50 is about 5% lower with the fix.

So the honest cost is an estimated +14% on p99 and no cost on p50. The cost is not resolved
against the A/A spread.

The likely mechanism is D5's pin. While a peer awaits an install, every checkpoint's commit is
also a pin, and `list_pin` reads and CRC32Cs each pinned file on the chore. The base pins only
once per flight, at SnapshotNeeded. This is not yet measured.

Measurements that would settle it:

1. Twenty thousand writes per run, so a run's p99 rests on 200 writes, over 10 or more rounds.
2. A lower-variance driver that drops each run's first round.
3. The same A/B with no learner, so no peer awaits and the pin drops out: equal p99 there would
   place the cost in the pin.
