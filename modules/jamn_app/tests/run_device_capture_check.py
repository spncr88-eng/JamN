#!/usr/bin/env python3
"""Prove jamn_app delivers correct audio through JUCE's real device path.

jamn_dsp_tests already covers the DSP signal deterministically through
FileAudioDevice, and jamn_app_smoke proves JuceAudioDevice opens and closes a
real device without crashing. Neither covers the bit in between: that
audioDeviceIOCallbackWithContext's bridging delivers the right samples once a
real device is driving the callback. Verifying that used to need a human at
the speakers.

This runs both paths in one process and compares them sample for sample. The
capture side needs no sound card, no kernel module, no root and no sound
server: ALSA's userspace `file` plugin over a `null` slave is a device JUCE
enumerates and opens like any other, and it writes everything played through
it to a file in exactly the headerless interleaved float32 format
FileAudioDevice already produces.

Unlike run_two_process_app.py, where the two apps score themselves, this
script does the asserting - there is no in-app verdict to lean on - and exits
nonzero on failure.

Registered as a ctest case under the `app` label, Linux only (see
modules/jamn_app/CMakeLists.txt), not run by hand.

Usage: run_device_capture_check.py <path-to-jamn_app>
"""

import array
import json
import os
import pathlib
import subprocess
import sys
import tempfile

# JUCE's own spelling for the sink, taken from the config's hint.description
# below. --device matches on the description, not the PCM name: JUCE stores
# name = description and falls back to the id only when DESC is empty.
DEVICE_DESCRIPTION = "JamN capture sink"

# What the reference render produces: 256 blocks of 128 frames, hardcoded in
# RunHeadless. The compare covers all of it - the silent tail is what proves
# nothing leaks in after the voice dies.
REFERENCE_FRAMES = 256 * 128

SAMPLE_RATE = 48000
BLOCK_SIZE = 128
CHANNELS = 2

# The backstop for a device that never starts, not the run length. The sink
# does not pace - ALSA's `null` plugin returns the whole buffer from
# avail_update - so the callback free-runs at roughly 200x real time and
# reaches the frame target in single-digit milliseconds. Held small because a
# free-running sink writes at disk speed for however long it is open.
BACKSTOP_MS = 2000

# The "it hung" bound, outside jamn_app's own --device-ms stop. ctest's
# TIMEOUT is the outer bound past this one.
TIMEOUT_SECONDS = 60.0

# Nothing legitimate produces a lead-in anywhere near this large. It exists
# so a runaway sink fails as a bad number rather than by exhausting memory.
# In samples, not frames, because that is what it is compared against.
MAX_LEAD_IN_SAMPLES = 4 * 1024 * 1024 * CHANNELS


def fail(message: str) -> None:
    print(f"run_device_capture_check: FAIL: {message}", file=sys.stderr)
    sys.exit(1)


def find_alsa_root() -> str:
    """Locate the system ALSA config the generated one has to include.

    ALSA_CONFIG_PATH *replaces* the root rather than adding to it, so without
    this include `default`, `plug` and every other standard definition vanish
    and even enumeration stops working.

    Deliberately not read from ALSA_CONFIG_PATH, even though that is the
    variable naming a root: this script *sets* that variable to its own
    generated config for the child process, so honouring an inherited value
    here would mean including whatever the caller happened to point it at -
    a fragment rather than a root on a machine that uses it that way, and
    the generated config including itself if the two ever met. The override
    below is a separate name so the two meanings cannot collide.
    """
    candidate = os.environ.get("JAMN_ALSA_ROOT_CONFIG") or "/usr/share/alsa/alsa.conf"
    if not pathlib.Path(candidate).is_file():
        fail(
            f"no ALSA root config at '{candidate}' - this check needs alsa-lib's "
            "own configuration to include. Install alsa-lib's data files, or set "
            "JAMN_ALSA_ROOT_CONFIG to where this machine keeps alsa.conf."
        )
    return candidate


def write_alsa_config(directory: pathlib.Path, capture_path: pathlib.Path) -> pathlib.Path:
    """A playback device that writes to a file instead of to hardware.

    The slave block carries no format/rate/channels fields. alsa-lib's `file`
    plugin calls snd_pcm_slave_conf with none permitted, so adding them fails
    the open with "Unknown field format" - which surfaces as JUCE reporting
    "no channels" and looks like a JUCE limitation rather than a config error.
    The format is pinned from the app side instead, via --sample-rate and
    --block-size plus JUCE's own FLOAT_LE-first preference, and the bench.json
    assertions below catch a device that refused either.
    """
    config = directory / "asound.conf"
    config.write_text(
        f"<{find_alsa_root()}>\n"
        "\n"
        "pcm.jamn_capture {\n"
        "    type file\n"
        '    slave.pcm "null"\n'
        f'    file "{capture_path}"\n'
        "    format raw\n"
        "    hint { show on\n"
        f'           description "{DEVICE_DESCRIPTION}" }}\n'
        "}\n"
    )
    return config


