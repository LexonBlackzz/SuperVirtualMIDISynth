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

## What is left, by size

1. **`svms_env` is compute-bound.** Release at 524k: 1.7 ms per launch, three
   launches per block (~5 ms of a 9.2 ms block). Nsight Compute: SM 75 %,
   memory 31 %, L1 hit 98 %, 72 registers (58 % occupancy), about 150
   instructions per voice-sample. The per-frame envelope state machine and the
   butterfly reduction are the bulk. Ideas: a release-only kernel variant
   (stage 0, no attack/decay branches, no timeline) for parts that are all
   released rows; fewer registers for higher occupancy; 2 frames per
   shuffle round in the reduction.
2. **Scatter (1.0-1.7 ms) and pack (0.6-1.0 ms)** still touch each row's hot
   line. Keeping phase/gain resident on the GPU and syncing the CPU copy
   lazily would remove most of both, but every CPU reader of those fields
   would need an audit (late-block fallback, steals, ghosts).
3. **Classify still reads the `VoiceHot` line for `state`.** A compact state
   copy would need every `state` writer to update it; there are many more of
   those than `playIndex` writers.
4. **Beyond 524k.** The bench caps `--voices` at 524288 and `kMaxPolyphony`
   bounds the pool; 1M/2M was not attempted this round. The memory-bound CPU
   passes scale linearly, so 1M at 441 frames would sit near 110 % sustained
   today.
5. **CPU-only 262k** was not attempted this round.
