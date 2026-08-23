# Changelog

Notable changes to JamN, newest first. Format follows
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/), except versioning:
`MAJOR.MINOR` only, no patch number. This project has no CI and cuts
releases by hand rather than continuously, so the thing a patch number
usually buys - "bugfix only, safe to upgrade blindly" - doesn't apply here;
every release, fix or feature alike, bumps the minor. `1.0` is reserved for
whenever the wire protocol and module APIs actually stabilize.

This file is the counterpart to the maintainer's backlog, which is private
(see `AGENTS.md`'s "Where the design reasoning lives"). A task is deleted
from that backlog when it is done rather than being rewritten as a "landed"
note, so this is where completed work is recorded and stays recorded.

What belongs here: changes someone using or building JamN would notice.
New instruments, protocol changes, build or dependency changes, fixed bugs,
anything that changes how the app behaves or how you compile it.

What does not: routine scaffolding, doc tweaks, refactors with no observable
effect, and work in progress. Git history already covers those, and a
changelog padded with them stops being read.

Protocol changes get an entry every time, including the `proto_major` /
`proto_minor` numbers involved, because peers on different versions have to
be diagnosable from this file alone.

Each entry is one or two lines: what changed, for a human skimming the
file. Verification detail and rationale belong in the commit itself (git
history already keeps it); if an entry would otherwise restate a doc's
content, link the doc instead of summarizing it.

## [Unreleased]

## [0.4] - 2026-08-23

### Added

- A `Timing` button in the window opens a per-peer diagnostics panel: the
  p99 transit each peer is seeing, the playout delay the jitter buffer is
  paying for it, the clock offset, and the inbound queue and drop counts.
  Hidden by default, and the window grows only while it is open. With no
  working audio device it says so rather than showing zeroes, since the
  numbers come from the audio callback and there is none.

- `jamn_app --headless` gained `--device-blip`, which plays the startup blip
  through the audio device rather than only through the offline render, and
  `--device-frames <n>`, which ends the run once the device has delivered
  that many frames instead of after `--device-ms`. Together they make a
  device's output comparable against the same signal rendered offline, which
  is how the build now checks that audio reaching a real device is correct
  without anyone listening to it. Neither flag changes a run that does not
  pass them.
- The host now appears in every client's session strip, labelled `Host`
  rather than numbered like a peer. It was previously invisible there: the
  roster is keyed by transport link and a host has no link to itself, so it
  had no entry to announce and a client could never name the machine it was
  joined to. Protocol: `peer_id` 1 is now reserved for the host and clients
  are assigned from 2 upward; the host announces itself over the existing
  `PeerJoined` (type 13). Additive - still `proto_major` 1, `proto_minor`
  0, no byte of the wire format changed. Joined to a host built before
  this, a client sees no `Host` row and may label an ordinary client as the
  host; the effect is cosmetic and nothing behavioural depends on it.
- The window now has a session strip: who is in the room, and an address
  field to join one without restarting with `--connect`. A join that is
  refused raises a dialog naming both protocol versions when the host said
  which, and admits it does not know when the host did not; one that goes
  unanswered says so after eight seconds. Hosting is still `--listen`, and
  a run may join once - a failed attempt needs a restart.
- Peers now complete a real join handshake instead of only opening a
  socket. A client sends its `Join` on connect and the host answers with
  the assigned `peer_id` and negotiated minor; arrivals and departures are
  broadcast, so every peer sees the whole room rather than only the host.
  A refused client is told the host's protocol major and can say which
  side is out of date. Protocol: `SessionConfig` (type 3) grew `peer_id`
  and `negotiated_minor`, and `PeerJoined` (type 13) is new. Both are
  additive - still `proto_major` 1, `proto_minor` 0, and an older peer
  skips what it does not recognise.
- Computer-keyboard note input on Linux: two rows of the keyboard play
  two octaves, keyed on physical key position so the layout is the same
  on any configured text layout. Six-key rollover, auto-repeat filtered,
  and every held key released if the window loses focus. Capture is
  window-focused, never a global hook, so no input-monitoring privilege
  is requested. Windows and macOS have no backend yet - those builds
  keep the on-screen piano and lose nothing else.

### Fixed

- A ping's outgoing timestamp was stamped before the packet actually left the
  box - it queued at send time but only reached the wire on the *next* poll,
  a whole poll period late - which biased every peer's clock offset estimate
  by a constant, roughly half a poll period. Notes were also queued a poll
  period later than necessary for the same reason. Both now flush
  immediately. p99 clock-offset error on a one-box loopback reading roughly
  halves at every poll interval measured. See `docs/CLOCK.md`.

- A peer joining from a machine that had been up longer than yours could go
  silent for the rest of the session, taking your own notes with it. Their
  first notes arrive before the two clocks have compared themselves even once,
  and were scheduled at a time hours away that never came - permanently
  occupying a queue every peer and your own playing shares. A lossy moment at
  the wrong instant filled it outright. Those notes now sound immediately
  instead, and nothing is scheduled further ahead than a second. See
  `docs/CLOCK.md`.

- A peer who grew extra playout delay from a late note, then stopped playing,
  used to keep whatever delay they had grown indefinitely - it only came down
  while their notes kept arriving. It now comes down at the same rate (one
  millisecond every two seconds) whether or not they are still playing, so a
  quiet peer no longer freezes their own inflated delay in place. See
  `docs/CLOCK.md`.

- A peer whose clock jumped - a laptop waking from sleep, a host restarting -
  could cost everyone else up to 200ms of extra playout delay on that peer for
  several minutes, or for as long as they stayed quiet afterwards. The delay
  each peer is given is sized from how long their notes have been taking to
  arrive, and those measurements are taken against the clock offset the jump
  invalidates. They are now discarded along with the notes already queued, so
  the delay is re-learned from what the link is actually doing. See
  `docs/CLOCK.md`.

- A player who started playing the moment they joined could cost everyone
  else up to 200ms of extra playout delay on that player for the next several
  minutes - heard by the rest of the room rather than by them, and by nobody
  as anything they could fix. Their first notes cross before the clocks have
  exchanged a single round trip, so how long those notes took to arrive comes
  out wrong by the whole difference between the two machines, and the delay
  each peer is given is sized from that measurement. It is now discarded the
  first time that player's clock locks, on the same mechanism a clock jump
  already used. See `docs/CLOCK.md`.

- A player who rejoined a session could have notes played for them that they
  never played - the previous occupant's, left queued when they left. Notes
  already received but not yet played were matched to a player by their link
  id, and a rejoin can be handed the same id back, so the leftovers were
  taken for the new arrival's. Each queued note now records which occupancy
  of the slot sent it, and the ones that outlived their sender are discarded.

- A peer who left and rejoined quickly enough could leave their instrument
  ringing with no way to stop it. Departures were noticed by comparing each
  slot's occupant against the previous audio block's, so a peer who left and
  returned to the same slot inside one block looked like they had never gone
  - skipping the note-offs, the queue flush and the scheduler release they
  were owed. Slots now carry an occupancy counter alongside the id, which
  changes even when the id does not.

- A `--headless` run whose host quit reported that the join handshake never
  completed, sending anyone reading the output after a join bug that was not
  there. The session layer had no way to say "the host left after we joined"
  - the window worked around it by remembering that it had once been joined,
  and the headless path, having no such workaround, guessed wrong. Both now
  read one value from the session layer. The window's wording is unchanged.

- A player rejoining was penalised by whoever left before them. The
  scheduler released none of a departed peer's per-peer state, and link ids
  are recycled on reconnect, so the next occupant of an id played against
  the previous one's learned playout target - inheriting a bad link's ~40ms
  delay for the ~40 seconds it takes to decay, or a fast one's small target,
  which late-drops a genuinely slower player's opening notes. The stale
  `state_rev` came with it, either skipping the hold that stops a note
  sounding under the wrong parameters or holding every event for the full
  100ms. Same shape as the dedupe bug below and reachable the same way, on
  the second connection to touch any slot.
- The second peer to occupy a transport link lost its opening notes. Dedupe
  state was never released when a link went down, and link ids are recycled
  on reconnect, so a joiner numbering its `event_seq` from 0 had those
  events discarded as repeats of the previous occupant's. Reachable on the
  second connection to touch any slot, so ordinary join/leave churn in a
  2-6 friend session hit it. See `docs/PROTOCOL.md`'s dedupe section for
  the lifetime guarantee this now upholds.
- A refused peer was never told *why*: the host's `Leave` naming the cause
  was queued and then destroyed by the disconnect on the next line, so a
  protocol-version mismatch arrived as "the host did not say why". A
  disconnect now sends what is already queued before tearing the link
  down. Only visible over a real socket - the simulated transport used by
  most tests delivered the packet.
- An accepted peer was never told the `peer_id` the host had assigned it,
  so it went on sending `peer_id` 0 and the host dropped every control
  packet it sent. Note traffic rides a different channel and was
  unaffected, which is why a session looked and sounded correct while
  this was true.

## [0.3] - 2026-08-16

### Added

- A player now hears their own notes. Local input is scheduled at zero
  added delay (`docs/CLOCK.md`, non-negotiable) and rendered through its
  own instrument outside `PeerMixer`, so no peer's mute, solo or volume
  can silence a player to themselves. The window's button plays through
  that path, and works with no session at all.
- An on-screen piano in the window: click a key to play it, drag across
  the keys to glide. Two octaves from C3, and its notes go to peers and
  to local monitoring by the same route a typed note will.
- A Panic button, also bound to Escape: discards everything queued and
  silences every instrument, local and per-peer, at the next audio
  block. One-shot, not a mute - notes arriving after it play normally.
  The key binding matters because with one mouse you cannot hold a note
  and click the button at the same time.

### Fixed

- Notes could sound forever if several were played inside one audio
  block - dragging fast across the on-screen piano was enough. Events
  scheduled in one block share a deadline, and the scheduler's heap was
  ordered on deadline alone, so a note-off could be delivered before its
  own note-on. Ties now break on arrival order.

## [0.2] - 2026-08-15

### Added

- Phase 0.5a's sim/clock/protocol/scheduler timing core lands headless -
  no user-visible behavior change yet, since nothing consumes it through
  the GUI until 0.5b. `jamn_proto` (`proto_major = 1`, `proto_minor = 0`
  established for the first time - `docs/adr/0001-protocol-v0-1.md`):
  `PacketHeader`, TLV framing, the message-type table, `NoteEvent`/
  `NoteBurst`/`Hello`/`SessionConfig`/`InstrumentAssign`, golden vectors,
  a fuzz-replay corpus, join authentication. `jamn_net`: `ITransport` and
  `SimTransport`, a deterministic in-process network simulator (delay,
  jitter, loss, duplication, seeded). `jamn_engine`: `ClockSync`,
  `JitterBuffer`, `EventScheduler` (with a runtime-swappable live/
  bar-synced resolver seam), K=3 burst redundancy, and receiver-side
  dedupe. A six-node, 10-virtual-minute sim acceptance suite and a
  virtual-time 30-minute clock-accuracy check (`docs/CLOCK.md`,
  `docs/PROTOCOL.md`) back all of it; `jamn_bench` gained an
  `event-scheduler` throughput backend.
- The timing core reaches a real socket. `jamn_net` gains `EnetTransport`,
  one UDP socket and one port with `docs/PROTOCOL.md`'s channel table mapped
  onto ENet's packet flags, behind a widened `ITransport` (`Poll`, peer
  connect/disconnect events, `Disconnect`). ENet is linked for the first
  time, so the build now has a `third_party/enet/` license record and a
  third ctest label, `net`, wired into both gate scripts - real-socket
  tests cannot carry `fast`, which must stay identical under `core-only`
  and the full build.
