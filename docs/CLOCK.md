# Clock and timebase

## Status: built, with Clock 2 read off real hardware once

Everything on this page is built: the three time types, `ClockSync`
(Clock 1) and the one-scheduler-two-resolvers design as of Phase 0.5a,
`AudioClock` (Clock 2) since. All of it is real, tested code in
`jamn_core` and `jamn_engine`, and most of it has been exercised in
virtual or synthetic time. Two parts have gone further. Clock 1's
exchange runs over a real ENet socket rather than `SimTransport`. And
Clock 2 has been driven by a real audio device, where it reported a
materially tighter rate estimate than a crude two-point measurement of
the same device - the DLL doing the job it exists for. That reading was
taken on one machine, once, so it is evidence the model works and not a
claim about behaviour across devices.

What has **not** been read on hardware is the structured block-timing
line. `modules/jamn_platform/src/juce_audio_device.cpp`'s real-time
callback accumulates the `(cumulative samples, steady-clock time at
callback entry)` pair Clock 2 takes as input and reports it through
`JuceAudioDevice::TakeBlockTiming`, but that reporting path is newer
than the reading above and has so far only run against ALSA's userspace
`file` plugin, which free-runs instead of pacing - so it establishes
that the samples are right and says nothing about timing.

**There is no hardware timestamp to use on this platform**, which an
earlier version of this page claimed there was. JUCE's
`juce::AudioIODeviceCallbackContext` is exactly
`{ const uint64_t* hostTimeNs = nullptr; }` in 8.0.9, and only the
CoreAudio backend ever populates it - so on Linux and Windows the
parameter carries nothing, `steady_clock` read at callback entry is the
primary source, and the callback still passes the context to
`juce::ignoreUnused`. It is read in nanoseconds rather than the
microseconds used everywhere else on this page: a block is 2667us at
128 frames and 48kHz, so microsecond rounding would inject roughly
190ppm of quantisation per callback into a rate estimate whose entire
job is resolving drift measured in ppm.

## Three time types, never interchangeable

Built: `modules/jamn_core/include/jamn_core/time_types.h`. Each is a
distinct wrapper type with no implicit conversion to any other, or to
plain `int64_t`, in either direction - enforced by `static_assert`, not
just a comment.

| Type | Unit | Scope |
|---|---|---|
| `SessionTime` | `int64` microseconds since session epoch | shared - the only "when" on the wire |
| `SampleTime` | `int64` samples at the local device rate | local only - peers run different device rates |
| `MusicalTime` | `int64` PPQ ticks at 960 PPQ, absolute and ever-increasing | shared, derived through a tempo map |

Microseconds, specifically - not samples, because peers run different
device rates (44.1/48/96 kHz); not floats, for precision loss and
nondeterminism; not milliseconds, too coarse for a low-single-digit-ms
budget. `MusicalTime` exists as a type today, but nothing produces one
yet - the tempo map it's derived through is Phase 2b scope.

## Clock 1: peer offset

Built: `modules/jamn_engine/include/jamn_engine/clock_sync.h`
(`ClockSync`). NTP-style exchange over the same UDP socket used for
everything else. It ran over `SimTransport` only in 0.5a; the
ENet-backed exchange is real now, and `SimTransport` remains the
headless-test path rather than the only one.

```
rtt    = (t4-t1) - (t3-t2)
offset = ((t2-t1) + (t3-t4)) / 2
```

- **Minimum-RTT selection, not averaging.** The lowest-RTT sample in a
  rolling window is the least contaminated by queueing delay.
  Averaging is worse - one delayed packet drags the mean.
- **Model skew, don't just filter it.** A least-squares fit of offset
  against local time gives a drift rate in ppm. Consumer crystal drift
  is large enough over a long session to dominate everything else if
  left unmodeled.
