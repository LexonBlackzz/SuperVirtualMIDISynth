# Changelog

## 0.14.0 (2026-12-27)

**v4 is the new engine, and v3 is deprecated.** SVMS starts on v4 now, unless
your config already names a core. v3 is still there: switch on the
Configurator's Home page.

### New in v4

- No voice ceiling: the pool grows up to the limit you set.
- Much less work per voice: stereo pairs, copies of a note, and voices that
  differ only in volume render once. On Krash Noets, one CPU thread rendered in
  15.5 s where v3 took 38.9 s, and v4 has become faster since.
- AVX-512, next to AVX2 and SSE2.
- A Performance mode with half- and quarter-rate tails.
- Closer to the SoundFont standard and to the Microsoft synth: fade times, pitch
  swoops and tremolo, vibrato speed, volume SysEx and bank selects.

### Also new

- A new, smaller SVMS API: every setting, metric and action by name.
- Render threads give way to the player when the CPU is full.
- The Adaptive limiter is the default for new configs.
- The Configurator's logo shows the real output; click it for an oscilloscope.
- Builds are made automatically by GitHub.

### Not in v4 yet

- The per-key cap and the ghost budget.
- GPU rendering. It isn't reliable in v4 yet, so the option is gone there; v3 still
  has it.
- Live playing on Linux and the Windows XP build still use v3.

## 0.13.0 (2026-12-15)

### New

- **VST3 instrument** (`build.bat vst`): pools from 128 to 1M voices, GPU
  rendering, and a window that lists the controllers and bends it receives.
- **Auto-tune** (Tools > Auto-tune) finds fast settings for this computer.
- Large render blocks for WASAPI shared output (opt-in): less CPU at high
  voice counts.
- Pick which GPU the Vulkan or CUDA stage runs on.
- Offline renders can start part-way into a MIDI (`--from`).

### Faster

- CPUs without AVX2 run the vector kernels through SSE2: release and
  attack/decay voices about 2x faster.
- Sampled voice stealing serves many notes from one scan, and the render
  time cap plans by cost and holds bursts steady.
- GPU stage: CUDA sorts and copies on the card, big blocks go in parts.
- Synths in one process share a loaded SoundFont.

### Fixed

- Large render blocks no longer underrun below 100 % load.
- The event compiler sleeps on WaitOnAddress again instead of 1 ms naps.
- Thread affinity tells P, E and LP E-cores apart.
- The diagnostics window counts every shard's render threads.

## 0.12.0 (2026-11-28) — 229 commits since v3-0.11 (2026-10-17)

A GPU render stage, a 3D stage, compressed MIDIs, live audio output changes,
and another long round of Black MIDI performance work.

### GPU render stage (experimental, off by default)

- Steady voices can render on the graphics card through **OpenGL 4.3,
  Vulkan 1.1 or CUDA** (`synth.gpu_api`; Auto tries CUDA, then OpenGL).
  It takes sustained loops, release tails, attack/decay and one-shot rows,
  and rows that start or release inside the block. Anything it can't take
  stays on the CPU.
- Each shard gets its own stage, and they share one Vulkan device. Big
  blocks go up in parts so the CPU passes overlap the kernels. Row state
  stays on the GPU, and results come back through pinned memory.
- A late GPU block is waited for instead of being redone on the CPU. When
  Vulkan still holds an earlier block, the next one goes to the CPU.
- Works live, in offline renders (`svms_v3_render --gpu-api`) and in native
  realtime sessions. The monitors show the GPU's share.

### 3D stage (off by default)

- A **3D Stage** page: a room you can orbit, 16 channel dots, the listener
  and furniture, with five scenes (studio, living room, concert hall,
  cathedral, open field).
- Early reflections come from a room solver: image sources to third order,
  furniture bounces, four bands, ISO air absorption. The tail is ray traced
  on the CPU or on Vulkan ray queries. The direct sound goes through a head
  measured from the HUTUBS set.
