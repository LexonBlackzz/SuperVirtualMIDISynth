# GPU stage notes (CUDA, 524k voices)

Working notes on the CUDA render stage at very large pools. The polished
history is in `src/changelog.md`; this file keeps the measurements and the
dead ends behind it.

## How to measure

- Bench: `svms_v3_bench --workload <sustained|release|envelope> --voices 524288
  --frames 441 --render-threads 6 --backend avx2 --gpu-api cuda --seconds 4
  --warmup 1`. The stderr `gpu` line gives per-block stage times (classify,
  pack, sort, submit, wait, scatter); callback p50 is the load figure below.
  441 frames is a 9.19 ms block at 48 kHz.
- Offline A/B (bit-identity): `svms_v3_render <DYHTM panremoved.7z> <gm.sf2>
  out.wav --shards 4 --from 4:40 --max-seconds 6 --block-frames 2048
  --gpu-api cuda` with a 524288-voice config and a non-zero master volume.
  `SVMS_GPU_HOST_SORT=1` keeps the CPU sort, so the two renders must compare
  byte-identical.
- Kernels: Nsight Systems `--trace=cuda` + `stats --report cuda_gpu_kern_sum`;
  Nsight Compute on one `svms_env` launch for the bottleneck.

## Where a 524k block went (start of this round)

524k rows, 441 frames, 6 render threads, per block:

| | sustained | release |
|---|---|---|
| classify (CPU) | 1.9 ms | 2.0 ms |
| pack (CPU) | 0.8 ms | 1.2 ms |
| sort (CPU radix) | 1.3 ms | 1.2 ms |
| scatter (CPU) | 1.5 ms | 2.4 ms |
| GPU wait | 0.02 ms | 5.2 ms |
| callback p50 | 64.6 % | 128.8 % |

The CPU passes are memory-bound, not thread-bound: classify takes 2.06 ms at
3 threads and 1.90 ms at 12. Each row costs one 64-byte `VoiceHot` line per
pass, plus the 64-byte `VoiceRow` launch record in classify.

## What landed

| change | sustained | release | envelope |
|---|---|---|---|
| start | 64.6 % | 128.8 % | n/a |
| radix sort on the GPU (601cdc6) | 61.5 % | 96.3 % | 104.9 % |
| result copy on the copy engine (2c1d5ed) | 59.4 % | 90.4 % | 95.8 % |
| compact play-index copy for classify (1b1280c) | 54.9 % | 86.7 % | 92.2 % |

1. **Device sort.** The CPU sends keys and the handle-order list; two 12-bit
   LSD passes (tile histogram, per-digit warp scan, digit scan, stable
   scatter) build the permutation on the GPU, exactly the CPU sort's. Sorted
   parts read their list from device memory and write results there, so the
   kernels' scattered reads and writes never cross the bus. The CPU sort and
   the `inv` indirection in scatter are gone. The first version used one
   block to scan 4096 × tiles counters: 352 µs per call, slower than the CPU.
   One warp per digit plus a 4096-entry scan brought it to about 20 µs.
2. **Copy engine.** Results went back through a copy kernel behind the render
   kernels, PCIe-bound and serial: 1.4 ms of GPU time per release block. A
   second stream with `cuMemcpyDtoHAsync` overlaps the copy with the next
   part; the part's done event is recorded on that stream after the
   reduction.
3. **Play-index copy.** Classify only needed `playIndex` and `channel` out of
   `VoiceRow`. VoiceManager keeps a 4-byte-per-handle copy of `playIndex`
   once the GPU stage enables it (every write site, the release-fork
   `CopyVoice`, pool growth and Reset keep it current). The channel byte is
   read only when the block has channel ops or vibrato. Classify went from
   1.9 to 1.1 ms.

All three are bit-identical to the CPU-sort build on DYHTM (byte compare of
the offline render) and pass the full test suite.

Live (Kimrashi, DYHTM 4:40-5:05, 524k pool, 4 shards, CUDA): one interleaved
run of each, 90.3 % mean load vs 92.2 % / 98.2 % for the previous build, GPU
glue + wait 5.2 ms vs 5.4 / 5.9 ms per callback. That stretch is plan-bound
(plan ~3.9 ms per callback, ~25k active voices per shard), so it hardly
exercises the 524k pool. The bench numbers above are the cleaner signal.

## Tried and dropped

- A fast `log` for the envelope sort key (two `std::log` per row in pack):
  saved 65 µs per block. Not worth the code.
- Warp-aggregated shared atomics in the sort histogram: no change; the
  single-block scan was the cost.

## Second round: the envelope kernel and the sort

All byte-identical to the previous build on the DYHTM offline render except
a059a1e (row order inside a sort bucket may differ; nulls at 126 dB).

