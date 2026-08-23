#include <juce_gui_basics/juce_gui_basics.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <array>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <system_error>
#include <iterator>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include <utility>

#include "jamn_bench/bench_result.h"
#include "jamn_core/byte_reader.h"
#include "jamn_core/file_audio_device.h"
#include "jamn_core/session_limits.h"
#include "jamn_dsp/jam_audio.h"
#include "jamn_dsp/test_tone_instrument.h"
#include "jamn_engine/audio_runtime.h"
#include "jamn_engine/event_scheduler.h"
#include "jamn_engine/net_thread.h"
#include "jamn_engine/peer_runtime.h"
#include "jamn_net/enet_transport.h"
#include "jamn_platform/juce_audio_device.h"
#include "jamn_proto/packet_header.h"
#include "jamn_platform/key_capture.h"
#include "jamn_platform/key_note_input.h"
#include "jamn_session/session_client.h"
#include "jamn_session/session_host.h"
#include "jamn_ui/jam_window_content.h"
#include "jamn_ui/session_panel.h"

namespace {

const char* FindOption(int argc, char* argv[], const char* name) {
    for (int index = 1; index < argc - 1; ++index) {
        if (std::strcmp(argv[index], name) == 0) {
            return argv[index + 1];
        }
    }
    return nullptr;
}

std::int64_t NowUs() {
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Same clock and same epoch as NowUs, in the finer unit AudioClock's input
// side wants - see JuceAudioDevice's SteadyNs for why nanoseconds there.
std::int64_t NowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// How a session is reached, parsed once in main() and read by both the
// headless path and the GUI one, so neither re-parses argv.
//
// `--listen <port>` binds 127.0.0.1 only. A host that other machines can
// reach is a widening (EnetTransport::Listen already takes the flag for
// it) that belongs with the join-by-ip:port dialog, not here: opening a
// listening socket on every interface is a decision worth making once,
// visibly, alongside the UI that makes it useful.
struct NetOptions {
    enum class Role { kNone, kListen, kConnect };

    Role role = Role::kNone;
    std::string host;
    std::uint16_t port = 0;
    // Headless only: how long the net session runs before it is stopped and
    // scored. Ignored by the GUI, which runs until the window closes.
    std::int64_t runMs = 3000;
};

// Device controls. holdMs is headless-only - the GUI runs until its window
// closes - but the rest apply to both: --device decides which card either
// path opens, and --bench-json is wanted most on the GUI path, since that
// is the only reading taken from a device driven for as long as somebody
// actually played.
struct DeviceOptions {
    // How long to hold the device open before closing it and reporting.
    // 250ms is enough for a few hundred callbacks at any sane block size
    // and keeps jamn_app_smoke a smoke test; Phase 0's "zero xruns over 5
    // minutes" acceptance is --device-ms 300000.
    std::int64_t holdMs = 250;
    // 0 means "device's choice", which is what it was until Phase 0's
    // acceptance turned out to name 128 frames specifically.
    int blockSize = 0;
    double sampleRate = 0.0;
    // Empty means the system default. --list-devices prints what is
    // accepted here; the strings are JUCE's own and are not ALSA "hw:X,Y"
    // spellings, so they cannot be guessed.
    std::string name;
    // Where to write this run's reading as a jamn_bench row. Empty means
    // don't - the reading is still printed either way, and every number in
    // the printed form is reachable from the JSON one. Exists because the
    // real-device numbers this binary takes were otherwise trapped in
    // terminal output while jamn_bench, which owns the JSON schema, cannot
    // open a device at all.
    std::string benchJsonPath;
    // Trigger the blip on the *device* path rather than only on the
    // FileAudioDevice render that follows it. Off by default, so
    // jamn_app_smoke and the soaks stay byte-identical and silent.
    bool blip = false;
    // Stop the hold once this many frames have been delivered. 0 means
    // don't - the hold is bounded by --device-ms alone, which is what
    // every caller wanted until a device that does not pace turned up.
    std::int64_t frames = 0;
};

DeviceOptions ParseDeviceOptions(int argc, char* argv[]) {
    DeviceOptions out;
    if (const char* holdMs = FindOption(argc, argv, "--device-ms")) out.holdMs = std::atoll(holdMs);
    if (const char* block = FindOption(argc, argv, "--block-size")) out.blockSize = std::atoi(block);
    if (const char* rate = FindOption(argc, argv, "--sample-rate")) out.sampleRate = std::atof(rate);
    if (const char* name = FindOption(argc, argv, "--device")) out.name = name;
    if (const char* path = FindOption(argc, argv, "--bench-json")) out.benchJsonPath = path;
    if (const char* frames = FindOption(argc, argv, "--device-frames")) out.frames = std::atoll(frames);
    for (int index = 1; index < argc; ++index) {
        if (std::strcmp(argv[index], "--device-blip") == 0) out.blip = true;
    }
    return out;
}

// Parsed in main() alongside g_netOptions, for the same reason: JUCE
// constructs the application through a function pointer taking no
// arguments. holdMs is ignored by the GUI, which runs until its window
// closes - but --device is not, and matters most there: two instances on
// one box sharing one set of speakers cannot be told apart by ear, and
// pointing them at different cards is what fixes that.
DeviceOptions g_deviceOptions;

bool ParsePort(const char* text, std::uint16_t& out) {
    const long value = std::strtol(text, nullptr, 10);
    if (value <= 0 || value > 65535) return false;
    out = static_cast<std::uint16_t>(value);
    return true;
}

// Accepts host:port as one argument, which is the form the join dialog will
// eventually take a string in - so the CLI and the UI ask for the same
// thing rather than the CLI inventing a second spelling.
bool ParseHostPort(const char* text, std::string& host, std::uint16_t& port) {
    const char* colon = std::strrchr(text, ':');
    if (colon == nullptr || colon == text) return false;
    host.assign(text, static_cast<std::size_t>(colon - text));
    return ParsePort(colon + 1, port);
}

// Returns false only on a malformed argument, having already said which.
bool ParseNetOptions(int argc, char* argv[], NetOptions& out) {
    if (const char* port = FindOption(argc, argv, "--listen")) {
        if (!ParsePort(port, out.port)) {
            std::fprintf(stderr, "jamn_app: --listen wants a port in 1..65535, got '%s'\n", port);
            return false;
        }
        out.role = NetOptions::Role::kListen;
    }
    if (const char* address = FindOption(argc, argv, "--connect")) {
        if (out.role != NetOptions::Role::kNone) {
            std::fprintf(stderr, "jamn_app: --listen and --connect are mutually exclusive\n");
            return false;
        }
        if (!ParseHostPort(address, out.host, out.port)) {
            std::fprintf(stderr, "jamn_app: --connect wants host:port, got '%s'\n", address);
            return false;
        }
        out.role = NetOptions::Role::kConnect;
    }
    if (const char* runMs = FindOption(argc, argv, "--net-ms")) {
        out.runMs = std::atoll(runMs);
    }
    return true;
}

// Brings the transport up for whichever role was asked for. Separate from
// the runtime's own construction because a failure here is an ordinary
// outcome (a port in use, a host that isn't listening yet), not a crash.
bool OpenTransport(jamn::net::EnetTransport& transport, const NetOptions& options) {
    if (options.role == NetOptions::Role::kListen) {
        if (transport.Listen(options.port, /*maxPeers=*/jamn::engine::PeerRuntime::kMaxPeers)) return true;
        std::fprintf(stderr, "jamn_app: could not bind 127.0.0.1:%u\n", options.port);
        return false;
    }
    if (transport.Connect(options.host.c_str(), options.port)) return true;
    std::fprintf(stderr, "jamn_app: could not start connect to %s:%u\n", options.host.c_str(), options.port);
    return false;
}

void PrintCadence(const jamn::engine::NetThread& net) {
    jamn::engine::NetThread::Cadence cadence;
    if (!net.TakeCadence(cadence)) {
        std::printf("jamn_app: net thread cadence unavailable (still running)\n");
        return;
    }
    // The achieved interval, not the requested one - the two differ, and
    // the clock-accuracy budget is spent against the achieved one.
    std::printf(
        "jamn_app: net thread cadence: requested=%lldus achieved mean=%lldus min=%lldus max=%lldus "
        "p50=%lldus p99=%lldus over %llu iterations\n",
        static_cast<long long>(cadence.requestedUs), static_cast<long long>(cadence.meanUs),
        static_cast<long long>(cadence.minUs), static_cast<long long>(cadence.maxUs),
        static_cast<long long>(cadence.p50Us), static_cast<long long>(cadence.p99Us),
        static_cast<unsigned long long>(cadence.iterations));
}

// Set from a signal handler, so nothing here may be anything richer than
// a lock-free integral flag.
std::atomic<bool> g_interrupted{false};

void HandleInterrupt(int) { g_interrupted.store(true, std::memory_order_relaxed); }

// Holds the device open for holdMs, reporting progress, and returns early
// on Ctrl-C so an interrupted soak still produces its numbers instead of
// nothing.
//
// frameTarget of 0 keeps that behaviour exactly. Above 0 it adds a second
// exit condition - return once the device has delivered that many frames -
// and holdMs becomes the backstop for a device that never starts rather
// than the run length. That distinction only matters for a device that
// does not pace: ALSA's `null` plugin returns the whole buffer from
// avail_update, so the callback free-runs and a wall-clock hold bounds
// only how much it writes.
void HoldDeviceOpen(std::int64_t holdMs, const jamn::platform::JuceAudioDevice* device = nullptr,
                    std::int64_t frameTarget = 0) {
    const bool boundedByFrames = device != nullptr && frameTarget > 0;
    // A free-running device reaches the target in single-digit
    // milliseconds, so the 250ms slice would overshoot it by orders of
    // magnitude.
    const std::int64_t kSliceMs = boundedByFrames ? 1 : 250;
    // Often enough to show a long run is alive, rare enough not to bury
    // the reading that follows it.
    constexpr std::int64_t kProgressEveryMs = 15'000;

    std::signal(SIGINT, HandleInterrupt);
    std::signal(SIGTERM, HandleInterrupt);

    if (holdMs >= kProgressEveryMs) {
        std::printf("jamn_app --headless: holding the device open for %llds (Ctrl-C stops early and still reports)\n",
                    static_cast<long long>(holdMs / 1000));
        std::fflush(stdout);
    }

    std::int64_t elapsedMs = 0;
    std::int64_t nextProgressMs = kProgressEveryMs;
    while (elapsedMs < holdMs && !g_interrupted.load(std::memory_order_relaxed)) {
        if (boundedByFrames && device->framesDelivered() >= frameTarget) break;
        const std::int64_t slice = std::min<std::int64_t>(kSliceMs, holdMs - elapsedMs);
        std::this_thread::sleep_for(std::chrono::milliseconds(slice));
        elapsedMs += slice;
        if (holdMs >= kProgressEveryMs && elapsedMs >= nextProgressMs) {
            std::printf("jamn_app --headless: %llds of %llds\n", static_cast<long long>(elapsedMs / 1000),
                        static_cast<long long>(holdMs / 1000));
            std::fflush(stdout);
            nextProgressMs += kProgressEveryMs;
        }
    }

    if (g_interrupted.load(std::memory_order_relaxed)) {
        std::printf("jamn_app --headless: interrupted after %llds - reporting what was measured\n",
                    static_cast<long long>(elapsedMs / 1000));
        std::fflush(stdout);
    }

    // Said out loud rather than left to the caller to infer from a short
    // capture: hitting the backstop means the device never delivered what
    // was asked for, which is a finding about the device.
    if (boundedByFrames) {
        const std::int64_t delivered = device->framesDelivered();
        std::printf("jamn_app --headless: delivered %lld of %lld requested frames in %lldms%s\n",
                    static_cast<long long>(delivered), static_cast<long long>(frameTarget),
                    static_cast<long long>(elapsedMs),
                    delivered >= frameTarget ? "" : " - hit the --device-ms backstop");
        std::fflush(stdout);
    }

    std::signal(SIGINT, SIG_DFL);
    std::signal(SIGTERM, SIG_DFL);
}

// What the audio thread's half of the session actually did. Exists because
// the audible test cannot distinguish the two processes when both play to
// one set of speakers: clicking on the host makes a sound either way, so
// "did the note cross" needs an answer that is not a sound. Read after the
// device is closed, for the same reason PrintBlockTiming is - these
// counters are written by the audio thread with no synchronisation.
void PrintAudioSessionStats(const jamn::engine::AudioRuntime& session) {
    const jamn::engine::AudioRuntime::Stats& stats = session.stats();
    std::printf("jamn_app: audio session: scheduled=%llu delivered=%llu stale=%llu before_lock=%llu "
                "rejected=%llu relocks=%llu first_lock_resets=%llu departed=%llu flushed=%llu "
                "capped_blocks=%llu\n",
                static_cast<unsigned long long>(stats.notesScheduled),
                static_cast<unsigned long long>(stats.notesDelivered),
                static_cast<unsigned long long>(stats.notesFromStaleSlot),
                static_cast<unsigned long long>(stats.notesBeforeClockLock),
                static_cast<unsigned long long>(stats.notesRejectedByScheduler),
                static_cast<unsigned long long>(stats.reLocksSeen),
                static_cast<unsigned long long>(stats.transitResetsOnFirstLock),
                static_cast<unsigned long long>(stats.peersDeparted),
                static_cast<unsigned long long>(stats.notesFlushedOnReLock + stats.notesFlushedOnPeerLoss),
                static_cast<unsigned long long>(stats.blocksAtNoteCapacity));
    // Locked or not is printed first, because the estimate is meaningless
    // without it and looks perfectly reasonable either way. The loop needs
    // about 6.4 seconds (four time constants at 0.1Hz) before it means
    // anything, and a short session simply never gets there - measured on
    // the dev box, runs of 2-5 seconds scattered over +-680ppm while
    // 26-second runs of the same device landed inside +-42ppm.
    const bool locked = session.clock().IsLocked();
    std::printf("jamn_app: audio session: clock 2 %s after %zu blocks%s\n",
                locked ? "locked" : "STILL CONVERGING", session.clock().UpdateCount(),
                locked ? "" : " - the estimate below is not yet meaningful");
    std::printf("jamn_app: audio session: device sample rate estimate %.2fHz (%+.0f ppm from nominal)\n",
                session.clock().EstimatedSampleRate(), session.clock().DriftPpm());
    std::fflush(stdout);
}

// T5.1's reading, and the only place it is visible: the sample count and
// the callback-entry times the audio thread actually saw. It is printed
// rather than asserted because no machine an agent can reach has an audio
// device - /dev/snd is absent inside a sandboxed session, so this path is
// verified by a maintainer at a real machine.
//
// What a good reading looks like: deviceStarts=1, blocks rising with the
// hold below, frames == blocks * the device's block size, and mean
// interval == blockSize/sampleRate. A mean far off that, or a max several
// times the mean, is the device missing deadlines.
void PrintBlockTiming(const jamn::platform::JuceAudioDevice& device) {
    jamn::platform::JuceAudioDevice::BlockTiming timing;
    if (!device.TakeBlockTiming(timing)) {
        // Either no device was ever opened - the ordinary outcome on a
        // machine with no sound card - or one is still open, which would
        // make the read a data race. Neither is a measurement.
        std::printf("jamn_app: audio block timing: no measurement (device never opened, or still open)\n");
        return;
    }
    if (timing.blocks == 0) {
        std::printf("jamn_app: audio block timing: device opened but entered no callbacks\n");
        return;
    }
    // Nominal is printed next to the measurements because without it they
    // cannot be judged, and the two candidate readings are easy to
    // confuse: 512 frames at 48kHz is 10667us, at 44.1kHz it is 11610us,
    // and "mean sits between them" reads as either a healthy 44.1k device
    // or a 48k device dropping one callback in eleven.
    const std::int64_t nominalUs =
        (timing.sampleRate > 0.0 && timing.blockSize > 0)
            ? static_cast<std::int64_t>(1e6 * timing.blockSize / timing.sampleRate)
            : 0;
    std::printf(
        "jamn_app: audio block timing: device='%s' rate=%.0fHz blockSize=%d nominal=%lldus blocks=%llu "
        "frames=%lld starts=%llu span=%lldus\n",
        timing.deviceName, timing.sampleRate, timing.blockSize, static_cast<long long>(nominalUs),
        static_cast<unsigned long long>(timing.blocks), static_cast<long long>(timing.frames),
        static_cast<unsigned long long>(timing.deviceStarts), static_cast<long long>(timing.spanNs / 1000));
    if (timing.outputLatencySamples >= 0 && timing.sampleRate > 0.0) {
        std::printf("jamn_app: audio block timing: configured buffer depth %d samples (%.2f ms) - NOT measured "
                    "latency, see below\n",
                    timing.outputLatencySamples, 1000.0 * timing.outputLatencySamples / timing.sampleRate);
    } else {
        std::printf("jamn_app: audio block timing: output latency not reported by this device\n");
    }
    std::printf(
        "jamn_app: audio block timing: interval mean=%lldus min=%lldus max=%lldus p50=%lldus p99=%lldus\n",
        static_cast<long long>(timing.meanIntervalUs), static_cast<long long>(timing.minIntervalUs),
        static_cast<long long>(timing.maxIntervalUs), static_cast<long long>(timing.p50IntervalUs),
        static_cast<long long>(timing.p99IntervalUs));
    // **Intervals at twice nominal are not evidence of a dropped callback**,
    // which is the trap this line exists to keep a reader out of. On a
    // resampling server they are the expected cadence: PipeWire running a
    // 48kHz/512 graph for a stream opened at 44100 has nothing to hand
    // this callback on 1 - 44100/48000 = 8.1% of its cycles, so 8.1% of
    // intervals double and the mean still lands on nominal
    // (10667 / 0.91875 = 11609us, against 11610us nominal - measured on
    // the dev box, not derived on paper).
    //
    // What does catch a real loss is the delivered rate: frames actually
    // handed over per second of wall clock. Callbacks that never happened
    // are frames that never arrived, so this falls below the device's
    // reported rate; the interval statistics alone cannot tell the two
    // apart. Computed over blocks-1 because span measures from the first
    // callback's entry, and worth about one interval of slop at the
    // boundary - 1400ppm over ten seconds, so treat a small difference as
    // measurement noise rather than drift. Clock 2 is what measures drift
    // properly, over thousands of callbacks rather than two.
    if (timing.spanNs > 0 && timing.blocks > 1 && timing.sampleRate > 0.0) {
        const double deliveredRate =
            static_cast<double>(timing.frames - timing.blockSize) * 1e9 / static_cast<double>(timing.spanNs);
        std::printf("jamn_app: audio block timing: delivered %.0fHz against a reported %.0fHz (%+.0f ppm; "
                    "materially below means samples were lost)\n",
                    deliveredRate, timing.sampleRate, (deliveredRate / timing.sampleRate - 1.0) * 1e6);
    }
    // Printed from shutdown() on the way out, so flushed explicitly rather
    // than left to however the process ends.
    std::fflush(stdout);
}

// What the session strip shows, written by the net thread and read by the
// message thread's repaint tick.
//
// Per-slot atomics with latest-value semantics, copied from PeerRuntime's
// published slot arrays (peer_runtime.h's "Audio thread reads only" block,
// publisher at peer_runtime.cpp:64-85) rather than re-derived - restating a
// memory-order rule slightly wrong is the failure this pattern exists to
// prevent. A reader can therefore see rows from two different net-thread
// updates, which is exactly PeerRuntime's own contract and is correct for a
// roster: every row it returns was real, and the next tick is 100ms away.
//
// Not NetThread::TakeCadence's shape: that one *refuses* a read while the
// thread is live, which is right for "nothing needs this until the end" and
// wrong for anything polled for display.
class SessionSnapshotBus {
public:
    static_assert(jamn::ui::SessionSnapshot::kMaxRows == jamn::core::kMaxPeers,
                  "the panel's row array must hold every peer both session halves can");

    // Net thread. `row` is a display position, not a slot: both sides'
    // arrays are fixed-capacity tables with holes, and a hole is not
    // something to render.
    void PublishRow(std::size_t row, std::uint16_t peerId, std::uint8_t negotiatedMinor,
                    bool isHost) {
        if (row >= jamn::core::kMaxPeers) return;
        rowPeerId_[row].store(peerId, std::memory_order_relaxed);
        rowMinor_[row].store(negotiatedMinor, std::memory_order_relaxed);
        rowIsHost_[row].store(isHost, std::memory_order_relaxed);
        // Published last, with release: presence is what says the others
        // are this peer's, so the reader must not see it before them.
        rowPresent_[row].store(true, std::memory_order_release);
    }

    void ClearRowsFrom(std::size_t firstEmptyRow) {
        for (std::size_t row = firstEmptyRow; row < jamn::core::kMaxPeers; ++row) {
            // Retired before the values it describes, the mirror of
            // PublishRow and of PeerRuntime::RemovePeer.
            rowPresent_[row].store(false, std::memory_order_release);
            rowPeerId_[row].store(0, std::memory_order_relaxed);
            rowMinor_[row].store(0, std::memory_order_relaxed);
            rowIsHost_[row].store(false, std::memory_order_relaxed);
        }
    }

    void PublishOwnPeerId(std::uint16_t peerId) {
        ownPeerId_.store(peerId, std::memory_order_release);
    }

    void PublishOutcome(jamn::ui::JoinOutcome outcome, std::uint8_t hostProtoMajor) {
        hostProtoMajor_.store(hostProtoMajor, std::memory_order_relaxed);
        outcome_.store(static_cast<std::uint8_t>(outcome), std::memory_order_release);
    }

    // Published last of everything a transition changes, for the same
    // reason a row's presence is: it is the field the message thread acts
    // on, so it must not arrive before what it describes.
    void PublishState(jamn::ui::SessionSnapshot::State state) {
        state_.store(static_cast<std::uint8_t>(state), std::memory_order_release);
    }

    jamn::ui::SessionSnapshot::State state() const {
        return static_cast<jamn::ui::SessionSnapshot::State>(state_.load(std::memory_order_acquire));
    }

    // Message thread.
    jamn::ui::SessionSnapshot Read() const {
        jamn::ui::SessionSnapshot out;
        out.state = state();
        out.ownPeerId = ownPeerId_.load(std::memory_order_acquire);
        out.outcome = static_cast<jamn::ui::JoinOutcome>(outcome_.load(std::memory_order_acquire));
        out.hostProtoMajor = hostProtoMajor_.load(std::memory_order_acquire);
        // Ours is a build-time constant, so it is filled here rather than
        // published - a field that can never change is a field that can
        // never be stale.
        out.ourProtoMajor = jamn::proto::kCurrentProtoMajor;
        for (std::size_t row = 0; row < jamn::core::kMaxPeers; ++row) {
            out.rows[row].present = rowPresent_[row].load(std::memory_order_acquire);
            out.rows[row].peerId = rowPeerId_[row].load(std::memory_order_acquire);
            out.rows[row].negotiatedMinor = rowMinor_[row].load(std::memory_order_acquire);
            out.rows[row].isHost = rowIsHost_[row].load(std::memory_order_acquire);
        }
        return out;
    }

private:
    std::array<std::atomic<std::uint16_t>, jamn::core::kMaxPeers> rowPeerId_{};
    std::array<std::atomic<std::uint8_t>, jamn::core::kMaxPeers> rowMinor_{};
    std::array<std::atomic<bool>, jamn::core::kMaxPeers> rowIsHost_{};
    std::array<std::atomic<bool>, jamn::core::kMaxPeers> rowPresent_{};
    std::atomic<std::uint16_t> ownPeerId_{0};
    std::atomic<std::uint8_t> state_{static_cast<std::uint8_t>(jamn::ui::SessionSnapshot::State::kSolo)};
    std::atomic<std::uint8_t> outcome_{static_cast<std::uint8_t>(jamn::ui::JoinOutcome::kNone)};
    std::atomic<std::uint8_t> hostProtoMajor_{0};
};

// Whichever half of the join handshake this process plays: a host listens
// and assigns peer ids, a client connects and is assigned one. Exactly one
// of the two exists while a net session is running, and neither exists
// without one.
//
// Here rather than in each caller because both the headless path and the GUI
// one need exactly this, and a handshake wired up twice is a handshake that
// can be wired up two different ways.
//
// **Every method is called on the net thread** - PeerRuntime forwards both
// callbacks from inside Service (peer_runtime.h) - and nothing else may
// touch it.
class SessionSide {
public:
    // `bus` is nullable: RunHeadless builds a SessionSide with nothing to
    // display to, which is cheaper than handing it a bus nobody reads and
    // is consistent with this class already tolerating neither role.
    SessionSide(jamn::net::ITransport& transport, const NetOptions& options, SessionSnapshotBus* bus)
        : bus_(bus) {
        if (options.role == NetOptions::Role::kListen) {
            host_ = std::make_unique<jamn::session::SessionHost>(transport);
        } else if (options.role == NetOptions::Role::kConnect) {
            client_ = std::make_unique<jamn::session::SessionClient>(transport);
        }
        // The initial state, published here rather than left at the bus's
        // zero value: kSolo is that default, so without this a host would
        // read "not in a session" until somebody connected, and a deferred
        // join would show nothing until its first net event. This
        // constructor runs on the **message thread**, inside
        // StartNetSession and before net_->Start(), so it cannot race the
        // publishes below.
        Publish();
    }

    void OnPeerEvent(jamn::net::PeerId link, jamn::net::PeerEvent event) {
        if (host_) host_->HandlePeerEvent(link, event);
        if (client_) client_->HandlePeerEvent(link, event);
        Publish();
    }

    void OnControlPacket(jamn::engine::PeerRuntime& runtime, jamn::net::PeerId from,
                         jamn::core::ByteReader& packet) {
        if (host_) {
            host_->HandleControlPacket(from, packet);
            Publish();
            return;
        }
        if (!client_) return;
        client_->HandleControlPacket(from, packet);

        // Assigned from here, on the net thread, and that is not incidental:
        // localPeerId_ is a plain non-atomic field whose only reader is the
        // net thread's own FramePacket (peer_runtime.cpp). Setting it from
        // the message thread would be a data race neither sanitizer preset
        // could see, both being core-only scope while this file links JUCE.
        //
        // Until this runs, every control packet this peer sends carries
        // peer_id 0 and the host drops it.
        if (client_->status().joined) runtime.SetLocalPeerId(client_->status().peerId);

        Publish();
    }

    const jamn::session::SessionClient* client() const { return client_.get(); }

    // Which half this is, asked of the object that already decided rather
    // than re-derived from NetOptions at each call site - the same
    // "wired up once" reason this class exists at all.
    bool IsHost() const { return host_ != nullptr; }

private:
    // Net thread, from the two methods above and once from the constructor
    // on the message thread - the only places membership can change.
    //
    // **SessionClient::SetStatusCallback stays unwired, deliberately.** A
    // refusal reaches Fail() from inside HandlePeerEvent and a
    // version-mismatch Leave arrives as a control packet, so both methods
    // above already observe every transition. Publishing from the callback
    // as well would be a second writer for the same state with no defined
    // order against this one.
    void Publish() {
        if (bus_ == nullptr) return;

        if (host_ != nullptr) {
            PublishHost();
            return;
        }
        if (client_ != nullptr) {
            PublishClient();
            return;
        }
        bus_->PublishState(jamn::ui::SessionSnapshot::State::kSolo);
    }

    void PublishHost() {
        // No host row to filter out, and none added either: Roster::OnLinkUp
        // only ever creates an entry for a transport link, a host has no
        // link to itself, and its own window does not need to be told who
        // it is. Only kJoined counts as present - a kHandshaking slot is
        // not a peer yet, and a kLeaving one has already said goodbye.
        std::size_t row = 0;
        for (const jamn::session::RosterEntry& entry : host_->roster().entries()) {
            if (entry.state != jamn::session::PeerState::kJoined) continue;
            // Never a host row: every entry here is a client that connected
            // to us, and we are the host.
            bus_->PublishRow(row, entry.peerId, entry.negotiatedMinor, /*isHost=*/false);
            ++row;
        }
        bus_->ClearRowsFrom(row);
        // Not a row, but no longer a client-only field: a host does have an
        // id now, and leaving this at the bus default of 0 would have the
        // snapshot report "unassigned" for the one peer whose id is fixed.
        bus_->PublishOwnPeerId(jamn::core::kHostPeerId);
        bus_->PublishState(jamn::ui::SessionSnapshot::State::kHosting);
    }

    void PublishClient() {
        const jamn::session::JoinStatus& status = client_->status();

        std::size_t row = 0;
        for (const jamn::session::RemotePeer& peer : client_->peers()) {
            if (!peer.present) continue;
            bus_->PublishRow(row, peer.peerId, peer.negotiatedMinor, peer.isHost);
            ++row;
        }
        bus_->ClearRowsFrom(row);
        bus_->PublishOwnPeerId(status.peerId);

        if (status.joined) {
            bus_->PublishState(jamn::ui::SessionSnapshot::State::kJoined);
            return;
        }
        // The host quit after a successful join. Checked before the refusal
        // branch below, because it is not one: an ordinary ending has
        // nothing to warn anybody about, and no outcome to publish either.
        // This used to be re-derived from a joined-once latch here; the
        // session layer reports it directly now.
        if (status.failure == jamn::session::JoinFailure::kSessionEnded) {
            bus_->PublishState(jamn::ui::SessionSnapshot::State::kSessionEnded);
            return;
        }
        if (status.failure != jamn::session::JoinFailure::kNone) {
            bus_->PublishOutcome(status.failure == jamn::session::JoinFailure::kVersionMismatch
                                     ? jamn::ui::JoinOutcome::kVersionMismatch
                                     : jamn::ui::JoinOutcome::kReasonUnknown,
                                 status.hostProtoMajor);
            bus_->PublishState(jamn::ui::SessionSnapshot::State::kRefused);
            return;
        }
        bus_->PublishState(jamn::ui::SessionSnapshot::State::kConnecting);
    }

    SessionSnapshotBus* bus_ = nullptr;
    std::unique_ptr<jamn::session::SessionHost> host_;
    std::unique_ptr<jamn::session::SessionClient> client_;
};

const char* JoinFailureText(jamn::session::JoinFailure failure) {
    switch (failure) {
        case jamn::session::JoinFailure::kNone:
            return "none";
        case jamn::session::JoinFailure::kVersionMismatch:
            return "version-mismatch";
        case jamn::session::JoinFailure::kReasonUnknown:
            return "refused-reason-unknown";
        case jamn::session::JoinFailure::kSessionEnded:
            return "session-ended";
    }
    return "unrecognised";
}

// Returns empty if --bench-json's path can be written, or a reason it
// cannot. Checked before the device is opened, not after: the write itself
// happens at the very end of a run that may have been a five-minute soak,
// and finding out then that the path was a typo throws the whole
// measurement away. That is the same wart HoldDeviceOpen's Ctrl-C handling
// exists to avoid, and it costs one open to rule out.
//
// Probes in append mode so an existing file's contents survive being
// checked, and removes the file again if the probe is what created it -
// leaving an empty stub behind would be its own kind of fabricated
// measurement.
std::string CheckBenchJsonPathWritable(const std::string& path) {
    std::error_code ignored;
    const bool existed = std::filesystem::exists(path, ignored);
    {
        std::ofstream probe(path, std::ios::app);
        if (!probe) return "could not open '" + path + "' for writing";
    }
    if (!existed) std::filesystem::remove(path, ignored);
    return {};
}

// The same reading PrintBlockTiming just printed, as a jamn_bench row.
// Returns false only when the file could not be written - a run with no
// measurement to report is not a failure, it is the ordinary outcome on a
// machine with no sound card.
//
// Must be called after Close() and never before: TakeBlockTiming refuses
// while the device is open, because the counters it reads are written by
// the audio thread with no synchronisation. Both call sites sit
// immediately after the PrintBlockTiming that already has to obey this,
// and TakeBlockTiming is a pure read, so calling it a second time costs
// nothing and changes nothing.
bool WriteBenchJson(const jamn::platform::JuceAudioDevice& device, const std::string& path, bool interrupted) {
    jamn::platform::JuceAudioDevice::BlockTiming timing;
    if (!device.TakeBlockTiming(timing)) {
        // Deliberately writes no file. A row of -1s is indistinguishable
        // from a real reading of an unmeasurable device once it is sitting
        // in a JSON file with no context, and a fabricated measurement is
        // worse than a missing one.
        std::printf("jamn_app: --bench-json: no measurement to write (device never opened, or still open) - "
                    "no file written\n");
        std::fflush(stdout);
        return true;
    }

    jamn::bench::BenchResult result = jamn::bench::FromAudioBlockTiming(timing);
    // What the row cannot carry in a field, and what a reader diffing two
    // of them has to know: p50/p99 come from a 5-second sliding window, so
    // comparing a five-second run's tail against a five-minute run's tail
    // is comparing five seconds against five seconds either way - and a
    // soak that was cut short otherwise looks exactly like one that ran to
    // completion.
    result.notes = "Real audio device driven through JUCE. callback_duration is not measured on this path - "
                   "the device reports when callbacks arrived, not what they cost. xruns is not counted; do "
                   "not infer it from the interval spread, which a resampling sound server widens on its own. "
                   "callback_interval p50/p99 come from a 5-second sliding window and describe the end of the "
                   "run, not all of it, and are bucket upper bounds - so either may read above max, which is "
                   "exact. Compare them against each other across runs, not against min/max within one.";
    if (interrupted) {
        result.notes += " This run was interrupted (Ctrl-C) and is shorter than it was asked to be.";
    }
    if (result.device_starts > 1) {
        result.notes += " device_starts is above 1: the sample timeline broke mid-run, so frames is a true "
                        "total but not one continuous count. Re-take this reading rather than interpreting it.";
    }

    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) {
        std::fprintf(stderr, "jamn_app: --bench-json: could not open '%s' for writing\n", path.c_str());
        return false;
    }
    file << jamn::bench::ToJson({result});
    // Checked rather than assumed: a full disk fails here, not at open.
    file.close();
    if (!file) {
        std::fprintf(stderr, "jamn_app: --bench-json: could not write '%s'\n", path.c_str());
        return false;
    }
    std::printf("jamn_app: --bench-json: wrote %s\n", path.c_str());
    std::fflush(stdout);
    return true;
}

// Prints every output device JUCE can see, then exits. Exists because the
// name --device takes is JUCE's own and not an ALSA "hw:0,0" - listing it
// is the only way to know what to pass.
int RunListDevices() {
    // Same reason RunHeadless needs it: AudioDeviceManager reaches into
    // MIDI enumeration and AsyncUpdater, both of which assert a
    // MessageManager exists, even though nothing here opens a window.
    juce::ScopedJuceInitialiser_GUI juceInitialiser;

    jamn::platform::JuceAudioDevice device;
    const std::vector<jamn::platform::JuceAudioDevice::DeviceEntry> entries = device.ListOutputDevices();
    if (entries.empty()) {
        std::printf("jamn_app: no output devices found\n");
        return 0;
    }
    std::printf("jamn_app: output devices (pass one to --device, quoted exactly as shown):\n");
    std::string lastType;
    for (const jamn::platform::JuceAudioDevice::DeviceEntry& entry : entries) {
        if (entry.type != lastType) {
            std::printf("  [%s]%s\n", entry.type.c_str(), entry.isCurrentType ? "  (current type)" : "");
            lastType = entry.type;
        }
        std::printf("    %s\n", entry.name.c_str());
    }
    std::fflush(stdout);
    return 0;
}

// The headless net self-check: bring a real socket up, run the net thread
// against it for a bounded time, play notes at one end and count what
// arrives at the other, then stop and score it.
//
// The notes are generated here rather than by any shipped input path
// because there is no input path yet (Wave 6). What is under test is the
// thread and its shutdown, not the notes - but a run that exchanged nothing
// would look identical to a run that worked, so something has to play.
//
// This thread stands in for the audio thread, driving the same
// AudioRuntime the GUI path drives from its callback - one consumer, which
// is the single-consumer half of NoteCrossing's SPSC contract. There is no
// device here, so the "blocks" are this loop's iterations.
// The transport arrives already open: a host has to be bound before a
// client can reach it, and binding it here would put the audio-device check
// in front of that. On this dev box the device check returns "no channels"
// in milliseconds; on a machine with real cards it does not, and a driver
// script's head start would then be timing something invisible to it.
int RunHeadlessNetSession(jamn::net::EnetTransport& transport, const NetOptions& options) {
    constexpr std::int64_t kNoteIntervalUs = 25'000;
    constexpr std::int64_t kNoteHoldUs = 12'000;
    // Enough silence at the end for trailing K=3 burst copies and the last
    // note-off to land before anything is counted.
    constexpr std::int64_t kDrainUs = 1'000'000;
    // How long to wait for a peer before giving up and reporting that none
    // arrived. ENet retransmits its connect command, so this is generous
    // rather than tight.
    constexpr std::int64_t kConnectWaitUs = 15'000'000;

    const std::int64_t startUs = NowUs();
    jamn::engine::AudioRuntime audioSide;
    audioSide.Prepare(48'000.0, 128);
    // Declared in this order so the thread is joined before the runtime it
    // borrows, which is before the transport the runtime borrows. Stop() is
    // still called explicitly below - relying on declaration order alone
    // would make the ordering invisible at the point it matters.
    jamn::engine::PeerRuntime runtime(transport, startUs);
    // Between the two deliberately: it is reached only from the net thread's
    // callbacks, so it must outlive the thread, and it borrows the transport,
    // so it must not outlive that.
    // No bus: there is no window on this path, so nothing would ever read
    // one.
    SessionSide session(transport, options, /*bus=*/nullptr);
    // A host is never assigned an id - it assigns them - so nothing else
    // would ever set this, and its packets would go out stamped 0 while it
    // announces itself as kHostPeerId. Here rather than later because
    // localPeerId_ is a plain field the net thread reads, and the thread
    // declared below has not started yet.
    if (session.IsHost()) runtime.SetLocalPeerId(jamn::core::kHostPeerId);
    jamn::engine::NetThread net(runtime);

    // Atomic because this is the one piece of state the two threads share:
    // the callback fires inside Service, on the net thread, and the loop
    // below reads it from this one. A plain bool here would be a data race
    // that neither sanitizer preset could catch, since both are core-only
    // scope and this file links JUCE.
    std::atomic<bool> everConnected{false};
    runtime.SetPeerEventCallback([&](jamn::net::PeerId link, jamn::net::PeerEvent event) {
        // The handshake first: a client has to send its Join before anything
        // else it does on this link means anything.
        session.OnPeerEvent(link, event);
        if (event == jamn::net::PeerEvent::kConnected) everConnected.store(true, std::memory_order_relaxed);
    });
    runtime.SetControlPacketCallback(
        [&](jamn::net::PeerId from, jamn::core::ByteReader& packet) {
            session.OnControlPacket(runtime, from, packet);
        });

    net.Start();

    std::set<std::pair<jamn::net::PeerId, std::uint8_t>> held;
    std::uint64_t submitted = 0;
    std::uint64_t delivered = 0;
    std::uint64_t noteOns = 0;
    std::uint64_t noteOffs = 0;

    // The play window runs from the moment the link came up, not from
    // process start. The two peers do not start together - a host has to be
    // bound before a client can reach it, and each opens an audio device
    // first at whatever speed its machine manages - so windows anchored to
    // process start end at different times, and whichever peer stops first
    // stops before the other's last note-off has been sent. That is a stuck
    // note measuring the harness rather than the runtime. Connection is the
    // one instant both peers observe together.
    std::int64_t playUntilUs = 0;
    std::int64_t stopUs = 0;
    std::int64_t nextNoteOnUs = 0;
    bool haveHeldNote = false;
    std::int64_t heldUntilUs = 0;
    std::uint8_t heldNote = 0;
    std::uint8_t noteCounter = 0;

    // Bounds a run where the peer never turns up at all: without it, a
    // client pointed at nothing would sit in this loop forever waiting for
    // a window that never opens.
    const std::int64_t connectDeadlineUs = startUs + kConnectWaitUs;

    while (true) {
        const std::int64_t nowUs = NowUs();
        const bool connected = everConnected.load(std::memory_order_relaxed);
        // Opening the window comes before testing it. The other order stops
        // the run on the first connected iteration, since the deadline it
        // would be tested against has not been set yet.
        if (connected && playUntilUs == 0) {
            playUntilUs = nowUs + options.runMs * 1000;
            stopUs = playUntilUs + kDrainUs;
            nextNoteOnUs = nowUs;
        }
        if (!connected && nowUs >= connectDeadlineUs) break;
        if (connected && nowUs >= stopUs) break;

        if (connected) {
            if (nowUs < playUntilUs && nowUs >= nextNoteOnUs && !haveHeldNote) {
                jamn::proto::NoteEvent on;
                on.kind = jamn::proto::NoteEventKind::kNoteOn;
                on.a = noteCounter++ % 128;
                if (runtime.SubmitLocalEvent(on, nowUs)) ++submitted;
                haveHeldNote = true;
                heldNote = on.a;
                heldUntilUs = nowUs + kNoteHoldUs;
                nextNoteOnUs = nowUs + kNoteIntervalUs;
            }
            // Not gated on the play window: a note still held when that
            // window closes has to be released anyway, or the receiver's
            // stuck note measures this loop rather than the runtime.
            if (haveHeldNote && nowUs >= heldUntilUs) {
                jamn::proto::NoteEvent off;
                off.kind = jamn::proto::NoteEventKind::kNoteOff;
                off.a = heldNote;
                if (runtime.SubmitLocalEvent(off, nowUs)) ++submitted;
                haveHeldNote = false;
            }
        }

        // Stands in for the audio thread, and drives the real AudioRuntime
        // rather than reaching into the crossing directly - so what this
        // scores is the whole audio-side path (drain, timebase conversion,
        // jitter buffer, scheduler) and not just the ring. Frames are
        // derived from elapsed time at a nominal 48kHz: there is no device
        // here, and Clock 2 needs a plausible sample count more than an
        // exact one, since nothing below asserts on its estimate.
        const std::int64_t frames = (nowUs - startUs) * 48;
        std::array<jamn::engine::AudioRuntime::Note, jamn::engine::AudioRuntime::kMaxNotesPerBlock> notes;
        const std::size_t count = audioSide.Service(&runtime, frames, NowNs(), notes.data(), notes.size());
        for (std::size_t index = 0; index < count; ++index) {
            const jamn::engine::AudioRuntime::Note& note = notes[index];
            const auto key = std::make_pair(note.peer, note.event.a);
            if (note.event.kind == jamn::proto::NoteEventKind::kNoteOn) {
                ++delivered;
                ++noteOns;
                held.insert(key);
            } else if (note.event.kind == jamn::proto::NoteEventKind::kNoteOff) {
                ++delivered;
                ++noteOffs;
                held.erase(key);
            } else if (note.event.kind == jamn::proto::NoteEventKind::kAllNotesOff) {
                // The peer left, or its clock re-locked - either way its
                // queue was discarded, so anything it still held is
                // released rather than counted as stuck. Not a delivered
                // note: nobody played it, so counting it would make
                // delivered exceed submitted.
                for (auto it = held.begin(); it != held.end();) {
                    it = (it->first == note.peer) ? held.erase(it) : std::next(it);
                }
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    net.Stop();

    const jamn::engine::PeerRuntime::Stats& stats = runtime.stats();
    std::printf("jamn_app: net session role=%s connected=%d submitted=%llu delivered=%llu on=%llu off=%llu "
                "stuck=%zu deduped=%llu clock_samples=%llu\n",
                options.role == NetOptions::Role::kListen ? "listen" : "connect",
                everConnected.load(std::memory_order_relaxed) ? 1 : 0,
                static_cast<unsigned long long>(submitted), static_cast<unsigned long long>(delivered),
                static_cast<unsigned long long>(noteOns), static_cast<unsigned long long>(noteOffs), held.size(),
                static_cast<unsigned long long>(stats.notesDeduped),
                static_cast<unsigned long long>(stats.clockSamplesFolded));
    // Read after net.Stop(), which joined the only thread that touches it.
    if (const jamn::session::SessionClient* client = session.client()) {
        std::printf("jamn_app: net session join: joined=%d peer_id=%u other_peers=%zu failure=%s\n",
                    client->status().joined ? 1 : 0,
                    static_cast<unsigned>(client->status().peerId), client->PeerCount(),
                    JoinFailureText(client->status().failure));
    }
    PrintCadence(net);
    std::fflush(stdout);

    // Each of these is a way this run could exit 0 having proven nothing.
    if (!everConnected.load(std::memory_order_relaxed)) {
        std::fprintf(stderr, "jamn_app: net session never saw a connected peer\n");
        return 3;
    }
    // Notes ride channel 1 and flow whether or not the join ever completed,
    // so without this check a broken handshake looks exactly like a working
    // run - which is precisely how the missing peer_id assignment survived
    // this long unnoticed.
    if (const jamn::session::SessionClient* client = session.client()) {
        if (!client->status().joined || client->status().peerId == 0) {
            // Named, not just flagged: a refused client otherwise falls
            // through to the "exchanged no notes" check below, which
            // reports a symptom and hides the cause.
            if (client->status().failure == jamn::session::JoinFailure::kVersionMismatch) {
                std::fprintf(stderr,
                             "jamn_app: refused - the host speaks protocol v%u, this build speaks v%u\n",
                             static_cast<unsigned>(client->status().hostProtoMajor),
                             static_cast<unsigned>(jamn::proto::kCurrentProtoMajor));
            } else if (client->status().failure == jamn::session::JoinFailure::kSessionEnded) {
                // Still an exit 7 - this run did not end with a live
                // session, whatever the reason. But the handshake did
                // complete, and saying otherwise sends whoever reads this
                // looking for a join bug that is not there.
                std::fprintf(stderr, "jamn_app: the host ended the session before this run finished\n");
            } else {
                std::fprintf(stderr, "jamn_app: net session never completed its join handshake (%s)\n",
                             JoinFailureText(client->status().failure));
            }
            return 7;
        }
        // Another way to exit 0 having proven nothing: a client that joined
        // but was told about nobody has not been told about the host
        // either, and the host is the one peer a client is guaranteed to
        // have. This is the check that would have caught the host being
        // invisible in every client's roster - the roster is otherwise
        // never consulted by an automated run, only by a person looking at
        // a window.
        if (client->PeerCount() == 0) {
            std::fprintf(stderr,
                         "jamn_app: net session joined but was never told about the host\n");
            return 8;
        }
    }
    if (delivered == 0 || noteOns == 0 || noteOffs == 0) {
        std::fprintf(stderr, "jamn_app: net session connected but exchanged no notes\n");
        return 4;
    }
    if (!held.empty()) {
        std::fprintf(stderr, "jamn_app: net session left %zu stuck note(s)\n", held.size());
        return 5;
    }
    if (stats.packetsRejected != 0 || stats.packetsFromUnknownPeer != 0 || stats.notesDroppedAtCrossing != 0 ||
        stats.sendsFailed != 0 || stats.packetsTooLarge != 0 || stats.localEventsDropped != 0) {
        std::fprintf(stderr, "jamn_app: net session runtime reported a fault\n");
        return 6;
    }
    return 0;
}

// Two deterministic checks, neither timing-dependent:
//  (a) can the platform backend be opened and closed without crashing?
//      Passes whether or not this machine has a sound card - which outcome
//      is not the assertion.
//  (b) does the shipped signal path run? A fixed block count through the
//      JUCE-free fake device, so it's deterministic regardless of (a).
//      Never run a fixed block count on the real device - that would be
//      timing-dependent and flaky.
//
// A third check runs only when --listen or --connect was given: the net
// session above. Without one of those flags this path behaves exactly as it
// did before, which is what keeps jamn_app_smoke a device check rather than
// a network one.
int RunHeadless(int argc, char* argv[], const NetOptions& netOptions) {
    // AudioDeviceManager reaches into MIDI device enumeration and
    // AsyncUpdater internally, both of which assert that a MessageManager
    // exists and that the calling thread is the message thread - true even
    // though this path never opens a window. This is JUCE's own documented
    // fix for exactly this: "particularly handy... at the beginning of a
    // console app's main()".
    juce::ScopedJuceInitialiser_GUI juceInitialiser;

    // Before anything else, so a listening socket is bound within
    // milliseconds of process start rather than after however long this
    // machine takes to open and close an audio device. Declared first, so
    // it also outlives everything the net session builds on top of it.
    jamn::net::EnetTransport transport;
    if (netOptions.role != NetOptions::Role::kNone && !OpenTransport(transport, netOptions)) return 2;

    const DeviceOptions& deviceOptions = g_deviceOptions;
    // Before the device, and before any hold - see CheckBenchJsonPathWritable.
    if (!deviceOptions.benchJsonPath.empty()) {
        const std::string pathError = CheckBenchJsonPathWritable(deviceOptions.benchJsonPath);
        if (!pathError.empty()) {
            std::fprintf(stderr, "jamn_app: --bench-json: %s\n", pathError.c_str());
            return 3;
        }
    }

    // Declared in this order so the device is destroyed before audio, same
    // as JamnApplication below - the audio thread must never touch a dead
    // JamAudio.
    jamn::dsp::JamAudio audio;
    jamn::platform::JuceAudioDevice device;

    // The gain and the trigger go *inside* the prepare lambda, not before
    // Open, and the ordering is load-bearing rather than stylistic.
    // MasterBus::Prepare does currentGain_ = targetGain_, so SetGain before
    // Prepare starts flat at 0.5 while SetGain after it ramps 1.0 -> 0.5
    // over ramp::kRampSeconds - two different signals. This reproduces the
    // Prepare -> SetGain -> Trigger sequence of the FileAudioDevice render
    // below exactly, so the two are comparable sample for sample.
    //
    // prepare_ fires from audioDeviceAboutToStart with no callback in
    // flight and before any block, so the trigger is still drained on the
    // first Process and the blip starts at frame 0.
    const bool blip = deviceOptions.blip;
    const std::string error =
        device.Open(2,
                    [&audio, blip](double sampleRate, int) {
                        audio.Prepare(sampleRate);
                        if (blip) {
                            audio.SetGain(0.5f);
                            audio.Trigger();
                        }
                    },
                    [&audio](float* const* out, int numChannels, int numFrames) {
                        audio.Process(out, numChannels, numFrames);
                    },
                    deviceOptions.blockSize, deviceOptions.sampleRate, deviceOptions.name);
    std::printf("jamn_app --headless: audio device: %s\n",
                error.empty() ? device.deviceName().c_str() : error.c_str());
    if (error.empty()) {
        // Without a hold the device opened and closed inside a millisecond
        // and the timing reading below had nothing in it.
        //
        // Sliced rather than one long sleep, for two reasons that only
        // showed up once somebody ran a real soak: a five-minute run that
        // prints nothing looks indistinguishable from a hang, and Ctrl-C
        // during one threw away the entire measurement. Phase 0's xrun
        // acceptance is five minutes and criterion #5's soak is sixty, so
        // "interrupting loses everything" is not a small wart.
        HoldDeviceOpen(deviceOptions.holdMs, &device, deviceOptions.frames);
    }
    device.Close();
    PrintBlockTiming(device);
    // Failing to produce a file the caller explicitly asked for is a
    // failure of the run, so it is reported as one - but only after the
    // reading has been printed, so an unwritable path never costs the
    // measurement itself.
    bool benchJsonOk = true;
    if (!deviceOptions.benchJsonPath.empty()) {
        benchJsonOk = WriteBenchJson(device, deviceOptions.benchJsonPath,
                                     g_interrupted.load(std::memory_order_relaxed));
    }

    // The reset is load-bearing once --device-blip exists, and a no-op
    // without it. MasterBus::Prepare does currentGain_ = targetGain_, and
    // the device path above has already left targetGain_ at 0.5 - so
    // without this the render below starts flat at 0.5 while the device
    // path ramped 1.0 -> 0.5, and the two are no longer the same signal.
    // With no blip, targetGain_ is still 1.0 here and this changes nothing,
    // so jamn_app_smoke and every existing --out render stay byte-identical.
    audio.SetGain(1.0f);
    audio.Prepare(48000.0);
    audio.SetGain(0.5f);
    audio.Trigger();

    jamn::core::FileAudioDevice fake(2, 128);
    if (const char* path = FindOption(argc, argv, "--out")) {
        fake.SetOutputPath(path);
    }
    fake.Process(256, [&audio](float* const* out, int numChannels, int numFrames) {
        audio.Process(out, numChannels, numFrames);
    });

    std::printf("jamn_app --headless: rendered 256 blocks of 128 frames\n");

    if (netOptions.role != NetOptions::Role::kNone) {
        const int netResult = RunHeadlessNetSession(transport, netOptions);
        // A net-session failure is the more specific finding, so it wins.
        return netResult != 0 ? netResult : (benchJsonOk ? 0 : 3);
    }
    return benchJsonOk ? 0 : 3;
}

class MainWindow final : public juce::DocumentWindow {
public:
    MainWindow(const juce::String& name, std::unique_ptr<juce::Component> content)
        : DocumentWindow(name,
                          juce::Desktop::getInstance().getDefaultLookAndFeel().findColour(
                              juce::ResizableWindow::backgroundColourId),
                          DocumentWindow::allButtons) {
        setUsingNativeTitleBar(true);
        setContentOwned(content.release(), true);
        centreWithSize(getWidth(), getHeight());
        setVisible(true);
    }

    void closeButtonPressed() override {
        juce::JUCEApplication::getInstance()->systemRequestedQuit();
    }
};

// Parsed once in main(), before any JUCE machinery starts. JUCE constructs
// the application object itself through a function pointer taking no
// arguments, so the options have to reach it through something main() can
// fill in first - and its own getCommandLineParameterArray() would mean
// parsing argv twice, in two spellings that could drift apart.
NetOptions g_netOptions;


class JamnApplication final : public juce::JUCEApplication {
public:
    JamnApplication() : netOptions_(g_netOptions) {}

    const juce::String getApplicationName() override { return "JamN"; }
    const juce::String getApplicationVersion() override { return JAMN_VERSION_STRING; }

    // True, and it has to be. Running a host and a client on one box is
    // not a developer convenience here - it is how criterion #1's clock
    // reading is taken and how a remote note is heard at all before a
    // second machine is involved. This was JUCE's template default of
    // false until 2026-08-15, which made the second process print
    // "Another instance is running" and quit before opening anything.
    // Nothing here is single-instance anyway: each process binds its own
    // port, and sharing the audio device is the OS's problem, not ours.
    bool moreThanOneInstanceAllowed() override { return true; }

    void initialise(const juce::String&) override {
        // Said now rather than at shutdown, where it would be found only
        // after a whole session had been played and would take that
        // session's reading with it. Not fatal, on the same stance as a
        // missing sound card: the window still opens and the controls
        // still work - the player just gets a chance to fix the path and
        // restart before playing anything.
        if (!g_deviceOptions.benchJsonPath.empty()) {
            const std::string pathError = CheckBenchJsonPathWritable(g_deviceOptions.benchJsonPath);
            if (!pathError.empty()) {
                std::fprintf(stderr, "jamn_app: --bench-json: %s - this run's reading will not be saved\n",
                             pathError.c_str());
            }
        }

        // Both lambdas below run on the message thread and nowhere else -
        // that is the single-producer half of JamAudio's trigger ring's
        // SpscRing contract.
        // One instrument per strip, assigned once and never reassigned. A
        // slot's peer changes over a session but its instrument need not:
        // what has to be cleaned up when a peer goes is the sounding
        // notes, and AudioRuntime already emits an all-notes-off for that.
        for (std::size_t slot = 0; slot < jamn::core::kMaxPeers; ++slot) {
            audio_.peers().strip(slot).SetInstrument(&peerInstruments_[slot]);
        }
        // Outside the mixer, so no peer's mute or solo can silence the
        // player to themselves - see JamAudio::SetLocalInstrument.
        audio_.SetLocalInstrument(&localInstrument_);

        const std::string error = device_.Open(
            2,
            [this](double sampleRate, int blockSize) {
                audio_.Prepare(sampleRate);
                for (auto& instrument : peerInstruments_) instrument.Prepare(sampleRate);
                localInstrument_.Prepare(sampleRate);
                audioSession_.Prepare(sampleRate, blockSize);
                audioFrames_ = 0;
            },
            [this](float* const* out, int numChannels, int numFrames) {
                DispatchNotes(numFrames);
                audio_.Process(out, numChannels, numFrames);
            },
            g_deviceOptions.blockSize, g_deviceOptions.sampleRate, g_deviceOptions.name);

        // **The diagnostics panel needs this, not just the log.**
        // AudioRuntime::Service runs only from the device callback, so with
        // no device nothing is ever published and every number the panel
        // could show would be a permanent zero - which reads as broken
        // timing rather than as a missing sound card.
        audioDeviceOpen_ = error.empty();

        if (!error.empty()) {
            // No sound card is not a fatal condition - the window still
            // opens and the controls still work, they just make no noise.
            // This dev box is exactly that machine.
            DBG("JamN: audio device unavailable: " << error);
            audio_.Prepare(48000.0);
        }

        auto content = std::make_unique<jamn::ui::JamWindowContent>();
        content->onButtonClicked = [this] {
            audio_.Trigger();
            PlayNote();
        };
        content->onGainChanged = [this](float gain) { audio_.SetGain(gain); };
        // Both go to the same entry point the computer keyboard will, so
        // a mouse-played note is indistinguishable from a typed one by
        // the time it reaches the ring.
        content->onNotePressed = [this](std::uint8_t pitch) {
            SubmitLocalNote(jamn::proto::NoteEventKind::kNoteOn, pitch);
        };
        content->onNoteReleased = [this](std::uint8_t pitch) {
            SubmitLocalNote(jamn::proto::NoteEventKind::kNoteOff, pitch);
        };
        // Local only, and deliberately: panic silences this machine, it
        // does not reach across the wire and mute anyone else's playing.
        content->onPanicClicked = [this] { audioSession_.RequestPanic(); };
        // A pull, so the net thread never reaches a Component. The bus
        // outlives the panel: it is a member declared before window_, and
        // shutdown() resets window_ last of all - after net_ and session_,
        // so the publisher is already gone when the reader dies.
        content->SetSessionSnapshotSource([this] { return snapshotBus_.Read(); });
        // Same shape, different producer: this one drains a ring the *audio*
        // thread fills. audioSession_ is declared before window_ and
        // shutdown() resets window_ last, so the producer outlives the
        // reader here too.
        content->SetDiagnosticsSnapshotSource([this] { return ReadDiagnostics(); });
        content->onSessionPollTick = [this] { OnSessionPollTick(); };
        content->onTextEntryFocusChanged = [this](bool hasFocus) { OnTextEntryFocusChanged(hasFocus); };
        content->onJoinRequested = [this](const std::string& address) { JoinFromWindow(address); };
        // The slider is constructed with dontSendNotification (see
        // jam_window_content.cpp), so onGainChanged never fires on its
        // own for the initial value - without this, MasterBus would sit
        // at its own default (unity) while the slider displays kDefaultGain.
        audio_.SetGain(jamn::ui::JamWindowContent::kDefaultGain);
        // Borrowed, not owned - the window takes ownership below and
        // outlives every callback that reaches back through this.
        content_ = content.get();
        window_ = std::make_unique<MainWindow>(getApplicationName(), std::move(content));

        StartKeyCapture();
        StartNetSession(netOptions_);
    }

    void shutdown() override {
        // Reverse of the order these came up in, and it is not merely
        // tidiness. Three participants borrow downward - net_ borrows
        // runtime_, which borrows transport_, and since T5.3 the **audio
        // thread borrows runtime_ too**, through DispatchNotes. So
        // both threads have to be stopped before runtime_ is destroyed,
        // and each stop is a join in its own way: NetThread::Stop() joins
        // the net thread, and Close() cannot return while an audio
        // callback is in flight (JUCE takes the same lock the callback
        // holds).
        //
        // device_.Close() sat *below* runtime_.reset() until 2026-08-15,
        // which was correct right up until T5.3 gave the audio callback a
        // reason to touch runtime_ - after which it was a use-after-free
        // that a null check happened to mask most of the time.
        // First: its callbacks reach SubmitLocalNote, which touches
        // audioSession_ and runtime_, so nothing may still be arriving
        // from the keyboard once either of those is being torn down.
        keyCapture_.Stop();
        // Alongside it, and for the same reason: the panel's tick reaches
        // OnSessionPollTick, and nothing of ours should run part-way
        // through this function. window_ is reset last, at the bottom, so
        // without this the timer would keep firing across every line
        // below - including one that could raise a dialog on the way out.
        if (content_ != nullptr) content_->StopSessionPolling();
        net_.reset();
        // After net_, never before: the net thread is the only thing that
        // reaches this, so it cannot go while that thread might still be
        // running. Before transport_, which it borrows.
        session_.reset();
        device_.Close();
        runtime_.reset();
        transport_.reset();
        // After Close(), never before - both reads are only safe once no
        // callback can be in flight. This is the one reading that comes
        // from a real GUI session rather than --headless's hold, so it is
        // the one that reflects a device driven for as long as somebody
        // actually played.
        PrintBlockTiming(device_);
        // Here as well as in --headless, and this is the more valuable of
        // the two: a GUI run's reading comes from a device driven for as
        // long as somebody actually played, rather than a fixed hold.
        // g_interrupted is never set on this path - a window close is not
        // an interruption - so the run is always reported as complete.
        if (!g_deviceOptions.benchJsonPath.empty() &&
            !WriteBenchJson(device_, g_deviceOptions.benchJsonPath, /*interrupted=*/false)) {
            setApplicationReturnValue(3);
        }
        PrintAudioSessionStats(audioSession_);
        window_.reset();
    }

    void systemRequestedQuit() override { quit(); }

private:
    // Fixed, because T6.1 has no velocity: nothing that reaches
    // SubmitLocalNote can express one yet - a computer key is down or it
    // is not - so inventing a curve here would be a number with no input
    // behind it.
    static constexpr std::uint8_t kLocalVelocity = 100;

    // How long a connect may go unanswered before the panel says so.
    // Longer than ENet's own give-up, so a real kDisconnected is preferred
    // whenever one arrives and this only fires when nothing ever will. The
    // exact ENet figure is worth measuring at the machine rather than
    // asserted here.
    static constexpr std::int64_t kConnectDeadlineMs = 8000;

    // **The one message-thread entry point every local input source
    // funnels through**, and the reason the ring below it needs no merge
    // step: AudioRuntime's local-monitoring ring is a single-producer
    // SpscRing, and "single producer" holds because every source arrives
    // here first. The button is the only source today; T6.1's keyboard
    // capture and mouse strip join it here rather than beside it.
    void SubmitLocalNote(jamn::proto::NoteEventKind kind, std::uint8_t pitch) {
        jamn::proto::NoteEvent event;
        event.kind = kind;
        event.a = pitch;
        // A note-off leaves velocity at zero, the way this path always
        // did - the field means nothing for one, and the wire bytes stay
        // what they were.
        if (kind == jamn::proto::NoteEventKind::kNoteOn) event.b = kLocalVelocity;

        // Monitoring first, and not for the microseconds: it is the half
        // that has to happen whether or not there is a session at all. A
        // player running solo still hears themselves.
        audioSession_.SubmitLocalNote(event);

        if (jamn::engine::PeerRuntime* runtime = runtime_.get(); runtime != nullptr) {
            runtime->SubmitLocalEvent(event, NowUs());
        }
    }

    // Plays one note locally and sends it to every peer. Still a button
    // and still not T6.1's real input path - that is per-OS raw scan codes
    // with 6-key rollover - but it now goes through the same entry point
    // that path will, so what it exercises is the real thing rather than a
    // stand-in.
    //
    // The local blip still sounds through BlipVoice as it always did,
    // separately: that one proves the device, this one proves the note.
    void PlayNote() {
        // Walks a pentatonic rather than repeating one pitch, so several
        // clicks are audibly distinct - "did the note arrive" is a much
        // harder question to answer when every note is the same one, and
        // "land musically" is the actual acceptance being served.
        static constexpr std::uint8_t kScale[] = {60, 62, 64, 67, 69, 72};
        const std::uint8_t pitch = kScale[nextNote_ % (sizeof(kScale) / sizeof(kScale[0]))];
        ++nextNote_;

        SubmitLocalNote(jamn::proto::NoteEventKind::kNoteOn, pitch);

        // The note-off goes out on its own, later, from the message thread
        // - the only thread allowed to submit. Sending it now with a future
        // timestamp would be the obvious shortcut and the wrong one: the
        // burst assembler would ship both in the same burst and the
        // receiver would schedule a note that is already over.
        juce::Timer::callAfterDelay(
            250, [this, pitch] { SubmitLocalNote(jamn::proto::NoteEventKind::kNoteOff, pitch); });
    }

    // The audio thread, at block start, and the entire jamn_app half of
    // T5.3 and T6.1. Everything with a decision in it - draining the
    // crossing and the local ring, converting out of the sender's
    // timebase, scheduling, the re-lock flush - is AudioRuntime's, in a
    // JUCE-free module that `ctest -L fast` and both sanitizer presets can
    // see. What is left here is turning a NoteEvent into an instrument
    // call, because only this module links both jamn_engine and jamn_dsp.
    //
    // **Runs with or without a session.** It returned early on a null
    // runtime until T6.1, which was right while every note was somebody
    // else's; local monitoring is not, so the early return would now make
    // a solo player silent. AudioRuntime::Service takes the null.
    //
    // **Reads runtimeForAudio_, never runtime_.** The owning unique_ptr is
    // the message thread's, and until T6.2b the read of it here was a
    // documented benign race: initialise() opened the device before
    // StartNetSession() assigned it, once, early. Joining from the window
    // turns that single early write into one that can land at any moment
    // while this callback is running, so it stops being benign by
    // inspection and gets the atomic that comment already prescribed.
    // Neither sanitizer preset can see this file - both are core-only
    // scope - so the reasoning is written down rather than left to a tool
    // that will not run on it.
    void DispatchNotes(int numFrames) {
        jamn::engine::PeerRuntime* runtime = runtimeForAudio_.load(std::memory_order_acquire);

        // Its own frame counter and clock read rather than
        // JuceAudioDevice's: the device's pair is a measurement taken for
        // reporting, and reaching into another object's audio-thread state
        // from inside its callback would be safe only by an argument about
        // call ordering. Both are one add and one clock read.
        const std::int64_t steadyNs = NowNs();
        const std::int64_t blockFirstFrame = audioFrames_;
        audioFrames_ += numFrames;

        std::array<jamn::engine::AudioRuntime::Note, jamn::engine::AudioRuntime::kMaxNotesPerBlock> notes;
        const std::size_t count =
            audioSession_.Service(runtime, blockFirstFrame, steadyNs, notes.data(), notes.size());

        for (std::size_t index = 0; index < count; ++index) {
            const jamn::engine::AudioRuntime::Note& note = notes[index];

            // **Slot first, peer id second.** Local input owns no slot, so
            // a note that has one belongs to a strip; a note without one is
            // the local monitor's if its peer says so, and skipped
            // otherwise (a remote note whose peer had already left its
            // slot). EventScheduler::kLocalPeerId and PeerRuntime::kNoPeer
            // are distinct values now, so peer id alone would also route
            // this correctly - the order is kept because the slot is still
            // the more direct answer to "whose strip is this," not because
            // testing peer id first would misroute anything anymore.
            jamn::dsp::IInstrument* instrument = nullptr;
            if (note.slot < jamn::core::kMaxPeers) {
                instrument = audio_.peers().strip(note.slot).instrument();
            } else if (note.peer == jamn::engine::EventScheduler::kLocalPeerId) {
                instrument = &localInstrument_;
            }
            if (instrument == nullptr) continue;

            switch (note.event.kind) {
                case jamn::proto::NoteEventKind::kNoteOn:
                    instrument->NoteOn(note.event.a, note.event.b);
                    break;
                case jamn::proto::NoteEventKind::kNoteOff:
                    instrument->NoteOff(note.event.a);
                    break;
                case jamn::proto::NoteEventKind::kAllNotesOff:
                    instrument->AllNotesOff();
                    break;
            }
        }
    }

    // The computer keyboard, wired to the same entry point the piano
    // uses. Everything with a decision in it - rollover, auto-repeat,
    // which key is which note - is KeyNoteInput's, in a class with no
    // JUCE and no OS types that `ctest -L app` can see; what is left here
    // is handing its events on.
    //
    // Called after the window exists, because the handle it needs is the
    // window's. Not fatal if it fails or if this platform has no backend
    // yet: the window still opens and the piano still plays, the same
    // stance as a missing sound card.
    void StartKeyCapture() {
        std::size_t rawCodeCount = 0;
        const std::uint32_t* rawCodes = jamn::platform::KeyCapture::LayoutRawCodes(rawCodeCount);
        // stderr rather than DBG for all three of these: DBG compiles out
        // of a release build, and "why is the keyboard doing nothing" is
        // exactly the question someone asks of a build they did not
        // compile themselves.
        if (rawCodes == nullptr || rawCodeCount == 0) {
            std::fprintf(stderr, "jamn_app: no keyboard capture backend on this platform - the piano still plays\n");
            return;
        }

        std::array<jamn::platform::KeyBinding, jamn::platform::kKeyPositions> bindings{};
        const std::size_t bound =
            jamn::platform::BuildBindings(rawCodes, rawCodeCount, bindings.data(), bindings.size());
        keyInput_.SetBindings(bindings.data(), bound);

        juce::ComponentPeer* peer = window_ != nullptr ? window_->getPeer() : nullptr;
        if (peer == nullptr) {
            std::fprintf(stderr, "jamn_app: no window peer - keyboard input unavailable\n");
            return;
        }

        const std::string error = keyCapture_.Start(
            peer->getNativeHandle(),
            [this](std::uint32_t rawCode, bool pressed) {
                // Dropped entirely rather than fed to keyInput_: swallowing
                // only the note would leave the key recorded as held, and
                // the release that never came would be a stuck note.
                // OnTextEntryFocusChanged already released whatever was
                // down when focus arrived.
                if (textEntryHasFocus_) return;

                jamn::platform::KeyNoteInput::Event event;
                if (!keyInput_.OnKey(rawCode, pressed, event)) return;
                SubmitLocalNote(event.kind == jamn::platform::KeyNoteInput::Event::Kind::kNoteOn
                                    ? jamn::proto::NoteEventKind::kNoteOn
                                    : jamn::proto::NoteEventKind::kNoteOff,
                                event.pitch);
            },
            [this] {
                // Focus lost with keys down. Their releases will never
                // arrive, so they are ended here rather than left ringing
                // until the window comes back.
                ReleaseAllHeldKeys();
            });

        if (!error.empty()) {
            std::fprintf(stderr, "jamn_app: keyboard capture unavailable: %s - the piano still plays\n",
                         error.c_str());
        }
    }

    // True if a session is now starting. **Join once per run**, and the
    // reason is structural rather than cautious: EnetTransport::Connect
    // creates its host with a single peer slot and ENet is single-threaded,
    // so a second attempt from this thread would both race the net thread
    // inside Poll and have no slot to use.
    //
    // The build order below is the constraint that makes a deferred join
    // safe at all - transport_ -> runtime_ -> session_ -> the host's own
    // peer id -> publish -> net_->Start() - and it is exactly the order
    // this function already ran in when it could only be called from
    // initialise().
    bool StartNetSession(const NetOptions& options) {
        if (transport_ != nullptr) return false;
        if (options.role == NetOptions::Role::kNone) return false;

        netOptions_ = options;
        transport_ = std::make_unique<jamn::net::EnetTransport>();
        if (!OpenTransport(*transport_, options)) {
            // Same stance as a missing sound card: the window still opens
            // and the local controls still work, they just have nobody to
            // play with.
            //
            // Retryable, unlike everything after this point: the ENetHost
            // died with the transport, so the slot argument above does not
            // apply and the join control stays live. The panel says so;
            // this path is also the only failure the snapshot bus can never
            // carry, since nothing ever reached the net thread.
            transport_.reset();
            return false;
        }
        runtime_ = std::make_unique<jamn::engine::PeerRuntime>(*transport_, NowUs());
        // Before net_->Start(), and it has to be: once the thread is running
        // a kConnected can arrive at any moment, and a client that has not
        // yet been given somewhere to send its Join would miss it.
        session_ = std::make_unique<SessionSide>(*transport_, options, &snapshotBus_);
        // A host assigns ids and is never assigned one, so nothing else
        // would ever set this and its packets would go out stamped 0 while
        // it announces itself as kHostPeerId. Still on the message thread
        // and still before net_->Start(), so this is not a cross-thread
        // write to a plain field the net thread reads.
        if (session_->IsHost()) runtime_->SetLocalPeerId(jamn::core::kHostPeerId);
        runtime_->SetPeerEventCallback([this](jamn::net::PeerId link, jamn::net::PeerEvent event) {
            session_->OnPeerEvent(link, event);
        });
        runtime_->SetControlPacketCallback(
            [this](jamn::net::PeerId from, jamn::core::ByteReader& packet) {
                session_->OnControlPacket(*runtime_, from, packet);
            });
        // Released here, and the position is the whole point: after the
        // runtime and both its callbacks are fully built, and before any
        // other thread exists that could observe it. Same reasoning as the
        // session_ line above.
        runtimeForAudio_.store(runtime_.get(), std::memory_order_release);
        net_ = std::make_unique<jamn::engine::NetThread>(*runtime_);
        net_->Start();
        // The audio thread drains runtime_->crossing() from
        // DispatchNotes above, which is the only consumer - the
        // single-consumer half of NoteCrossing's SPSC contract.

        // Armed for a client only. A host has nothing to wait for, and the
        // deadline exists because SessionClient cannot report one: it
        // ignores a kDisconnected for any link that is not hostLink_, and
        // hostLink_ is only set on kConnected - so an address that never
        // answers leaves its failure at kNone forever, and the client is
        // never even told which address it is dialling.
        joinDeadlineUs_ =
            options.role == NetOptions::Role::kConnect ? NowUs() + kConnectDeadlineMs * 1000 : 0;
        return true;
    }

    // The window's Join. Parses with ParseHostPort rather than a second
    // parser of its own, so the CLI's --connect and this field accept
    // exactly the same spellings - which is what that function's own
    // comment asked for.
    void JoinFromWindow(const std::string& address) {
        // Should be unreachable - the panel disables its controls for
        // every state but kSolo - but the wrong message is worse than none
        // if it ever is not.
        if (transport_ != nullptr) return;

        NetOptions options;
        options.role = NetOptions::Role::kConnect;
        if (!ParseHostPort(address.c_str(), options.host, options.port)) {
            ReportAddressError("Not a host:port address: " + address);
            return;
        }
        if (!StartNetSession(options)) {
            ReportAddressError("Could not reach " + address + ". Try another address.");
        }
    }

    void ReportAddressError(const std::string& message) {
        if (content_ != nullptr) content_->SetSessionAddressError(message);
    }

    // The message thread's tick, fired by the session panel's timer before
    // it pulls the snapshot - so a deadline that expires here is displayed
    // on this tick rather than the next.
    void OnSessionPollTick() {
        CheckConnectDeadline();
        MaybeShowRefusal();
    }

    void CheckConnectDeadline() {
        if (joinDeadlineUs_ == 0) return;
        // Anything the net thread published moved us out of kConnecting and
        // carries better information than this guess does.
        if (snapshotBus_.state() != jamn::ui::SessionSnapshot::State::kConnecting) {
            joinDeadlineUs_ = 0;
            return;
        }
        if (NowUs() < joinDeadlineUs_) return;

        // The one place the message thread writes the bus. Not a
        // synchronisation problem - every field is atomic - but it does
        // mean two writers, so it is deliberately last-write-wins: a real
        // kConnected or a refusal arriving afterwards overwrites this and
        // should, being the truth rather than a timeout.
        joinDeadlineUs_ = 0;
        snapshotBus_.PublishState(jamn::ui::SessionSnapshot::State::kNoAnswer);
    }

    // A refusal is the one outcome the status line is not enough for: it is
    // terminal for the run, and the reason (a protocol major this build
    // cannot speak) is something the player has to act on outside JamN.
    //
    // Noticed on this tick rather than pushed from the net thread through
    // MessageManager::callAsync: a lambda capturing `this` cannot be
    // cancelled, and unlike PlayNote's 250ms callAfterDelay a dialog can
    // outlive shutdown. One crossing, no dangling `this`, and "cannot fire
    // twice" is a message-thread flag rather than an argument about timing.
    //
    // kNoAnswer and kSessionEnded deliberately get no dialog: one is this
    // process's own guess, and the other is somebody closing their window.
    void MaybeShowRefusal() {
        if (shownRefusal_) return;
        if (snapshotBus_.state() != jamn::ui::SessionSnapshot::State::kRefused) return;

        const jamn::ui::SessionSnapshot snapshot = snapshotBus_.Read();
        const std::string message = jamn::ui::RefusalMessage(
            snapshot.outcome, snapshot.hostProtoMajor, snapshot.ourProtoMajor);
        if (message.empty()) return;

        shownRefusal_ = true;
        // No callback at all, deliberately - see above.
        juce::NativeMessageBox::showMessageBoxAsync(juce::MessageBoxIconType::WarningIcon,
                                                    "JamN: could not join", message);
    }

    // Every held key released and no new ones accepted while the join
    // field has focus. KeyCapture selects key events on the X11 *window*,
    // not on whichever JUCE child has keyboard focus, so without this every
    // digit typed into an address would also play a note.
    void OnTextEntryFocusChanged(bool hasFocus) {
        textEntryHasFocus_ = hasFocus;
        if (hasFocus) ReleaseAllHeldKeys();
    }

    void ReleaseAllHeldKeys() {
        std::array<jamn::platform::KeyNoteInput::Event, jamn::platform::KeyNoteInput::kMaxHeldKeys> released{};
        const std::size_t count = keyInput_.ReleaseAll(released.data(), released.size());
        for (std::size_t index = 0; index < count; ++index) {
            SubmitLocalNote(jamn::proto::NoteEventKind::kNoteOff, released[index].pitch);
        }
    }

    // Message thread, on the window's poll tick, and the only place that sees
    // both the engine's snapshot and the panel's - the same mapping job
    // SessionSnapshotBus does for the roster, and for the same no-edge
    // reason (jamn_ui links only JUCE).
    //
    // **Drains to the newest and keeps it.** The ring refuses a push when
    // full rather than overwriting, so a reader that skipped ticks would come
    // back to the oldest snapshots it ever had - and a tick that finds
    // nothing new should redisplay what it last had rather than blank the
    // panel, since producer and consumer both run at ~10Hz and will not stay
    // in step.
    jamn::ui::DiagnosticsSnapshot ReadDiagnostics() {
        static_assert(jamn::ui::DiagnosticsSnapshot::kMaxRows == jamn::core::kMaxPeers,
                      "the diagnostics panel's row array must hold every peer the engine can");

        jamn::engine::AudioRuntime::DiagnosticsSnapshot fresh;
        bool arrived = false;
        while (audioSession_.PopDiagnostics(fresh)) arrived = true;

        if (arrived) {
            // Rebuilt rather than patched, so a departed peer's row cannot
            // survive as a leftover on this side of the mapping either.
            diagnostics_ = jamn::ui::DiagnosticsSnapshot{};
            diagnostics_.haveData = true;
            diagnostics_.scheduledCount = fresh.scheduledCount;
            diagnostics_.heldCount = fresh.heldCount;
            diagnostics_.notesRejectedByScheduler = fresh.notesRejectedByScheduler;
            diagnostics_.peersExhausted = fresh.peersExhausted;

            for (std::size_t slot = 0; slot < jamn::core::kMaxPeers; ++slot) {
                const jamn::engine::AudioRuntime::PeerDiagnostics& row = fresh.peers[slot];
                // kNoPeer becomes a `present` flag here: jamn_ui cannot see
                // the reserved id to compare against, so this is the one
                // place that knows what an empty slot looks like.
                if (row.peer == jamn::engine::PeerRuntime::kNoPeer) continue;

                jamn::ui::DiagnosticsRow& out = diagnostics_.rows[slot];
                out.present = true;
                out.peerId = row.peer;
                out.p99TransitUs = row.p99TransitUs;
                out.playoutTargetUs = row.playoutTargetUs;
                out.publishedOffsetUs = row.publishedOffsetUs;
                out.offsetLocked = row.offsetLocked;
                out.inboundDepth = row.inboundDepth;
                out.inboundDropped = row.inboundDropped;
                out.lateDrops = row.lateDrops;
            }
        }

        // Stamped every tick rather than once with the rest: it is the field
        // that explains why no snapshot ever arrives, so it has to be right
        // on the ticks where nothing did.
        diagnostics_.audioDeviceOpen = audioDeviceOpen_;
        return diagnostics_;
    }

    // Declaration order is load-bearing twice over: device_ is destroyed
    // before audio_, so the audio thread can never touch a dead JamAudio;
    // and net_ is destroyed before runtime_ and transport_, so the net
    // thread can never touch either of those dead. shutdown() does both
    // explicitly - this is the backstop, not the mechanism.
    NetOptions netOptions_;
    jamn::dsp::JamAudio audio_;
    // One per strip, so their lifetime is the application's - a strip
    // holds a borrowed pointer and must never outlive what it points at.
    // Declared before device_ for the same reason audio_ is: the audio
    // thread must never reach a destroyed instrument.
    std::array<jamn::dsp::TestToneInstrument, jamn::core::kMaxPeers> peerInstruments_;
    // The player's own monitoring. Same type as a peer's for now, and
    // owned here for the same lifetime reason - JamAudio holds a borrowed
    // pointer to it and the audio thread must never reach it destroyed.
    jamn::dsp::TestToneInstrument localInstrument_;
    jamn::engine::AudioRuntime audioSession_;
    // The panel's view of audioSession_'s ring, kept between ticks because
    // the two run at the same rate and will not stay in step. Message thread
    // only, and declared here so it outlives window_ the way snapshotBus_
    // does.
    jamn::ui::DiagnosticsSnapshot diagnostics_;
    // Whether device_.Open succeeded. The panel says so rather than showing a
    // table of permanent zeroes.
    bool audioDeviceOpen_ = false;
    // Audio thread only, reset at every device start.
    std::int64_t audioFrames_ = 0;
    // Message thread only - which button clicks are.
    std::size_t nextNote_ = 0;
    jamn::platform::JuceAudioDevice device_;
    // Declared before window_, so it is destroyed after it: the capture's
    // callbacks reference this object, and its own destructor stops them
    // - but the window they watch must not have gone first.
    jamn::platform::KeyNoteInput keyInput_;
    jamn::platform::KeyCapture keyCapture_;
    // Before window_, so it is destroyed after it: the panel polls this
    // from its timer, and the panel dies with the window.
    SessionSnapshotBus snapshotBus_;
    // Message thread. Non-zero only while a connect is outstanding.
    std::int64_t joinDeadlineUs_ = 0;
    // Message thread. True while the join field has keyboard focus.
    bool textEntryHasFocus_ = false;
    // Message thread. What makes the refusal dialog fire exactly once.
    bool shownRefusal_ = false;
    std::unique_ptr<jamn::net::EnetTransport> transport_;
    std::unique_ptr<jamn::engine::PeerRuntime> runtime_;
    // What the audio thread reads instead of runtime_.get(). The owning
    // pointer stays message-thread-only; this is published once, with
    // release, after the object it points at is completely built. It is
    // never cleared: shutdown() stops both threads before runtime_ is
    // destroyed, so there is no window in which clearing it would help,
    // and a store racing a live audio callback would be the very thing
    // being fixed here.
    std::atomic<jamn::engine::PeerRuntime*> runtimeForAudio_{nullptr};
    // After transport_ and before net_, so the backstop destruction order
    // matches what shutdown() does explicitly: the net thread goes first,
    // then this, then what it borrows.
    std::unique_ptr<SessionSide> session_;
    std::unique_ptr<jamn::engine::NetThread> net_;
    std::unique_ptr<MainWindow> window_;
    // Borrowed from window_, which owns it. Null until initialise() has
    // built it, and never dangling: it dies with the window, and every
    // path that reaches it is one of the window's own callbacks.
    jamn::ui::JamWindowContent* content_ = nullptr;
};

juce::JUCEApplicationBase* CreateJamnApplication() {
    return new JamnApplication();
}

}  // namespace

// What START_JUCE_APPLICATION expands to on this platform (see
// juce_Initialisation.h), spelled out so the --headless check below can run
// before any JUCE GUI machinery starts - a contributor's machine may have
// no display, and --headless must still work there.
int main(int argc, char* argv[]) {
    if (!ParseNetOptions(argc, argv, g_netOptions)) return 2;
    g_deviceOptions = ParseDeviceOptions(argc, argv);

    for (int index = 1; index < argc; ++index) {
        if (std::strcmp(argv[index], "--list-devices") == 0) {
            return RunListDevices();
        }
        if (std::strcmp(argv[index], "--headless") == 0) {
            return RunHeadless(argc, argv, g_netOptions);
        }
    }

    juce::JUCEApplicationBase::createInstance = &CreateJamnApplication;
    return juce::JUCEApplicationBase::main(argc, const_cast<const char**>(argv));
}