def run(app: str, args: list, env: dict) -> subprocess.CompletedProcess:
    try:
        return subprocess.run(
            [app] + args,
            env=env,
            capture_output=True,
            text=True,
            timeout=TIMEOUT_SECONDS,
        )
    except subprocess.TimeoutExpired:
        fail(f"jamn_app did not exit within {TIMEOUT_SECONDS}s: {' '.join(args)}")


def read_floats(path: pathlib.Path) -> array.array:
    raw = path.read_bytes()
    if len(raw) % (4 * CHANNELS) != 0:
        fail(
            f"'{path.name}' is {len(raw)} bytes, not a whole number of "
            f"{CHANNELS}-channel float32 frames - the device negotiated a "
            "format this check cannot interpret"
        )
    samples = array.array("f")
    samples.frombytes(raw)
    return samples


def first_nonzero_index(samples: array.array) -> int:
    for index, value in enumerate(samples):
        if value != 0.0:
            return index
    return -1


def main() -> int:
    if len(sys.argv) != 2:
        fail("usage: run_device_capture_check.py <path-to-jamn_app>")
    app = sys.argv[1]

    with tempfile.TemporaryDirectory(prefix="jamn_capture_") as tmp:
        directory = pathlib.Path(tmp)
        capture_path = directory / "capture.raw"
        reference_path = directory / "ref.raw"
        bench_path = directory / "bench.json"
        config = write_alsa_config(directory, capture_path)

        env = dict(os.environ)
        env["ALSA_CONFIG_PATH"] = str(config)

        result = run(
            app,
            [
                "--headless",
                "--device", DEVICE_DESCRIPTION,
                "--sample-rate", str(SAMPLE_RATE),
                "--block-size", str(BLOCK_SIZE),
                "--device-blip",
                "--device-frames", str(REFERENCE_FRAMES),
                "--device-ms", str(BACKSTOP_MS),
                "--bench-json", str(bench_path),
                "--out", str(reference_path),
            ],
            env,
        )
        if result.returncode != 0:
            fail(f"jamn_app exited {result.returncode}\n{result.stdout}\n{result.stderr}")

        # Asserted in this order so a failure names itself rather than
        # showing up as a mismatch three steps downstream.

        # 1. The device opened, and it is the sink - not the system default
        # quietly substituted, and not an error string.
        if f"audio device: {DEVICE_DESCRIPTION}" not in result.stdout:
            fail(
                "jamn_app did not open the capture sink - it reported:\n"
                + "\n".join(
                    line for line in result.stdout.splitlines() if "audio device" in line
                )
            )

        # 2. The device granted what was asked for. Open() deliberately
        # ignores setAudioDeviceSetup's return, so a refused block size or
        # rate is silent today and would invalidate the compare below without
        # ever failing on its own.
        if not bench_path.is_file():
            fail("jamn_app wrote no bench JSON")
        try:
            rows = json.loads(bench_path.read_text())["results"]
        except (ValueError, KeyError) as error:
            fail(f"bench JSON is not a readable jamn_bench document: {error}")
        if len(rows) != 1:
            fail(f"bench JSON holds {len(rows)} rows, expected exactly 1")
        row = rows[0]
        for field, expected in (
            ("block_size", BLOCK_SIZE),
            ("sample_rate_hz", SAMPLE_RATE),
            # More than one start makes the frame count meaningless: a
            # restart can bring the device back at a different block size and
            # frames accumulates across it.
            ("device_starts", 1),
        ):
            if row.get(field) != expected:
                fail(
                    f"bench JSON reports {field} = {row.get(field)!r}, expected "
                    f"{expected!r} - the device refused the request, or restarted mid-run"
                )

        if not capture_path.is_file():
            fail("the capture sink produced no file")
        capture = read_floats(capture_path)
        reference = read_floats(reference_path)

        if len(reference) != REFERENCE_FRAMES * CHANNELS:
            fail(
                f"reference render is {len(reference) // CHANNELS} frames, "
                f"expected {REFERENCE_FRAMES}"
            )

        # 3. The lead-in. The `file` plugin writes the whole ALSA ring,
        # including whatever it holds before the callback first runs, so the
        # capture opens with a silent run whose length varies from run to run
        # (110592 and 117888 frames on two consecutive runs while this was
        # being written). Aligning on the first nonzero sample is therefore
        # necessary - but the lead-in is still asserted to be exactly silent,
        # so this tolerates a variable offset without tolerating garbage.
        capture_start = first_nonzero_index(capture)
        reference_start = first_nonzero_index(reference)
        if reference_start < 0:
            fail(
                "the reference render is silent - --device-blip did not reach the "
                "FileAudioDevice path, so there is nothing to compare against"
            )
        if capture_start < 0:
            fail(
                "the capture is entirely silent. This is the failure this check "
                "exists to catch: the device path rendered nothing, and an "
                "equivalence test without this assertion would pass on it"
            )
        lead_in = capture_start - reference_start
        if lead_in < 0:
            fail(
                f"the capture's signal starts {-lead_in} samples earlier than the "
                "reference's - the two are not the same rendering"
            )
        if lead_in > MAX_LEAD_IN_SAMPLES:
            fail(f"implausible lead-in of {lead_in // CHANNELS} frames before any signal")
        if any(value != 0.0 for value in capture[:lead_in]):
            fail("the capture's lead-in is not silent - the device path emitted garbage")

        # 4. Enough was captured to compare.
        available = (len(capture) - lead_in) // CHANNELS
        if available < REFERENCE_FRAMES:
            fail(
                f"the capture holds {available} frames after its lead-in, fewer than "
                f"the {REFERENCE_FRAMES} the reference covers - the run stopped early"
            )

        segment = capture[lead_in : lead_in + len(reference)]

        # 5. The positive control, before the equivalence and not after it.
        # Without this the whole check passes on silence: --headless feeds the
        # device an un-triggered JamAudio unless --device-blip is set, and
        # comparing zeros against zeros proves nothing at all.
        peak = max(abs(value) for value in segment)
        if peak <= 0.01:
            fail(f"captured peak is {peak}, so the compare below would be silence against silence")

        # A lifetime bound, not an attack bound - worth being exact about,
        # because it is much weaker than it looks. BlipVoice has a hard
        # kLifeSeconds = 0.4 cut, so a peak at or past frame 19200 sits in
        # what must be exact silence and means the signal is not the one this
        # check thinks it is. A peak anywhere inside the voice passes. The
        # discriminating power is in the exact compare below; this only keeps
        # a grossly wrong signal from reaching it.
        voice_frames = int(0.4 * SAMPLE_RATE)
        peak_index = max(range(len(segment)), key=lambda i: abs(segment[i]))
        if peak_index // CHANNELS >= voice_frames:
            fail(
                f"captured peak sits at frame {peak_index // CHANNELS}, past the "
                f"voice's {voice_frames}-frame lifetime, where the signal must be silent"
            )

        # 6. The equivalence. Exact ==, not a tolerance, and three reasons it
        # is safe despite the two sides running on different threads - stated
        # here so nobody loosens it on a hunch:
        #   (a) No ScopedNoDenormals anywhere in JUCE's juce_audio_devices, so
        #       its ALSA thread does not set FTZ/DAZ and both paths use the
        #       same float semantics.
        #   (b) BlipVoice has a hard kLifeSeconds = 0.4 cut, so its decay is
        #       truncated at ~0.0043 and never approaches denormal range;
        #       after 19200 frames both sides are exact zeros, which
        #       JamAudio::Process writes explicitly.
        #   (c) ramp::SnapAfterBlock snaps the gain ramp to its target rather
        #       than letting a residual grind down, and MasterBus's limiter
        #       releases toward 1.0, not toward zero.
        # Verified: two consecutive runs matched all 32768 frames exactly.
        if segment != reference:
            mismatches = [i for i in range(len(reference)) if segment[i] != reference[i]]
            first = mismatches[0]
            fail(
                f"{len(mismatches)} of {len(reference)} samples differ between the "
                f"captured and rendered signal. First at sample {first} "
                f"(frame {first // CHANNELS}): captured {segment[first]!r}, "
                f"rendered {reference[first]!r}"
            )

    print(
        f"run_device_capture_check: OK - {REFERENCE_FRAMES} frames captured through "
        f"JUCE's ALSA path match the rendered reference exactly (peak {peak})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