- **Lock, then slew - never step.** The offset is hard-set once enough
  samples exist, then adjusted by slewing plus feed-forward skew
  correction, never by a step. A step after lock would misfire every
  event already queued against the old offset. An escape hatch exists
  for a large offset error (a laptop sleeping, a host restarting): it
  forces a re-lock, and the re-lock **flushes pending events with
  note-offs for everything currently held** - a stuck note is worse
  than a dropped one. It also **discards that peer's measured transit
  history and the playout target standing on it**, because every one of
  those samples was measured against the offset that just moved and is
  wrong by however far it went. The estimate restarts from the block
  period floor rather than decaying toward the truth: a target grows
  instantly but shrinks by only a millisecond every two seconds, so
  decaying from a wrong value would cost a peer minutes of inflated
  latency rather than an instant reset - about six and a half minutes to
  come down from the 200ms clamp at that rate, whether or not the peer
  keeps playing. (The shrink used to advance only when an event arrived
  for that peer, which made a quiet peer's cost indefinite rather than
  bounded to those six and a half minutes; it is now advanced once per
  audio block regardless, so a quiet peer decays at the same rate an
  active one does - see `JitterBuffer::AdvanceShrinkClock`.)
- **A first lock discards transit history too - the same mechanism on a
  different trigger.** Worth being exact about what lock means, because
  the bullet above is easy to read as "no estimate until lock": the
  estimate tracks min-RTT from the very first folded sample, and lock is
  when it stops being *stepped*, not when it starts existing. But for the
  one round trip before that first sample lands there genuinely is no
  estimate, and a peer's notes convert through zero. Between two real
  machines that error is the whole difference in their uptimes -
  arbitrary in sign and size - and one sample of it in the inflating
  direction pins the playout target at its 200ms clamp for the six and a
  half minutes it takes to shrink back. So a peer's first lock discards
  that peer's measured transit history, exactly as a re-lock does. **Once
  per occupancy, not once per lock flag**: a re-lock resets the sample
  count, so the flag itself reads false again for eight samples
  afterwards, and firing on that edge would throw away history the peer
  had honestly re-earned.
- **In that same window, a peer whose clock is *ahead* has its notes played
  immediately rather than scheduled.** The two directions of that
  arbitrary-sign error are not symmetric. A peer whose clock is behind
  produces a deadline in the past, and the late-drop policy already handles
  it. A peer whose clock is ahead produces one hours in the *future*, which
  nothing removes: the scheduler's heap is fixed-capacity and shared with
  every other peer and with the local player, so enough of them stop the
  player's own notes from sounding, permanently, and a correct clock arriving
  later cannot undo it. `EventScheduler::kMaxScheduleHorizonUs` is the bound
  that catches this - see "One scheduler, two resolvers" below.
- **A re-lock is published after the offset that caused it.** The
  counter the audio thread watches is bumped only once the new offset
  is readable, so a reader that saw a re-lock is guaranteed to be
  converting through the offset it was told about, not the one it
  replaced. Without that ordering, the block that discards the poisoned
  history could refill it from the same stale offset in the same breath.
- **Known-unfixable bias.** The offset estimate is biased by half the
  network path's asymmetry, and no algorithm can remove that bias -
  the information simply is not present in round-trip measurements.
  It is small on a LAN and can be several milliseconds over an
  asymmetric path. The mitigation is a per-peer manual playout-offset
  slider (`ClockSync::SetManualOffsetUs`, clamped to +-50ms), not a
  smarter estimator - built, and still not wired to any UI. A GUI does
  touch this code path now (the diagnostics panel reads per-peer
  timing), so the only thing missing is the control itself: the
  function's only callers today are its own tests. This is written down
  here specifically so nobody spends time trying to algorithmically fix
  something the measurements cannot resolve.