- `ClockPing` (10) and `ClockPong` (11) go from reserved to built in
  `jamn_proto`, with golden vectors. No `proto_major`/`proto_minor` change:
  still `1` / `0`, since rule 5 reserved these values precisely so filling
  them in needs no bump. `tools/check_protocol_doc.py` now also diffs the
  message table's Status column, so a built message cannot keep reading
  `Reserved` in the doc.
- `jamn_session` stops being a stub: a fixed-capacity `Roster` with an
  explicit per-peer state machine (handshaking -> joined -> leaving), and a
  `SessionHost` that decides who is allowed in - constant-time passphrase
  comparison, a `proto_major` mismatch refused with a human-readable reason,
  a `proto_minor` mismatch negotiated down. Tested headless; no GUI consumes
  it yet.
- `Leave` (2) goes from reserved to built, with a golden vector and a
  `{voluntary, kicked, timed out}` reason. Still `proto_major` 1 /
  `proto_minor` 0. An unrecognised reason decodes as voluntary rather than
  failing, per rule 2 - refusing to decode would strand the departed peer's
  roster slot.
- `jamn_dsp` gains an `IInstrument` seam and `TestToneInstrument`, a
  polyphonic sine instrument with a fixed voice pool and defined voice
  stealing. `BlipVoice` is monophonic with no pitch and no note-off, so
  until now a remote peer's note had nothing that could turn it into sound.