- Import an OBJ room model. Each channel has its own level, room send and
  width. Seats: surround ring, 5.1 by instrument, and more. It can also play
  the finished mix through two virtual loudspeakers.
- Listening tests run live on the page (a loop, an arpeggio, a channel tour,
  a 5.1 test), and room changes are heard while they play.

### MIDI files

- Open **.xz, .gz, .zst, .zip and .7z** MIDIs directly, nested up to four
  layers, without extracting them. Tracks go into a deduplicated chunk store,
  so DYHTM Community Merge (35 MB .xz, 6.6 GB MIDI) loads in 9.4 s and keeps
  960 MB.
- Corrupt compressed files fail instead of loading with wrong notes.

### Audio output

- **Change the output live**: backend, device, buffer size, sample rate and
  ASIO output pair restart the output in place. Voices, SoundFonts and MIDI
  state stay as they are.
- **One thread owns every ASIO driver**, so hardware drivers no longer crash
  or refuse to open when a player reopens the synth from another thread.
  Resets, rate changes and hung drivers recover on that thread.
- The Output page lists every buffer size an ASIO driver accepts (down to
  8 frames) and its output pairs.
- **Mono output** (`audio.mono_downmix`).

### Renderer and performance

- **Lean path for tiny blocks** (on by default, `synth.lean_voices`): quiet
  voices render eight to a vector at 8–64-frame blocks, so 32k voices at
  8 frames are possible. Bit-identical.
- **Staged note launches** switch on by themselves for pools of 1024 voices
  or more (`voices.launch_staging_auto`). 25–30% faster on extreme Black
  MIDI, bit-identical.
- AVX2 kernels: a 32.32 fixed-point voice cursor; envelope gains for eight
  voices from one vector chain; filter state kept in registers; pitch bends
  stepped inside the kernel, and volume/pan applied as a per-channel gain
  curve, instead of cutting spans; filtered attack/decay voices eight to a
  vector.
- Plan and stealing: lazy same-frame launches; deferred ghost copies; steal
  tree repairs that stop early; reject checks before region setup; prefetched
  retirements; nested note-off that stops at the newest generation.
- A GM reset with nothing launched since the last one no longer wipes every
  voice array, which stalled files that reset on every track.
- The Hilbert pair store is built only when phase rotation needs it (Arachno
  loads in 0.07 s instead of 4.2 s).

### Offline rendering

- **Per-track renders** (`--stems separate|merge|both`, `--tracks A,B`),
  each in its own folder; stems share one opened MIDI.
- `--shards`, `--full-velocity` and `--max-seconds`. Sharded renders read
  the next block while the shards render the current one.
- Offline sessions take a SoundFont stack, with entries limited to a bank or
  program.
- **Release bus** (experimental, off by default): short notes' release tails
  rendered as one convolution per key instead of as voices. A checkbox on the
  Render to file page, or `--release-bus`. It can be faster at very high
  voice limits but uses more memory, and it can sound slightly different.
- A uniform half-rate engine for the offline tools (`--uniform-half-rate`).

### New options (all off unless noted)

Render time cap (keeps each block under a share of its time by dropping quiet
voices and new notes) · bulk note admission · sampled voice stealing (after
SSV2) · drop instant-steal blips · half-rate voices for steady, dull voices ·
nested note-off pairing (a short note inside a long one on the same key no
longer ends the long one) · keep the engine loaded between programs.

The Configurator has a new **Experimental** page for the riskier ones.

### Configurator

- The Performance and Experimental pages use compact rows with one-line
  descriptions. Shortcuts are grouped as Free / Costs a little sound /
  Costs exactness.
- Talks to the engine through SVMSAPI (remote attach), on Windows and Linux.
- The minimum window size follows the UI size.

### Sound

- **CC7 and CC11 follow the squared GM volume curve** (`quality.volume_curve`,
  default `gm`). Channels below full volume were several dB too loud before.
- CC74/71/73/72 and GS NRPN cutoff, resonance, attack and release at note
  launch.