- **An unflushed send was the dominant term, corrected 2026-08-23 - this
  paragraph used to attribute the error to the poll loops' phase
  relationship, and that attribution was wrong.** `EnetTransport::Send`
  only calls `enet_peer_send`, which *queues* - bytes reach the wire only
  inside `enet_host_service`, which runs inside `Poll`.
  `PeerRuntime::Service` ran `Poll` before `SendDueClockPings`, so a
  ping's `t1` was stamped a whole poll period before the bytes actually
  left. The pong leg had no matching delay - `HandleClockPing` runs
  *inside* `Poll`'s own dispatch, and ENet flushes outgoing commands on
  the same call that delivers the ping. That asymmetry biased every
  sample by a constant `~+P/2` (P = the poll period), which minimum-RTT
  selection cannot filter - every sample carries the same bias *and* the
  same RTT, so there is no less-contaminated sample to pick.

  **Fixed by `ITransport::Flush()`**, called at the end of
  `PeerRuntime::Service` right after the sends it just queued -
  `transport.h`'s `Flush()` doc comment states the contract: `Send` only
  queues, `Flush` is what a caller whose packet carries its own send
  timestamp must call before that timestamp is read back. `EnetTransport`
  maps it to `enet_host_flush`; `SimTransport` is a no-op, since its
  `Send` already delivers immediately, which is also why no sim test ever
  saw this. `maintainer/PING_FLUSH_PLAN.md` has the full diagnosis,
  including a signed-offset measurement that discriminates the two models
  directly: before the fix, offset samples at every poll interval were
  one-sided (mean ~`+P/2`, essentially never negative); after, the mean
  collapses toward zero and the samples straddle it.

  **A real, smaller residual remains**, and *that* is the poll-loops'-phase
  effect the paragraph above originally (mis)credited with the whole
  error. Measured on loopback, true offset exactly zero, so every
  microsecond reported is error:

  | poll interval | p99 before the flush fix | p99 after |
  |---|---|---|
  | 50us | 59us | 26us |
  | 250us | 205us | 131us |
  | 1000us | 934us | 466us |
  | 4000us | 2772us | 1812us |

  Were the waits independently resampled per exchange, the same code
  filters down to ~0.15x the interval instead - confirmed off-engine by
  feeding `ClockSync` both distributions; the after-fix figures above sit
  around 0.45-0.52x, matching a residual phase-locked relationship rather
  than the ~1.0x fully-correlated one the unflushed queue produced.

  **The "poll at or under ~250us" requirement loosens, but is not
  retired.** Most of the old 1:1 coupling was the flush bug, not an
  intrinsic property of polling - the after-fix table shows even a 1000us
  poll now lands under criterion #1's 500us budget on this one-box
  reading (466us). Still bound `Service`'s cadence in proportion to the
  budget you need, not on the assumption of a hard 250us floor: the
  caller the app uses, `jamn_engine`'s `NetThread`, still defaults to
  250us on an absolute `sleep_until` schedule and reports the interval it
  actually achieved (`NetThread::TakeCadence`, printed by `jamn_app
  --headless`), because the budget is spent against the achieved figure,
  not the requested one. Anything else driving `Service` directly - a
  bench backend, a test harness - still picks its own cadence. Reproduce
  any row above with `jamn_bench --backend loopback-clock
  --duration-seconds N --poll-interval-us N`.

  **Jitter, the mitigation this paragraph used to name as "not built," is
  retired rather than built.** It targeted the wrong mechanism, and could
  not have worked regardless: `PeerRuntime::Service` fires only at fixed
  poll ticks on a uniform absolute schedule, so jittering `ShouldPing`'s
  deadline just selects a different tick at the same phase relative to
  the remote's grid - real decorrelation would require moving the poll
  loop's own phase. `maintainer/TODO.md` carries the residual (now this
  paragraph's own numbers) as a `[NEEDS DECISION]` entry, to be judged
  against a real two-machine run rather than planned from a one-box
  reading.

## Clock 2: device sample clock against steady clock

Built: `modules/jamn_engine/include/jamn_engine/audio_clock.h`
(`AudioClock`). A second-order DLL (Adriaensen) at a 0.1Hz bandwidth,
chosen over a least-squares fit for one property above all: it cannot
step. Its output moves continuously by construction, so the mapping a
scheduler places events against never jumps - which is where a stuck or
double-triggered note would come from. `Prepare` is called again on
every device restart, because a restart is a new sample timeline and
carrying the loop across that gap is exactly the step it promises not to
take.

Skipping this step is what puts remote events a few milliseconds off
even after Clock 1 is correct: the audio device's own crystal is not
the CPU's crystal, and callback entry times are jittery relative to
wall-clock time. Reconciling the two - feeding `(cumulative samples,
steady-clock time at callback entry)` into a smoothing model - yields
the local device's *actual* rate (which can measurably differ from its
nominal rate) alongside a stable mapping between session time and
sample position.