- Per-peer volume, mute and solo. `jamn_dsp` gains `Strip` and `PeerMixer`,
  a fixed array of one strip per peer summed into the master gain - see
  `docs/ARCHITECTURE.md` for where it sits in the signal path. Nothing
  assigns peers to strips yet.
- A master limiter. `MasterBus` now holds the summed mix to 0dBFS with a
  peak envelope behind a hard ceiling - no lookahead, because
  `docs/CLOCK.md` forbids delaying a player's own monitoring. See
  `docs/ARCHITECTURE.md`.
- `jamn_app --bench-json <path>` writes the run's audio-device reading as a
  `jamn_bench` row, from both `--headless` and the GUI. Real-device numbers
  were previously only ever printed as text, while `jamn_bench` - which owns
  the JSON schema - cannot open a device at all.
- The bench schema gains the fields a real device measures:
  `callback_interval_us`, `device_starts`, `frames`, `span_us`,
  `delivered_rate_hz` and `configured_buffer_depth_samples`. Existing rows
  are unchanged and carry -1 in all of them.
- The run loop gets a production owner. `jamn_engine` gains `PeerRuntime`,
  which owns the net thread - transport polling, the clock ping cadence and
  its pong replies, burst assembly and broadcast, and receive -> dedupe -
  and `NoteCrossing`, one `SpscRing` lane per peer, which is the single
  place a received note crosses to the audio thread. The six-node
  acceptance suite now drives the runtime instead of reimplementing it.
