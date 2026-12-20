# SPDX-License-Identifier: GPL-3.0-or-later
"""Regenerate the external-source manifests from a pinned SonoBus checkout.

Usage: python3 third_party/make_manifest.py <sonobus-35f1062-tree> <out-dir>

Hashes are SHA-256 of the file with every CR byte removed, so a checkout made
with CRLF conversion (Windows) and an LF checkout give the same value. The
same normalisation is applied by cmake/VerifyManifest.cmake. Binary files
(any NUL byte; only a macOS .nib template in the JUCE build scripts) are left
out because CMake can only normalise text.
"""
import hashlib
import pathlib
import sys

SETS = {
    "aoo.sha256": ["deps/aoo/LICENSE", "deps/aoo/lib", "deps/aoo/deps/oscpack"],
    "juce.sha256": [
        "deps/juce/LICENSE.md", "deps/juce/CMakeLists.txt", "deps/juce/modules/CMakeLists.txt",
        "deps/juce/extras/Build", "deps/juce/modules/juce_core", "deps/juce/modules/juce_events",
        "deps/juce/modules/juce_audio_basics", "deps/juce/modules/juce_audio_devices",
    ],
}


def files(root, entry):
    p = root / entry
    if p.is_file():
        yield p
    else:
        yield from sorted(x for x in p.rglob("*") if x.is_file())


def main():
    root, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    for name, entries in SETS.items():
        lines = []
        for e in entries:
            for f in files(root, e):
                data = f.read_bytes()
                if b"\0" in data:
                    continue
                h = hashlib.sha256(data.replace(b"\r", b"")).hexdigest()
                lines.append(f"{h}  {f.relative_to(root).as_posix()}")
        (out / name).write_text("\n".join(lines) + "\n")
        print(name, len(lines))


if __name__ == "__main__":
    main()
