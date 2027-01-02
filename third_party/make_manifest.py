# SPDX-License-Identifier: GPL-3.0-or-later
"""Regenerate the external-source manifests from a pinned SonoBus checkout.

Usage: python3 third_party/make_manifest.py <sonobus-35f1062-tree> <out-dir>
       python3 third_party/make_manifest.py --official <aoo-dc2a5be-tree> <out-dir>
       (Stage 4.5.5h research: official AOO v2.0-pre4, cmake/AooOfficial.cmake)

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
    # Stage 4.5.5j: the JamRoom Bridge VST3 plugin (JAE_BRIDGE_PLUGIN), with
    # the VST3 SDK bundled in juce_audio_processors (GPLv3 option).
    "juce_plugin.sha256": [
        "deps/juce/modules/juce_audio_processors", "deps/juce/modules/juce_audio_plugin_client",
        "deps/juce/modules/juce_gui_extra", "deps/juce/modules/juce_gui_basics",
        "deps/juce/modules/juce_graphics", "deps/juce/modules/juce_data_structures",
    ],
}

OFFICIAL = {
    "aoo_official.sha256": [
        "LICENSE", "CMakeLists.txt", "cmake", "include", "aoo/CMakeLists.txt", "aoo/src", "common", "deps/oscpack",
    ],
}


def files(root, entry):
    p = root / entry
    if p.is_file():
        yield p
    else:
        yield from sorted(x for x in p.rglob("*") if x.is_file())


def main():
    args, sets = sys.argv[1:], SETS
    if args and args[0] == "--official":
        args, sets = args[1:], OFFICIAL
    root, out = pathlib.Path(args[0]), pathlib.Path(args[1])
    for name, entries in sets.items():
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