- More SFZ opcodes: `<master>`, `#define`, `fil_veltrack`/`fil_keytrack`,
  pitch LFO, sends.
- Multi-SoundFont stacks: an SFZ no longer answers every program, and
  channels can be pinned to a SoundFont.

### Changed behaviour

- The CC7/CC11 curve above changes how mixed channels balance.
- Reset All Controllers (CC121) keeps channel volume and pan.
- The Fast and Scan steal policies are gone.
- The BASS/BASSMIDI shim (bass.dll and friends, the Kiva/KMC path) is no
  longer built by default (`SVMS_BASS_SHIM`).

### Fixes

- SF2 generators resolve per level, so a preset-level offset no longer
  silences or closes a region.
- Live settings reach every shard, not only the first.
- The Configurator saves reverb on/off, mix and room size again.
- Non-looping attack/decay voices that run off their sample retire; short
  release spans keep their filter; a pool that grows with phase rotation on
  sizes its rotation state.
- A live sample-rate change keeps note timing.
- Offline: long blocks no longer pump on dense material, events in a split
  block keep their frames, and a frame with a huge event burst is no longer
  quadratic.
- The player no longer fails every second song it opens.

### Integrations

- SVMSAPI: live params, telemetry V3, a driver schema, remote attach from
  another process, and `send_short_batch_direct` for players that feed events
  themselves.
- More winmm forwarders (FL Studio 12 imports).

### Build / tooling

- Sources moved from `src/V3` to `src` with synth/render/events/driver/
  frontends/configurator folders, and the big files were split. Build scripts
  are now `build.bat` and `build.sh`.
- `svms_v3_midi_song` and `svms_policy_lab` for testing steal policies by ear.

## 0.11.0 (2026-10-17) — 131 commits since v3-0.10 (2026-09-09)

A new Configurator, a single renderer, and a lot of Black MIDI performance work.

### Configurator, rewritten

- **New look and shell.** Every page was rebuilt: Home, Performance, Sound,
  Effects, Output, MIDI, Render to file, Record, Diagnostics and Settings.
  Geist fonts are embedded, controls spring and ease (Motion: Full / Calm /
  Off), and one settings table drives search, the restart marks (↻), the
  save bar and the sidebar badges.
- **Home**: a render-load gauge that changes colour by tier and catches fire
  past 500 % (can be turned off), plus voice, MIDI and output tiles.
- **Performance**: Accurate / Balanced / Extreme profile cards with Custom
  detection, voice limit with a typed Custom field, shortcuts grouped as
  Free / Costs a little sound / Costs accuracy or timing, an Engine internals
  section, and a render-threads slider.
- **Sound**: one SoundFont list (drop .sf2/.sfz on the window, drag to
  reorder), a velocity curve with a live response graph, voice character with
  a description per mode, tuning, and bank/preset routes.
- **Settings**: UI size (75–175 %), themed colour picker, a welcome tour on
  first launch, and the Rack look kept as an alternative theme.
- **Render to file** now matches the live sound: reverb, velocity curve,
  pan law, interpolation and render backend come from the shared config, and
  the tab passes its unsaved settings to the renderer.
- Controls a driver can't change live are named as such instead of retried.

### Renderer / performance

- **One renderer.** The dense planner and the span renderer are gone. The
  whole-voice renderer is the only path and a plan can no longer refuse a
  block. It now also covers vibrato, phase rotation, note merging and
  decimation.
- **Voice decimation** (opt-in): above 10k/25k/50k/150k active voices the
  quietest voices stop mixing. It can rank by actual level instead of
  velocity, and optionally cull tails that stay muted for 5 blocks.
- **Eight-voices-per-vector filter**: the SF2 low-pass was about 75 % of a
  live voice; the new kernel is bit-identical per voice.
- **AVX2**: one-shot kernels (pianos, plucks) went from scalar fallback to
  vectorized (prerender 10.6× → 21.3× realtime), exact kernel trims, an
  opt-in fast chunk math mode, and exact phase rotation on the AVX2 chunk
  kernels.
