# 외부 의존성

외부 소스는 저장소에 넣지 않는다. 구성(`cmake -S . -B build`) 때 아래 하나만 받는다.

| 항목 | 값 |
|---|---|
| 저장소 | https://github.com/sonosaurus/sonobus.git |
| 커밋 | `35f1062dab196b9838a4bb529c4bf6592b7f5987` (git으로 받고 `rev-parse HEAD`로 확인) |
| 사용 부분 | `deps/aoo`(AOO, oscpack), `deps/juce`(JUCE 7.0.8, Windows 장치 대상만) |
| 사용하지 않는 부분 | SonoBus 앱·플러그인 소스(`Source/`), Opus, VST3 SDK, md5, 그 밖의 JUCE 모듈(빌드 도구 `juceaide` 제외) |
| 받는 방법 | `git init` → `git fetch --depth 1 origin <커밋>` → `checkout FETCH_HEAD` (`cmake/SonoBus.cmake`) |
| 오프라인 | `-DJAE_SONOBUS_SOURCE=<같은 커밋의 사본>` |

## 연구 옵션: 공식 AOO (Stage 4.5.5h, 기본 꺼짐)

| 항목 | 값 |
|---|---|
| 저장소 | https://github.com/Spacechild1/aoo.git (원 저장소 git.iem.at는 이 환경의 프록시가 막아 GitHub 미러와의 일치를 확인하지 못함) |
| 커밋 | `dc2a5be2962ba02d6cebe297f31f2774f34e7bc7` (태그 v2.0-pre4, 2024-10-11) |
| 켜는 방법 | `-DJAE_AOO_OFFICIAL=ON` (오프라인: `-DJAE_AOO_OFFICIAL_SOURCE=<같은 커밋의 사본>`), `cmake/AooOfficial.cmake` |
| 사용처 | `aoobench_official`만. 엔진과 다른 대상은 기존 AOO를 쓴다(두 라이브러리는 같은 심볼을 정의하므로 한 실행 파일에 하나만 링크) |
| 빌드 | 원본 CMake, `AOO_NET=OFF`, `AOO_USE_OPUS=OFF`, 수정 없음 |
| 체크섬 | `manifests/aoo_official.sha256`(103개: LICENSE, 최상위 CMake와 `cmake/`, `include/`, `aoo/` CMake와 `src/`, `common/`, oscpack). 재생성: `python3 third_party/make_manifest.py --official <사본> third_party/manifests` |

## 체크섬

- `manifests/aoo.sha256`(49개): AOO `LICENSE`, `lib/` 전체, oscpack 전체. 모든 구성에서 검사한다.
- `manifests/juce.sha256`(658개): JUCE `LICENSE.md`, 최상위·modules `CMakeLists.txt`, `extras/Build`, 링크하는 4개 모듈 전체. Windows 장치 대상을 켤 때 검사한다. 이진 파일 1개(macOS용 `.nib` 템플릿)는 제외했다.
- 해시 규칙: 파일에서 CR 바이트를 모두 지운 뒤의 SHA-256이다(CRLF 체크아웃과 LF 체크아웃이 같은 값). `make_manifest.py`(생성)와 `cmake/VerifyManifest.cmake`(검사)가 같은 규칙을 쓴다.
- 한 파일이라도 없거나 다르면 구성이 실패한다. 예외는 `JAE_ASIO=ON`일 때 `juce_ASIO_windows.cpp`에 대해 `tools/asio/asio_compat.py`의 결과 해시를 함께 허용하는 것뿐이다.
- 재생성: `python3 third_party/make_manifest.py <SonoBus 사본> third_party/manifests`

## 컴파일되는 외부 파일

- AOO: `lib/src/codec_pcm.cpp`, `common.cpp`, `net_utils.cpp`, `sync.cpp`, `time.cpp`, `source.cpp`(수정 1줄, 아래), `sink.cpp`

AOO 수정(Stage 4.5.5d): `source::send_format()`이 알릴 싱크 목록의 스택 사본을 `sizeof(aoo::endpoint)`로 잡고 `aoo::sink_desc*`로 쓴다. MSVC에서는 `sink_desc`가 32바이트, `endpoint`가 24바이트라(GCC·Clang·MinGW는 둘 다 24바이트) 형식 메시지를 받을 싱크가 한 번에 5개 이상이면 버퍼를 넘어 쓴다. Windows에서 8명 결정적 시험이 `0xC0000264`(공유 잠금 해제 실패)로 끝난 원인이다. `cmake/AooPatch.cmake`가 체크섬 검사를 마친 원본을 읽어 그 한 줄만 `sizeof(aoo::sink_desc)`로 바꾼 사본을 빌드 트리에 쓰고, 그 사본을 컴파일한다. 원문이 정확히 한 번 나오지 않으면 구성이 실패한다. 받은 파일과 체크섬 목록은 바뀌지 않는다.
- oscpack: `osc/OscOutboundPacketStream.cpp`, `osc/OscReceivedElements.cpp`, `osc/OscTypes.cpp`
- JUCE(Windows): `juce_core`, `juce_events`, `juce_audio_basics`, `juce_audio_devices` 모듈 단위 빌드(JUCE CMake 규칙)

정의: `AOO_STATIC`, `AOO_TIMEFILTER_CHECK=0`, `USE_CODEC_OPUS=0`. GCC/Clang Release 최적화는 원본 연구 빌드와 같은 `-O2 -DNDEBUG`다.

라이선스: `../THIRD_PARTY_NOTICES.md`, 원문은 `licenses/`.
