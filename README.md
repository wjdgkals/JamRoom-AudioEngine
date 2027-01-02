# JamRoom-AudioEngine

A low-latency audio engine for online jamming: a shared Audio Core (personal mix, output ceiling, explicit Recover/Stop), a device layer (`DeviceSession`, device timeline, input path), and the **P2 engine**, which sends and receives PCM directly with [AOO](https://git.iem.at/aoo/aoo) over UDP from separate TX/RX workers clocked by the audio device. It runs against a threaded virtual device, a deterministic virtual-time device and, on Windows, a JUCE WASAPI adapter.

> Status: research engine, developed on the branch `research/autonomous-audio`; current state and what is still open: `STATUS.md`. Linux and Windows (MSVC x64) CI pass: build, device-free tests, JUCE WASAPI adapter tests and the real-time UDP loopback (see `docs/TESTING.md`). Stage 4.5.5d adds independent multi-participant send/receive with personal mixing (up to 8 peer slots per engine; same-host loopback research results only, see `docs/MULTIPEER.md` and `docs/TESTING.md` 3b). Stage 4.5.5e adds per-participant stream recovery and resync inside an open output (state machine per slot, one AOO source reset per outage, optional one-block fade concealment, off by default); the global output lock is still released only by an explicit Recover (see `docs/RECOVERY_455E.md`). Fixes and additions to the pinned AOO are applied at configure time (`cmake/AooPatch.cmake`). The bridge to a DAW (VST3), mono or stereo sending, the adaptive buffer, loss concealment and a two-computer test program came later; most new behaviour is an option that is off by default. **Real audio devices, ASIO, DAWs and internet connections are NOT TESTED yet.** License: GPL-3.0-or-later, see `LICENSE` and `docs/LICENSING.md`.

## Build

Requirements: CMake ≥ 3.22, a C++17 compiler (GCC/Clang on Linux, MSVC 2022 x64 on Windows), Git, network access on the first configure.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release   # fetches SonoBus 35f1062 (AOO, JUCE) and verifies checksums
cmake --build build --parallel
ctest --test-dir build -LE realtime --output-on-failure
```

Windows: `cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DJAE_WINDOWS_DEVICE=ON`.

| Option | Default | Meaning |
|---|---|---|
| `JAE_BUILD_TOOLS` | ON | `p2dev` (1:1 real-time loopback runner), `p2multi` (multi-participant runner); `p2win` on Windows |
| `JAE_WINDOWS_DEVICE` | ON on Windows | JUCE WASAPI adapter targets (MSVC only) |
| `JAE_ASIO` / `JAE_ASIO_SDK` | OFF | Local ASIO build with your own official SDK (never in CI, never committed) |
| `JAE_BRIDGE_PLUGIN` | OFF | JamRoom Bridge VST3 plugin and its test host (JUCE GPLv3 modules, VST3 SDK GPLv3 option; see `docs/VST3_BRIDGE_IO.md`). Not tested in a DAW |
| `JAE_SONOBUS_SOURCE` | empty | Use an existing checkout of the pinned SonoBus commit instead of fetching |
| `JAE_SANITIZE` | empty | `address,undefined` or `thread` (GCC/Clang) |

On Windows, `tools\windows\build.cmd` builds everything a test on a real computer needs into `out\JamRoomTest` (Korean guide: `docs/START_HERE_KO.md`).

## Layout

| Path | Contents |
|---|---|
| `include/jamroom/`, `src/core/` | Audio Core and EngineControl |
| `src/engine/P2Engine.hpp` | P2 engine: loopback UDP port, FrameQueue, StreamClock, TX/RX workers |
| `platform/bridge/`, `plugin/bridge/` | Shared-memory PCM bridge between a DAW plugin and the engine process; the VST3 plugin |
| `platform/windows/` | Device layer (portable despite the name), JUCE WASAPI adapter, threaded virtual device |
| `tests/` | Audio Core, device layer and deterministic P2 tests |
| `tools/` | `p2dev`, `p2multi`, `p2win`, latency and multi-participant measurement, trial script, optional ASIO compatibility patch |
| `docs/` | Architecture, testing, PC test guide, licensing, CI policy, integration |
| `third_party/` | Dependency pins, checksum manifests, license texts |

## 한국어 요약

연구 개발 관리 문서(작업 지침, 자율 개발 절차, 상태, 백로그, 인수 기준, 로드맵, 결정, 측정)는 브랜치 `research/autonomous-audio`의 `CLAUDE.md`에서 시작한다.

AOO 기반 저지연 합주 엔진이다. 장치 콜백에서는 할당·잠금·소켓·로그를 하지 않는다. 출력은 열 때마다 잠긴 상태로 시작하며, 명시적 Recover로만 열린다. 결함과 비상 정지는 스스로 재개하지 않는다. 다중 참가자 구조는 `MULTIPEER.md`, 참가자별 스트림 복구(4.5.5e)는 `RECOVERY_455E.md`에 있다. 문서는 `docs/`에 있다: 구조 `ARCHITECTURE.md`, 시험 `TESTING.md`, 실제 시험의 시작 `START_HERE_KO.md`, 실제 PC 시험 `PC_TEST_GUIDE.md`, VST3 Bridge `VST3_BRIDGE_IO.md`와 DAW 시험 안내 `DAW_TEST_GUIDE_KO.md`, 라이선스 `LICENSING.md`, CI `CI.md`, 연동 `INTEGRATION.md`.

Third-party components and their licenses: `THIRD_PARTY_NOTICES.md`.

## License

Copyright (C) 2026 wjdgkals

This program is free software: you can redistribute it and/or modify it under the terms of the GNU General Public License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version. It is distributed WITHOUT ANY WARRANTY; see `LICENSE`. Third-party components keep their own licenses; see `THIRD_PARTY_NOTICES.md`.
