# Third-party notices

This repository contains no third-party source code. The build downloads the
components below from the SonoBus repository at commit
`35f1062dab196b9838a4bb529c4bf6592b7f5987` (https://github.com/sonosaurus/sonobus)
and verifies each compiled file against `third_party/manifests/`. No SonoBus
application or plugin source is compiled. The build compiles changed copies
of four AOO and oscpack files, listed below; the fetched files stay as they are.

Full license texts are in `third_party/licenses/`. Anyone distributing a binary
built from this repository must include this file and those texts.

## AOO (Audio over OSC) — all builds

- Source: SonoBus `deps/aoo` at the commit above (bundled AOO revision as shipped by SonoBus).
- Compiled: `lib/src/{codec_pcm,common,net_utils,sync,time,source,sink}.cpp` and their headers. PCM codec only (`USE_CODEC_OPUS=0`); the Opus codec, client and server are not compiled.
- Copyright (c) 2010-Now Winfried Ritsch, Christof Ressi and others.
- License: "Standard Improved BSD License" (3-clause). Text: `third_party/licenses/AOO-LICENSE.txt`.
- Modified: `lib/src/source.cpp`, on request it drops what it keeps to send again, and an empty place of that store is not a block (BL-057); and one line (`source::send_format()` sized its stack copy of the sink list by `aoo::endpoint` instead of `aoo::sink_desc`, a buffer overflow under MSVC). Applied at configure time to a copy in the build tree by `cmake/AooPatch.cmake`; the fetched files are unchanged. The same mechanism patches `lib/src/sink.cpp`: the buffer fill option also counts the block queue and the resampler (Stage 4.5.5f), and `source_desc::process()` moves received blocks to its empty audio queue itself (BL-001, `docs/SILENCE_BL001.md`) and, only when the engine switches it on, takes one more block when a new resampling ratio leaves it one sample short (`docs/SUPPLY_HOLD.md`). `lib/src/sink.hpp` holds the engine's own resampler (`src/engine/JamroomResampler.hpp`), which passes everything to AOO's unless the option `sincResampler` is on (BL-016). Values a peer sends are checked and bounded in both (BL-032, `docs/HOSTILE_BL032.md`). All changes are described in `cmake/AooPatch.cmake`.

## Official AOO v2.0-pre4 — research option only (`JAE_AOO_OFFICIAL=ON`, default OFF)

- Source: https://github.com/Spacechild1/aoo at `dc2a5be2962ba02d6cebe297f31f2774f34e7bc7` (tag v2.0-pre4), fetched at configure time and checked against `third_party/manifests/aoo_official.sha256`. Not part of the default build, the engine or any tool other than `aoobench_official` (Stage 4.5.5h comparison bench).
- Compiled: its own CMake `aoo` target with `AOO_NET=OFF`, `AOO_USE_OPUS=OFF` (PCM and null codecs), plus its bundled oscpack. Unmodified.
- Copyright Winfried Ritsch, Christof Ressi and others. License: "Standard Improved BSD License" (3-clause); its LICENSE file is byte-identical to `third_party/licenses/AOO-LICENSE.txt`.

## oscpack — all builds

- Source: SonoBus `deps/aoo/deps/oscpack`.
- Compiled: `osc/OscOutboundPacketStream.cpp`, `osc/OscReceivedElements.cpp`, `osc/OscTypes.cpp`.
- Modified: in the build tree's copy of `osc/OscReceivedElements.cpp`, two length checks throw the exception they only constructed (BL-032, `cmake/AooPatch.cmake`), and its two includes name their folder.
- Copyright (c) 2004-2013 Ross Bencina.
- License: MIT-style (permission notice must be kept). Text: `third_party/licenses/oscpack-LICENSE.txt`.

## JUCE 7.0.8 modules — Windows device targets only (`p2win`, `device_juce`)

- Source: SonoBus `deps/juce` (JUCE 7.0.8 as bundled by SonoBus).
- Linked modules: `juce_core`, `juce_events`, `juce_audio_basics`, `juce_audio_devices`.
- Copyright (c) 2022 Raw Material Software Limited.
- License of these four modules: ISC (stated in each module header). Text: `third_party/licenses/JUCE-ISC-modules.txt`. JUCE's top-level notice (JUCE 7 EULA / GPLv3 for the other modules): `third_party/licenses/JUCE-LICENSE.md`.
- The JUCE CMake build also compiles the host build tool `juceaide`, which uses further JUCE modules under the JUCE 7 EULA or GPLv3. `juceaide` runs only during the build and is not part of any output.

## zlib 1.2.3 (inside JUCE `juce_core`) — Windows device targets only

- Copyright (C) 1995-2005 Jean-loup Gailly and Mark Adler.
- License: zlib license. Text: `third_party/licenses/zlib-1.2.3-JUCE.txt`.

## Not included

- **Steinberg ASIO SDK.** Not downloaded, not compiled and not used in CI. An optional local ASIO build needs the user's own copy of the official SDK (Steinberg proprietary license or GPLv3). See `docs/LICENSING.md` before distributing any ASIO build.
- **Opus, SonoBus application code, md5** (present in the SonoBus tree, not compiled). The VST3 SDK is compiled only into the optional plugin (below); the ASIO SDK note above is separate.
- **Windows system libraries** (`ws2_32`, `winmm`, `avrt`): operating-system components, not redistributed.

## JUCE 7.0.8 GPL modules and the Steinberg VST3 SDK — VST3 plugin only (`JAE_BRIDGE_PLUGIN=ON`, default OFF)

- Source: SonoBus `deps/juce` (JUCE 7.0.8). Modules: juce_audio_processors, juce_audio_plugin_client, juce_gui_basics, juce_gui_extra, juce_graphics, juce_data_structures, used under their GPLv3 option (JUCE 7: commercial EULA or GPLv3; `third_party/licenses/JUCE-LICENSE.md`).
- Steinberg VST3 SDK as bundled in JUCE 7.0.8 (`juce_audio_processors/format_types/VST3_SDK`), used under its GPLv3 option (dual license: Steinberg VST3 License or GPLv3; text in that folder's `LICENSE.txt`). Some SDK files carry their own BSD-style notice. VST is a trademark of Steinberg Media Technologies GmbH.
- juce_graphics compiles the bundled IJG libjpeg and libpng (their own licenses, in those folders).
- Not distributed by this repository; the plugin is built locally or in CI only.