- **Event pipeline**: opt-in single-producer ingest ring, batched ingress for
  mixed events, bend collapse, lazy queue storage, and workers no longer share
  hot counter cache lines.
- **Plan loop** trims: O(1) release-op drop, slimmer ghost copies,
  same-frame note batching, segment batching.
- **Key-sharded engine** (opt-in, `synth.shards`): the voice pool and event
  stream split across N independent cores. The voice limit is a total divided
  across shards, and the cap scales to 524,288 × shards.

### New options (all off unless noted)

Exact note merge · note-on re-excite (keeps the rhythm of merged repeats) ·
minimum note length · steal reject · bend collapse · fast chunk math ·
decimation by level · cull muted tails · per-MIDI-channel limiter (16
zero-latency buses).

**Changed defaults:** the retire floor is now −55 dB and decimation (when on)
ranks by level. A saved config keeps its own values. Both were chosen in
listening tests.

### Instruments and tuning

- **SFZ instruments**, including `#include`, alongside SF2, with filtering for
  both formats.
- **256-key** and **31-EDO** support.
- Retire floor now actually governs real SF2 release tails (it did nothing for
  them before).

### Linux

- Linux **configurator** (SDL2 + OpenGL3) driving the driver over a new
  **Control API v1** (self-describing NDJSON over a Unix socket).
- The Linux realtime loop renders each block in one batched call, falls back
  to `gm.sf2` when no SoundFont is configured, and the config module is
  portable (XDG paths).

### Integrations

- **BASSMIDI shim** now serves Kiva: full BASS/BASSMIDI export surface, real
  event-type table, partial-read decode streams, and offline sessions through
  the production renderer (0.08× → 10× realtime on chopped-notes).
- `midiOutGetID`/`midiInGetID` exported so Domino loads our winmm; a
  nested-backend guard stops an SVMS plugin inside another host from looping.
- Per-callback trace ring on the native API; Record and Render pages in the
  configurator.

### Fixes

- Releasing-voice counter underflow when a voice released and retired in one
  block; loop-wrap overflow into short spans; per-voice phase rotation made
  exactly analytic; the 131072-event block cap only limits late events;
  per-channel limiter clicks and a live-flush bug.
- Configurator: velocity knobs overflowing at narrow widths, overlapping
  render-time text, tile flicker at fractional scales, and the live voice
  limit giving every shard the full count.

### Build / tooling

- The engine compiles once for winmm.dll and SVMSAPI.dll, with a precompiled
  driver header and CI compiler caches. SVMSDriver.cpp was split by area.

## 0.10.0 (2026-09-09) — 127 commits since v3-0.8 (2026-08-27)

0.9 skipped. Not 1.0 — the software isn't finished and never will be.

### Renderer / performance

- **Per-voice whole-block renderer** — the largest change of the cycle. Note
  blocks render as one exact-frame plan per voice: launches dispatch through
  the production path, releases defer to block end, displaced victims render
  in-band as ghosts from their exact pre-steal state. Then extended to carry
  the lifecycle controllers (64/66/120/123) and the row-mutating CCs
  (pitch bend, 0/32/6/38, 7/10/11, 96/97, 121, program change, rhythm part,
  master SysEx) — CC-bearing Black MIDI material went from ~3.7 to ~0.5
  cycles per voice-sample (6–7×).
- **i16 sample store** — half the cache footprint, exact ×(1/32768) on-load
  conversion.
- **AVX2 kernels**: transient-loop envelope kernel, voice-batched short-span
  kernels (8 voices/lane), parallel transient/release spans on the worker
  pool, wrap-free render chunks, region-grouped voice order, next-chunk
  sample prefetch.
- **Dense planner**: touched/untouched tiles, indexed event marking, adaptive
  stand-down gate, touched-voice buckets through class kernels,
  grown-capacity storage, unified gate.