| change | sustained | release | envelope |
|---|---|---|---|
| start of round | 54.9 % | 86.7 % | 92.2 % |
| branch-free release frame, 4 parts at >= 262144 rows (8189a46, 2313291) | | 78.7 % | 87.8 % |
| steady tiles: gains precomputed per tile (9c8cec6) | | 75.1 % | 77.1 % |
| scatter caches next block's sort key, pack stops reading rows (a059a1e) | 49.6 % | 72.5 % | |
| sort skips a radix pass whose digit is constant (74c64aa) | 45.5 % | 68.4 % | 71.4 % |
| svms_env: 6 blocks/SM, filter code per warp, outlined flush, 16-frame chunks (55bbaff, 84aafe2, a6fc60c, 214415e) | ~45 % | ~62 % | ~65 % |

`svms_env` per 131k-row launch went 1180 → 874 µs (release) over the
session. The 16-frame chunk path takes warps whose rows are all quiet
(no stage change, no loop wrap, no retire) for 16 frames and reduces them
with streaming butterflies: frames pair at levels 16/8, tiles at 4/2,
channels at 1, so the per-frame sums keep the 4-3-2-1-0 lane order and stay
bit-identical.

### Live, end of the round

Kimrashi, DYHTM panremoved 4:40-5:05 (stats 4:41-5:00), 524k pool, CUDA,
interleaved, this round's build (556f3c5) against the first round's:

| run | mean load | median load | callback total | plan | active voices |
|---|---|---|---|---|---|
| new 1 | 94.3 % | 33.7 % | 10.35 ms | 3.80 ms | 22.6k |
| old 1 | 93.2 % | 37.4 % | 10.26 ms | 3.93 ms | 26.2k |
| new 2 | 93.4 % | 38.5 % | 10.28 ms | 4.08 ms | 26.7k |
| old 2 | 88.3 % | 33.8 % | 9.76 ms | 3.76 ms | 25.6k |

No measurable difference. The mean is set by spikes in both builds (p99
820-960 %, max 1450-1700 %, up to 2.2 s late), and the median block sits
near 35 %. Only ~25k voices are active, so the GPU-stage work (sized for
131k+ rows per part) is not what this stretch waits on. The spikes are the
thing to chase for DYHTM live, not the 524k kernels.

### Beyond 524k

`build\V3_big` (cmake `-DSVMS_MAX_POLYPHONY=2097152`), callback p50:

| voices | frames | sustained | release | envelope |
|---|---|---|---|---|
| 1M | 441 | 92 % | 126 % | 131 % |
| 1M | 2048 | 51 % | 77 % | 81 % |
| 2M | 2048 | | 153 % | |

1M fits at 2048-frame blocks. At 1M the CPU scatter and classify are
~3 ms each, DDR4-bandwidth-bound.

### Dropped this round

- Tile-major sort histogram: no change.
- Trimming redundant gain/output initializers: no change (compiler had it).
- Launch bounds 7 blocks/SM: spills.
- Software-pipelined sample loads in the chunk: spills at 6 blocks/SM,
  slower at 5 (937 vs 885 µs).
- Outlined flush in `svms_voice`: 2.5 % slower (kept for `svms_env` only).
- `--fmad=true` for the kernels (would end bit-identity): `svms_env` 881 ->
  873 µs, about 1 %, inside run-to-run noise. Not worth the loss.
- Write-intent prefetch (`PREFETCHW`) of the row's hot line in scatter:
  1135 -> 1183 µs sustained, slightly worse.
- `__launch_bounds__(GROUP, 8)` on `svms_voice`: 560 -> 560 µs, no change.
- Scatter prefetch distance 32 instead of 16: no change. Scatter is
  bandwidth-bound; only touching fewer lines will help.

## What is left, by size

1. **Lazy write-back of sustained rows.** Scatter and classify touch each
   row's 64-byte hot line every block and are bandwidth-bound. Keeping
   phase/gain resident on the GPU needs an audit of every CPU reader: steal
   tails, `CopyGhostRow`, release-fork `CopyVoice`, timeline pack, the CPU
   fallback, pool growth and every cursor writer.
2. **`svms_env` latency.** Remaining stalls are wait, barrier and
   instruction fetch; registers cap occupancy at 6 blocks/SM.
   Since then the envelope kernel flushes every 16 tiles (2f6e313):
   882 -> 864 µs release, 930 -> 910 µs envelope. The sustained kernel
   keeps 8; 16 made no difference there against a clean baseline.
   Then every 32 tiles (two sums per thread per flush): 855 µs release,
   905 µs envelope. 64 tiles: 927 µs (the shared buffer costs occupancy).
3. **Sort** costs ~0.29 ms per part when both digit passes run.
4. **Submit** is done (db99c2e): pack writes the lists and keys straight
   into the pinned staging when nothing is in flight, 375 -> 150 µs per
   524k block (sustained 44.5 -> 43 %), byte-identical on DYHTM.
5. **CPU-only 262k** was not attempted.