- A two-process acceptance run over real sockets: one host, one client,
  real ENet on 127.0.0.1, notes exchanged with zero stuck notes, under the
  `net` label. Its verdict lives in the peers' exit codes, since what it
  proves is two processes sharing no memory agreeing.
- The net thread actually runs in the app. `jamn_engine` gains `NetThread`,
  which drives `PeerRuntime::Service` on an absolute 250us schedule and
  reports the interval it achieved rather than the one it asked for; the
  cadence matters because clock-offset error tracks it roughly 1:1 (see
  `docs/CLOCK.md`).
- `jamn_app` gains `--listen <port>` and `--connect <host:port>`, so the
  shipping binary can host or join a session. With `--headless` it also
  takes `--net-ms <n>` and scores the session in its exit code, which is
  what a new `net`-labelled two-process case asserts on.
- `jamn_app` gains `--list-devices`, and `--headless` gains `--device` to
  pick one - needed for Phase 0's latency criterion, which wants ALSA
  `default` and `hw:X,Y` measured separately. Every block-timing reading
  now names the device it came from. The GUI picks its output device too,
  so two instances can use different cards.
- `jamn_app --headless` gains `--device-ms`, `--block-size` and
  `--sample-rate`, so a device can be held open for a soak and asked for a
  specific block size. Long holds report progress and still print their
  reading if interrupted.
- The blip button also sends a note to peers, so a remote note can be
  heard before the real input path exists.
- `jamn_bench` gains a `loopback-clock` backend and a
  `clock_offset_p99_us` field, measuring peer clock offset where the true
  answer is exactly zero. Run it with
  `--backend loopback-clock --duration-seconds N`.
- Clock 2 exists. `jamn_engine` gains `AudioClock`, a second-order DLL that
  measures the audio device's real sample rate against the steady clock
  instead of trusting the rate the driver reports (see `docs/CLOCK.md`).
  Nothing schedules through it yet.
- The audio callback now measures itself. `JuceAudioDevice::TakeBlockTiming`
  reports the cumulative sample count, the callback-entry times and their
  interval spread once the device is closed, and `jamn_app` prints it on
  both the `--headless` and GUI paths.
- The block-timing stats line now says whether Clock 2 has converged,
  since a short session's estimate looks equally plausible converged or
  not - the reading is meaningless until it does.
- A failed device open now says whether it was a name miss or a real open
  failure, instead of one undifferentiated error.
- A remote peer's notes reach the speakers. `jamn_engine` gains
  `AudioRuntime`, the audio thread's counterpart to `PeerRuntime`: it
  drains the note crossing at block start, converts each note out of the
  sender's timebase, schedules it, and hands back what is due. `jamn_app`
  gives each peer strip a `TestToneInstrument` and plays them. Placement is
  quantised to one audio block for now.
