# 라이선스

> 상태: 저장소 소유자가 GPL-3.0-or-later를 승인했다(2026-12-20). 이 문서는 법률 자문이 아니다.

## 1. 이 저장소의 코드

- 모든 자체 소스 파일에는 `SPDX-License-Identifier: GPL-3.0-or-later`가 있다. 분리 전 원본 파일의 선언을 그대로 유지했으며, 새로 만든 파일(CMake, 스크립트, 워크플로)에도 같은 선언을 붙였다.
- `LICENSE`는 GNU GPL 3.0 원문이다(FSF 배포본, SHA-256 `3972dc9744f6499f0f9b2dbf76696f2ae7ad8af9b23dde66d6af86c9dfb36986`).
- 저장소 전체에 **GPL-3.0-or-later**를 적용한다. 근거는 다음과 같다.
  1. 원본의 기존 선언과 같다(재라이선스 불필요).
  2. 모든 의존성(AOO BSD-3, oscpack MIT, JUCE 모듈 ISC, zlib)이 GPLv3와 호환된다.
  3. 선택적 ASIO 빌드가 Steinberg ASIO SDK의 GPLv3 옵션을 쓸 수 있다.
- 저작권: `Copyright (C) 2026 wjdgkals`(소유자의 GitHub 별칭). 권리 확인: 분리 원본의 이력에는 저장소 소유자와 AI 공동 작성 표기만 있고, 자체 파일에 외부 저작권 머리말이나 복사된 외부 코드는 없다. 파일별 저작권 줄은 두지 않고 `README.md`의 표기가 저장소 전체에 적용된다.

## 2. 의존성(실제 컴파일 대상, 고정판)

| 구성 | 버전·출처 | 라이선스 | 들어가는 산출물 | 수정 |
|---|---|---|---|---|
| AOO | SonoBus `35f1062` `deps/aoo` | BSD 3조항("Standard Improved BSD") | 모든 실행 파일 | `lib/src/source.cpp` 1줄(Stage 4.5.5d): `send_format()`의 alloca 크기를 `sizeof(aoo::endpoint)`에서 `sizeof(aoo::sink_desc)`로 고침. 받은 원본은 그대로 두고 빌드 트리의 사본에 적용(`cmake/AooPatch.cmake`) |
| oscpack | SonoBus `35f1062` `deps/aoo/deps/oscpack` | MIT 계열 | 모든 실행 파일 | 없음 |
| JUCE 7.0.8: core, events, audio_basics, audio_devices | SonoBus `35f1062` `deps/juce` | ISC | Windows `p2win`, `device_juce` | 기본 없음. ASIO 로컬 빌드에서만 `juce_ASIO_windows.cpp` 선언 10곳 형식 변경(`tools/asio/asio_compat.py`) |
| zlib 1.2.3 | JUCE `juce_core` 내장 | zlib | Windows JUCE 대상 | 없음 |
| JUCE `juceaide`(빌드 도구) | 같은 트리 | JUCE 7 EULA 또는 GPLv3 | 산출물에 포함되지 않음 | 없음 |
| Steinberg ASIO SDK | 포함하지 않음 | Steinberg 독점 또는 GPLv3 | 로컬 ASIO 빌드에만 | — |
| JUCE 7.0.8: audio_processors, audio_plugin_client, gui_basics, gui_extra, graphics, data_structures | SonoBus `35f1062` `deps/juce` | JUCE 7 EULA 또는 **GPLv3**(GPLv3 옵션 사용) | `JAE_BRIDGE_PLUGIN=ON`일 때 플러그인과 `bridgehost`만(기본 OFF) | 없음 |
| Steinberg VST3 SDK(JUCE 7.0.8 내장본) | JUCE `juce_audio_processors/format_types/VST3_SDK` | Steinberg VST3 License 또는 **GPLv3**(GPLv3 옵션 사용). 일부 파일은 각자 명시한 BSD 계열 조건 | 같음 | 없음 |
| libjpeg(IJG), libpng | JUCE `juce_graphics/image_formats` | IJG 라이선스, libpng 라이선스 | 같음 | 없음 |

파일별 예외: AOO의 `net_utils.cpp`, `net_utils.hpp`, `SLIP.hpp`에는 개별 저작권 머리말이 없다. AOO `LICENSE`의 "all files associated with the software" 조항이 적용된다. 그 밖에 개별 예외를 선언한 컴파일 대상 파일은 없다(확인 범위: AOO `lib`, oscpack `osc`).

## 3. 바이너리 배포 조건

현재는 **바이너리를 공개 배포하지 않는다.** CI는 실행 파일을 Artifact로 올리지 않는다. 배포하려면 다음을 갖춘다.