The full path for turning a remote event's timestamp into "which
sample of this block does it land on" runs **entirely on the audio
thread, at block start**: session time converts to local time via
Clock 1's offset, then to a sample position via Clock 2's rate model.
The network thread never performs a timestamp conversion - there is
exactly one owner of timing authority.

## One scheduler, two resolvers

Built: `modules/jamn_engine/include/jamn_engine/event_scheduler.h`
(`EventScheduler`) and `deadline_resolver.h` (`IDeadlineResolver`,
`LiveResolver`, `MusicalResolver`). Every playable event carries a
`SessionTime` always, and a `MusicalTime` when a flag marks it as
present. There is one fixed-capacity scheduler, keyed on deadline;
only the resolver that computes "deadline" changes between live and
bar-synced modes - `IDeadlineResolver` is a runtime virtual
specifically so a live session can swap resolvers at a bar boundary
later (Phase 2b), which a compile-time template parameter couldn't do.

`LiveResolver` is live today. `MusicalResolver` exists as a type but
reports itself unimplemented (`implemented() == false`); `EventScheduler::SetResolver`
refuses to install any resolver that does, so the actual
`MusicalResolver::ComputeDeadline` body is provably unreachable, not
merely untested - it has no `TempoMap` to resolve against yet
(Phase 2b). This matters because the resolver runs on the audio thread
once one exists (see Clock 2 above); "unimplemented" can never mean
`throw` there.

**A deadline has a horizon, and past it the offset is not believed.**
`EventScheduler::kMaxScheduleHorizonUs` is one second; an event resolving to a
deadline further ahead than that is scheduled at the current block's `now`
instead. The value is derived rather than chosen. Under `LiveResolver`,
`deadline - now` is `playoutDelay - transit + (offsetTrue - offsetPublished)`:
the playout delay is capped at 200ms, transit is non-negative, and a locked
offset cannot be wrong by more than the 250ms re-lock threshold without a
re-lock firing - so about 450ms is the worst legitimate value, and a second is
better than twice it. A larger horizon is ruled out from the other side: at a
player's ~100 events/s a full horizon of legitimately queued events is 100
entries against a 256-entry heap, and two seconds would put one peer alone
within reach of filling it.

This is not a refusal to play pre-lock notes - it is what makes playing them
mean something. The pre-lock policy is to schedule anyway rather than leave the
first seconds of a session silent, and in the clock-ahead direction that
promise was not being kept: those notes were scheduled at an unreachable
deadline and never sounded. They now sound at zero added delay. A clamped
event is accepted, not dropped, and is counted per peer by
`EventScheduler::HorizonClampsFor`.

**A musical resolver has to revisit this.** A bar boundary can legitimately be
seconds out, and both bounds above are `LiveResolver`'s. `MusicalResolver`
reports itself unimplemented and `SetResolver` refuses to install it, so the
constant is provably safe today rather than merely untested - but it is the
first thing Phase 2b touches.

The scheduler's per-peer state - the jitter buffer and `state_rev` - is
released when that peer's link goes down, so a recycled transport link
id never inherits the previous occupant's playout target. Discarding a
departed peer's queued events is only half of it: a playout target grows
instantly and shrinks by a millisecond every two seconds, so an
inherited one would penalise the next player on that id for tens of
seconds after the peer that earned it left.

Releasing the slot is not the only way that state is discarded, and the
three cases are deliberately different operations. A departure *releases*
the slot, taking `state_rev` and the late-drop tally with it. A re-lock
only *resets* the transit history inside a slot the peer still holds: the
peer has not gone anywhere, so its `state_rev` is still the one the
protocol agreed on, and only what was measured against the moved offset
is invalid. A peer's *first* lock resets the same history for the same
reason, the offset having been absent rather than moved, and it happens
once for as long as that peer holds the slot.

**Non-negotiable, in both modes:** a player's own local input is
always monitored live, never delayed to align with anyone else's
timing. Delaying a player's own monitoring makes the app unplayable
regardless of how correct the synchronization math is elsewhere.

See `docs/PROTOCOL.md` for `SessionTime` as it appears on the wire,
and `docs/RT_RULES.md` for the real-time constraints this scheduler
and both clocks must run under.
