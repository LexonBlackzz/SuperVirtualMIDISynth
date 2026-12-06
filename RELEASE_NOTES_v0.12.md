GPU rendering, a 3D stage, compressed MIDIs and live audio output changes.

### New

- **GPU render stage** (experimental, off): OpenGL 4.3, Vulkan or CUDA
  renders steady voices and release tails. It works live, offline and per
  shard, and the monitors show its share.
- **3D Stage** page (off): put the 16 channels and yourself in a room, or
  import an OBJ model. Ray-traced tail, measured-head direct sound, and
  listening tests you hear while you edit.
- **Compressed MIDIs**: open .xz, .gz, .zst, .zip and .7z files without
  extracting them. DYHTM Community Merge (35 MB .xz, 6.6 GB MIDI) loads in
  9.4 s.
- **Live audio output**: change backend, device, buffer, sample rate or ASIO
  outputs without restarting the synth. The Output page lists every buffer
  size your ASIO driver takes.
- **Offline**: per-track stems, `--shards`, SoundFont stacks per session,
  and an experimental release bus.
- **Experimental** Configurator page.
- New options, off unless you turn them on: render time cap, bulk note
  admission, sampled voice stealing (after SSV2), drop instant-steal blips,
  half-rate voices, nested note-off pairing, mono output, keep the engine
  loaded, large render blocks (the WASAPI buffer size sets the block size).
- CC74/71/73/72 and GS NRPN filter and envelope edits; more SFZ opcodes.

### Faster

- Tiny ASIO blocks: quiet voices render eight to a vector, so 32k voices
  at 8 frames work. On by default and bit-identical.
- Staged note launches turn on for pools of 1024 voices and up: 25-30%
  faster on extreme Black MIDI, same sound.
- Bends, volume and pan no longer split voice spans, and the voice filter
  stays in registers.
- Files that send a GM reset on every track no longer stall.

### Changed

- CC7 and CC11 follow the GM volume curve. Channels below full volume were
  several dB too loud.
- Reset All Controllers keeps channel volume and pan.
- The default build leaves out the BASS/BASSMIDI shim (`SVMS_BASS_SHIM`).
- The Performance and Experimental pages use compact rows with one-line
  text.

### Fixed

- SF2 preset offsets silenced or closed some regions.
- With shards on, live settings changed only the first shard.
- ASIO drivers crashed when a player reopened the synth from another thread.
- The Configurator dropped reverb on/off, mix and room size on save.
- Dense offline renders pumped.
- The player failed every second song it opened.