1. GPL-3.0-or-later로 확정하면: 실행 파일과 함께 `LICENSE`, `THIRD_PARTY_NOTICES.md`, `third_party/licenses/`를 제공한다. 대응 소스(이 저장소의 해당 커밋 + 고정 SonoBus 커밋의 사용 파일 + 빌드 스크립트)를 같은 곳에서 제공하거나 서면 제공을 약속한다(GPLv3 §6). 외부 소스는 정확한 커밋 주소와 체크섬 목록으로 안내하되, 계속 이용할 수 있게 유지할 책임은 배포자에게 있다.
2. **ASIO 빌드:** GPLv3 옵션을 쓰면 ASIO SDK 자체가 대응 소스에 포함된다. SDK를 재배포하지 않는 방침에서는 ASIO 빌드를 배포하지 않는다. Steinberg 독점 계약을 쓰면 GPL 산출물과의 결합 조건을 따로 검토해야 한다.
3. JUCE 대상: JUCE 7 EULA 머리말이 있으나, 링크하는 4개 모듈은 ISC다. 다른 JUCE 모듈을 추가하면 이 판단이 바뀐다(EULA 또는 GPLv3).

## 4. ASIO 연동 소스 유지 검토

- 이 저장소의 ASIO 관련 코드는 `JuceWasapi.hpp`의 `makeAsio()`(JUCE 공개 API 호출 1줄)와 `tools/asio/asio_compat.py`(사용자 로컬 사본의 JUCE 파일을 고치는 스크립트)뿐이다. SDK 코드나 헤더는 없다.
- 둘 다 GPL-3.0-or-later 자체 코드이므로 공개 저장소에 둘 수 있다고 판단한다. `asio_compat.py`는 SDK 원본 ZIP의 해시를 확인할 뿐 SDK 내용을 담지 않는다.
- Stage 4.5.5i부터 CI 하나가 ASIO를 켠 빌드를 확인한다(`asio.yml`, `windows.yml`의 입력 `asio`). 실행기가 Steinberg 공식 주소(`https://www.steinberg.net/asiosdk`)에서 SDK ZIP을 실행기 임시 폴더로 받아 고정 SHA-256(`ef5c3d2d…d8da6`, ASIO 2.3)과 GPLv3 고지 파일 존재를 확인한 뒤 GPLv3 옵션으로 사용한다. SDK, SDK가 들어간 소스, ASIO 빌드 실행 파일은 커밋하지도 Artifact로 올리지도 않는다(텍스트 로그만). 다른 빌드(`msvc` 등)는 여전히 `JAE_ASIO=OFF`다.
- 이 CI 빌드는 "ASIO를 켠 코드가 MSVC에서 컴파일되고 장치 없는 시험을 통과한다"까지만 증명한다. 실행기에는 ASIO 드라이버가 없어 드라이버가 한 번도 로드되지 않는다. 실제 장치 시험은 `docs/ASIO_TEST_GUIDE_KO.md`.

## 5. VST3 플러그인 (Stage 4.5.5j)

- "JamRoom Bridge" VST3 플러그인(`plugin/bridge/`, `-DJAE_BRIDGE_PLUGIN=ON`, 기본 OFF)은 GPLv3로 쓸 수 있는 JUCE 모듈과 JUCE에 들어 있는 Steinberg VST3 SDK를 쓴다. 두 구성 모두 **GPLv3 옵션**을 택한다(이 저장소가 GPL-3.0-or-later라서 별도 계약 없이 가능). VST3 SDK의 이중 라이선스 문구는 JUCE 트리의 `VST3_SDK/LICENSE.txt`에 있다. Steinberg 독점 VST3 License를 쓰려면 Steinberg와의 서면 계약이 필요하며, 이 저장소는 그 경로를 쓰지 않는다.
- 플러그인 빌드는 고정한 JUCE 파일 1109개의 SHA-256을 구성 단계에서 확인한다(`third_party/manifests/juce_plugin.sha256`).
- "VST"는 Steinberg의 상표다. 공개 배포할 때는 Steinberg의 VST3 Usage Guidelines(로고·명칭)를 따로 확인한다.
- **배포하지 않는다.** CI는 플러그인과 시험 호스트를 Artifact로 올리지 않는다(텍스트 로그만). 3절의 조건은 플러그인에도 같다: 배포하려면 대응 소스에 JUCE 모듈과 VST3 SDK 파일이 포함되어야 한다.
- **pluginval**(Tracktion, GPLv3)은 CI에서만 쓰는 검증 도구다. 실행기 임시 폴더에 GitHub 릴리스 v1.0.4를 받아 SHA-256을 로그에 남기고 실행하며, 저장소나 산출물에 들어가지 않는다.