- **Event pipeline**: power-of-two-masked MPSC ring with consumer prefetch,
  guarded compiler wake, same-key note-off compaction, bounded per-block
  admission, exclusive-block direct dispatch, invariant-TSC producer
  timestamps (producer ≈ 215M events/s, compiler ≈ 93M events/s).
- **Steal machinery**: batched candidate selection for launch groups,
  volatile heap rebuilt once per block, prefetching. New experimental
  Fast-cursor (O(1)) and Scan (SIMD window) policies — Quality remains the
  recommended one.
- Configurable voice retire floor (dB slider, live).

### Phase rotation

- Rotation moved from post-mix to per-voice at note dispatch.
- Modes 1/2/4 (Analytic/Sweep/Random) now use the **exact analytic Hilbert
  pair**: an i16 companion store precomputed per soundfont sample at load
  (FFT-based, matching the reference offline synth), `y = x·cosθ − x̂·sinθ`.
  Allpass splitter remains as fallback when the bundle carries no pair;
  Coherent mode 0 stays bit-identical.

### Audio backends

- **ASIO output** (optional build): driver picker in the configurator,
  reset/format-change handling with live adoption, silent-output fixes
  (proper deinterleave, float64/int24), reopen backoff, on-the-fly buffer
  size stress test.
- Configurator: WASAPI/ASIO backend selector.

### SVMS-API / integrations

- **SVMSAPI.dll is a universal synth router**: its event pipeline terminates
  in a pluggable sink — in-process engine (default), external SVMS-API DLL,
  external KDMAPI DLL, WinMM MIDI-out device, or auto-detect
  (SVMSBackend_GetInterface → KDMAPI exports → midiOut*).
- **SVMSAPI.h single-header integration** (drag-n-drop like OmniMIDI.h):
  client binders + the third-party backend contract; native API runtime
  commands and Telemetry v2; full docs in `src/V3/include/README.md`.
- Standalone SVMSAPI.dll target with its own export surface; KDMAPI facade
  aligned with the canonical OmniMIDI contract.
- **BASS/BASSMIDI prerender shim**: bass.dll (full alias + BASS/BASSMIDI
  exports) + bassmidi.dll forwarder; decode streams are offline sessions —
  real-time vs offline bisecting for playback artifacts.
- **svms_player**: synth discovery, KDMAPI/WinMM backends, ImGui GUI,
  runtime synth switching, in-GUI song open, NPS + MIDI-polyphony graphs,
  persistent song mapping with resume.

### Opt-in features (all default off)

Per-key voice cap · hybrid P/E-core thread affinity · compiler-side CC
collapse · block-granular dispatch ("OmniMIDI mode") · ghost budget ·
large-page pool backing · unbounded render (no recovery jump, no admission
cap) · Kiva-rule lateness shedding for external backends.

### GPU (experimental)

- D3D11 compute synthesis backend (proof spike −132.8 dB vs CPU reference),
  integrated into the offline and standalone renderers.

### Fixes

- Whole-voice renderer crash class (uninitialized retire counts — the live
  CC120/CC123 freeze), stale deferred-release overflow hang, span-worker
  class race, dense wrap guard, rotation stuck voices, steal-policy
  live-switch race (parks to the audio thread), i16 load normalization,
  configured render backend being dead code.
- VEH crash reporter with symbolized stacks + DLL self-pin against
  mid-render FreeLibrary; hostile-exit test suite.
- Linux/MinGW builds repaired: POSIX worker pool, GCC compile guards.

### Tooling / tests

- `svms_v3_midi_song` real-SMF playback gate (offline silent default,
  optional audible realtime) with hang watchdog and dispatch-phase cycle
  profiler; per-class voice census; long-span AVX2 differential;
  live-signature bench workload (`chopped-notes`); ASIO reopen stress test;
  ref numbers refreshed in the reference docs.

## Older versions

v3-0.8 and earlier predate this changelog; see the git log.