- `EventScheduler::FlushPeer` discards a peer's queued notes and emits an
  all-notes-off in their place, which is what a clock re-lock now costs -
  see `docs/CLOCK.md` on why a stuck note is worse than a dropped one.

### Fixed

- The first remote note of a session is no longer dropped. The playout
  target now has a floor of one audio block period, because the audio
  thread checks deadlines once per block and a 3ms target under an 11.6ms
  block made the first note late on arrival through no fault of the
  network. Found on real hardware; it cost exactly one note per session.
- Closing the window could use a destroyed `PeerRuntime`. The audio
  callback began borrowing it when remote notes started being played, but
  shutdown still destroyed it before closing the device.
- `jamn_app` no longer refuses to start a second time. Running a host and
  a client on one box is how a session is tested without a second machine,
  and JUCE's single-instance default made the second process quit before
  opening anything.
- A note's timestamp no longer shifts later when a burst is lost. Each of
  an event's four K=3 copies rides a burst with a different
  `base_t_session_us`, and `dt_us` was copied verbatim rather than
  re-derived - so whichever copy arrived first decided the instant, and a
  lost original moved it by one burst period. No wire-format change:
  `dt_us` simply carries a correct value now where it was always zero
  before. Still `proto_major` 1 / `proto_minor` 0.
- Device selection now asks for an output device only, so a card's capture
  side can no longer fail the open.

### Changed

- Gain ramps now reach their target. `MasterBus` and `Strip` share one
  time constant and one snap rule (`gain_ramp.h`); previously each kept its
  own copy, and both stalled about 2.1e-5 short when ramping up, because
  the per-sample increment fell below half a float ULP and the old
  absolute-epsilon snap could never fire. Inaudible at -93dB, but it made
  an exact target unreachable.
- The per-peer mix component is named `PeerMixer` and lives in `jamn_dsp`
  beside `Strip`/`MasterBus`. `docs/MODULE_OWNERSHIP.md` previously called
  it `MixerGraph` and put it in `jamn_engine`, which contradicted both the
  module split and the standing rule that the signal path must never become
  a graph.
- `SimTransport` honours the channel contract it previously ignored:
  `kControl` and `kBulk` never lose, reorder or duplicate, while `kRealtime`
  keeps the existing loss/jitter/duplication model. Without this, a control
  message over a lossy simulated link behaved differently than it does over
  a real one.
- The block-timing line now reports the driver's real output latency
  (`period_size * (periods - 1)` at the device's own rate/block size)
  rather than calling it a measured latency - it's a configured buffer
  depth JUCE's ALSA backend guesses at, not a round-trip measurement.

## [0.1] - 2026-08-10

### Added

- Architecture docs under `docs/`: `ARCHITECTURE.md`, `MODULE_OWNERSHIP.md`,
  `RT_RULES.md`, `PROTOCOL.md`, `CLOCK.md`, and `docs/adr/README.md` for the
  ADR format. `AGENTS.md`'s Modules/Real-time/Protocol sections now just
  point at them.
- Phase 0's window: `jamn_app` opens with a button (plays a blip) and a
  slider (drives master gain), backed by a real JUCE audio device
  (`jamn_platform`'s `JuceAudioDevice`).
- `jamn_app --headless` runs the real signal path with no window or device
  requirement; `--headless --out <path>` dumps it as raw PCM.
- `jamn_dsp` is real: `MasterBus` (ramped gain), `BlipVoice` (a synthesised
  blip) and `JamAudio` (Phase 0's signal chain), covered by RT-safety-checked
  tests.
- Licensed MIT (`LICENSE`); every dependency's license is tracked in
  `docs/LICENSES.md`.
- Repo is owned and published by the `Underground-JamN` GitHub org, recorded
  in `LICENSE` and `docs/LICENSES.md`.
- `build_and_test_linuxmac.sh`/`.bat`: the one command to run between
  changes. Added a `windows-msvc` preset and a shared
  `tools/check_module_boundaries.py`.
- `linux-asan`/`linux-tsan` presets (core-only scope) - found and fixed two
  real allocation bugs along the way.

### Changed

- `ctest -L fast` is JUCE-free again and identical across every preset;
  `jamn_app_smoke` moved from the `fast` label to `app`.
- This project has no CI, and none is planned. `build_and_test_linuxmac.sh`/
  `.bat`, run manually, are the entire verification gate.
