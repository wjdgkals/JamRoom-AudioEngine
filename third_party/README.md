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

## 체크섬

- `manifests/aoo.sha256`(49개): AOO `LICENSE`, `lib/` 전체, oscpack 전체. 모든 구성에서 검사한다.
- `manifests/juce.sha256`(658개): JUCE `LICENSE.md`, 최상위·modules `CMakeLists.txt`, `extras/Build`, 링크하는 4개 모듈 전체. Windows 장치 대상을 켤 때 검사한다. 이진 파일 1개(macOS용 `.nib` 템플릿)는 제외했다.
- 해시 규칙: 파일에서 CR 바이트를 모두 지운 뒤의 SHA-256이다(CRLF 체크아웃과 LF 체크아웃이 같은 값). `make_manifest.py`(생성)와 `cmake/VerifyManifest.cmake`(검사)가 같은 규칙을 쓴다.
- 한 파일이라도 없거나 다르면 구성이 실패한다. 예외는 `JAE_ASIO=ON`일 때 `juce_ASIO_windows.cpp`에 대해 `tools/asio/asio_compat.py`의 결과 해시를 함께 허용하는 것뿐이다.
- 재생성: `python3 third_party/make_manifest.py <SonoBus 사본> third_party/manifests`

## 컴파일되는 외부 파일

- AOO: `lib/src/codec_pcm.cpp`, `common.cpp`, `net_utils.cpp`, `sync.cpp`, `time.cpp`, `source.cpp`, `sink.cpp`
- oscpack: `osc/OscOutboundPacketStream.cpp`, `osc/OscReceivedElements.cpp`, `osc/OscTypes.cpp`
- JUCE(Windows): `juce_core`, `juce_events`, `juce_audio_basics`, `juce_audio_devices` 모듈 단위 빌드(JUCE CMake 규칙)

정의: `AOO_STATIC`, `AOO_TIMEFILTER_CHECK=0`, `USE_CODEC_OPUS=0`. GCC/Clang Release 최적화는 원본 연구 빌드와 같은 `-O2 -DNDEBUG`다.

라이선스: `../THIRD_PARTY_NOTICES.md`, 원문은 `licenses/`.
