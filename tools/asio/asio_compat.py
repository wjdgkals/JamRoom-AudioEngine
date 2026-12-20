# SPDX-License-Identifier: GPL-3.0-or-later
"""Stage 4.4.2 research-only ASIO compatibility patch for a temporary checkout.

The pinned JUCE 7.0 juce_ASIO_windows.cpp uses `long` where the official
GPLv3 ASIO SDK declares ASIOInt32/ASIOBool:
- IASIO pointer parameters (MSVC C2664 at 9 call sites): retype the 7
  declarations whose addresses are passed.
- ASIOCallbacks function pointers (MSVC C2440 at 3 assignments): retype the
  3 static __cdecl callbacks' parameters and return. Bodies are unchanged;
  values still reach the existing `long` members by implicit conversion.
No casts, no SDK header edits, no warning suppression.

Usage: python asio_compat.py <sonobus-checkout> <asio-sdk-root> <asio-sdk-zip>
Fails without writing on any unexpected SonoBus, JUCE source or SDK.
"""
import hashlib
import pathlib
import re
import subprocess
import sys

SONOBUS = "35f1062dab196b9838a4bb529c4bf6592b7f5987"
SDK_ZIP_SHA256 = "ef5c3d2d6ce0ee83adfd90dad9fc1c77a7e0e82e46218312ff610919503d8da6"
SOURCE = "deps/juce/modules/juce_audio_devices/native/juce_ASIO_windows.cpp"
SOURCE_SHA256 = "bb4e5204140b8e1725091b4f18d2e5fb4bacff96c76294423d0fdbd2f0d4a4ff"  # LF-normalised; pinned file is CRLF, raw sha256 ed60311f...
PATCHED_SHA256 = "f39b8e9a53ee45bd7e92ebf4c2fe4e1d623c79ae34f27682a42126528e522fdf"  # LF-normalised

# (original line, replacement, pinned call/assignment sites).
LONG_DECLS = [
    ("    long totalNumInputChans = 0, totalNumOutputChans = 0;", "411 440 1209"),
    ("    long inputLatency = 0, outputLatency = 0;", "1013"),
    ("    long minBufferSize = 0, maxBufferSize = 0, preferredBufferSize = 0, bufferGranularity = 0;", "818 836"),
    ("        long totalInChannels = 0, totalOutChannels = 0;", "795"),
    ("        long newPreferredSize = 0;", "836"),
    ("        long numSources = numElementsInArray (clocks);", "975"),
    ("        long newInps = 0, newOuts = 0;", "1058"),
]
EDITS = [(line, line.replace("long ", "ASIOInt32 ", 1), sites) for line, sites in LONG_DECLS] + [
    ("        static ASIOTime* JUCE_ASIOCALLBACK bufferSwitchTimeInfoCallback (ASIOTime*, long index, long)",
     "        static ASIOTime* JUCE_ASIOCALLBACK bufferSwitchTimeInfoCallback (ASIOTime*, ASIOInt32 index, ASIOBool)",
     "1413"),
    ("        static void JUCE_ASIOCALLBACK bufferSwitchCallback (long index, long)",
     "        static void JUCE_ASIOCALLBACK bufferSwitchCallback (ASIOInt32 index, ASIOBool)",
     "1411"),
    ("        static long JUCE_ASIOCALLBACK asioMessagesCallback (long selector, long value, void*, double*)",
     "        static ASIOInt32 JUCE_ASIOCALLBACK asioMessagesCallback (ASIOInt32 selector, ASIOInt32 value, void*, double*)",
     "1412"),
]

# The SDK must declare exactly these pointer parameters as ASIOInt32.
SDK_SIGNATURES = [
    r"getChannels\s*\(\s*ASIOInt32\s*\*\s*\w*\s*,\s*ASIOInt32\s*\*",
    r"getLatencies\s*\(\s*ASIOInt32\s*\*\s*\w*\s*,\s*ASIOInt32\s*\*",
    r"getBufferSize\s*\(\s*ASIOInt32\s*\*\s*\w*\s*,\s*ASIOInt32\s*\*\s*\w*\s*,\s*ASIOInt32\s*\*\s*\w*\s*,\s*ASIOInt32\s*\*",
    r"getClockSources\s*\(\s*ASIOClockSource\s*\*\s*\w*\s*,\s*ASIOInt32\s*\*",
    r"getSampleRate\s*\(\s*ASIOSampleRate\s*\*",
    r"void\s*\(\s*\*\s*bufferSwitch\s*\)\s*\(\s*ASIOInt32\s*\w*\s*,\s*ASIOBool\s*\w*\s*\)",
    r"ASIOInt32\s*\(\s*\*\s*asioMessage\s*\)\s*\(\s*ASIOInt32\s*\w*\s*,\s*ASIOInt32\s*\w*\s*,"
    r"\s*void\s*\*\s*\w*\s*,\s*double\s*\*\s*\w*\s*\)",
    r"ASIOTime\s*\*\s*\(\s*\*\s*bufferSwitchTimeInfo\s*\)\s*\(\s*ASIOTime\s*\*\s*\w*\s*,"
    r"\s*ASIOInt32\s*\w*\s*,\s*ASIOBool\s*\w*\s*\)",
    r"void\s*\(\s*\*\s*sampleRateDidChange\s*\)\s*\(\s*ASIOSampleRate\s*\w*\s*\)",
]


def sha256(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def fail(message: str) -> None:
    sys.exit(f"asio_compat: {message}")


def main() -> None:
    if len(sys.argv) != 4:
        fail("usage: asio_compat.py <sonobus-checkout> <asio-sdk-root> <asio-sdk-zip>")
    root, sdk, archive = (pathlib.Path(arg) for arg in sys.argv[1:])
    head = subprocess.run(["git", "-C", str(root), "rev-parse", "HEAD"], check=True,
                          capture_output=True, text=True).stdout.strip()
    if head != SONOBUS:
        fail(f"unexpected SonoBus revision {head}")
    if sha256(archive.read_bytes()) != SDK_ZIP_SHA256:
        fail("unexpected ASIO SDK package")
    # IASIO is in iasiodrv.h, ASIOCallbacks and the typedefs in asio.h.
    header = "\n".join(path.read_text(encoding="latin-1")
                       for path in sorted((sdk / "common").glob("*.h")))
    for pattern in SDK_SIGNATURES:
        if not re.search(pattern, header):
            fail(f"SDK header does not match {pattern}")
    path = root / SOURCE
    raw = path.read_bytes()
    crlf = b"\r\n" in raw
    # Hashes are over LF-normalised text, so a CRLF checkout compares equally.
    data = raw.replace(b"\r\n", b"\n")
    if sha256(data) == PATCHED_SHA256:
        print("asio_compat: already applied")
        return
    if sha256(data) != SOURCE_SHA256:
        fail(f"unexpected {SOURCE} sha256 {sha256(data)}")
    text = data.decode("utf-8")
    for line, replacement, _ in EDITS:
        if text.count(line + "\n") != 1:
            fail(f"declaration not found exactly once: {line.strip()}")
        text = text.replace(line + "\n", replacement + "\n", 1)
    patched = text.encode("utf-8")
    if sha256(patched) != PATCHED_SHA256:
        fail(f"patched result differs from the reviewed one: {sha256(patched)}")
    path.write_bytes(patched.replace(b"\n", b"\r\n") if crlf else patched)
    print(f"asio_compat: retyped {len(LONG_DECLS)} declarations (9 IASIO calls) and 3 callbacks, "
          f"sha256 {PATCHED_SHA256}")


if __name__ == "__main__":
    main()
