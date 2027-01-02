# 실제 Windows PC 시험 안내 (p2win)

> Stage 4.5.5i: ASIO 장치(Ampero II, Scarlett Solo) 시험은 `docs/ASIO_TEST_GUIDE_KO.md`를 따른다(probe, 64/128/256, 버퍼 변경, 드라이버 지연 기록).

이 안내의 모든 단계는 아직 **실행된 적이 없다(NOT TESTED)**. 처음 실행하는 사람이 결과를 기록한다.

원칙:

- 합성 신호를 낮은 음량으로 먼저 시험한다. 실제 악기·마이크 입력과 원격 합주는 범위 밖이다.
- 네트워크는 같은 PC 안의 127.0.0.1 루프백만 쓴다. 외부로 아무것도 보내지 않는다.
- 빌드한 실행 파일은 개인 시험용이다. 배포 조건은 `docs/LICENSING.md`를 따른다.

## 0. 준비

| 항목 | 내용 |
|---|---|
| PC | Windows 10 1803 이상 x64(고해상도 타이머 필요), 관리자 권한 불필요 |
| 빌드 도구 | Visual Studio 2022(MSVC x64, "C++를 사용한 데스크톱 개발"), CMake 3.22 이상, Git |
| 외부 소스 | 구성 단계에서 SonoBus 고정 커밋(`35f1062`)을 자동으로 받고 체크섬을 검사한다. 이미 받은 사본이 있으면 `-DJAE_SONOBUS_SOURCE=<경로>`로 지정한다 |
| ASIO(선택) | Steinberg 공식 ASIO SDK를 사용자가 직접 받아 로컬에 둔다. 저장소에 넣거나 배포하지 않는다. 장치 드라이버는 제조사 설치 프로그램으로만 설치한다 |
| 청취 | 헤드폰은 쓰지 않거나 귀에서 떼고, 스피커 볼륨은 최소에서 시작한다. 시험 신호는 −30 dBFS 광대역 잡음이다. Audio Core 천장은 0.5(−6 dBFS)이다 |

**`tools\windows\build.cmd` 하나로 아래를 대신한다**(`docs/START_HERE_KO.md` 1절).

```bat
git clone -b research/autonomous-audio <이 저장소> JamRoom-AudioEngine && cd JamRoom-AudioEngine
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DJAE_WINDOWS_DEVICE=ON
cmake --build build --config Release
ctest --test-dir build -C Release -R "^(control_|core_|session_|timeline_|bridge_)" -LE realtime --output-on-failure
```

전체 결정적 시험은 한 시간이 넘게 걸리고 CI가 이미 한다. 자기 PC에서는 위의 짧은 묶음이면 된다.

ASIO 빌드(선택, 별도 폴더). 고정 JUCE의 ASIO 코드는 공식 SDK 헤더와 형식이 맞지 않아, 로컬 SonoBus 사본에 `tools/asio/asio_compat.py`를 먼저 적용해야 한다(사본만 수정, 배포 금지):

```bat
git clone https://github.com/sonosaurus/sonobus.git sonobus && git -C sonobus checkout 35f1062dab196b9838a4bb529c4bf6592b7f5987
python tools\asio\asio_compat.py sonobus C:\path\to\asiosdk C:\path\to\asiosdk.zip
cmake -S . -B build-asio -G "Visual Studio 17 2022" -A x64 -DJAE_WINDOWS_DEVICE=ON -DJAE_ASIO=ON -DJAE_ASIO_SDK=C:\path\to\asiosdk -DJAE_SONOBUS_SOURCE=%CD%\sonobus
cmake --build build-asio --config Release
```

실행 파일은 `build\p2win_artefacts\Release\` 아래에 생긴다(JUCE 콘솔 앱 규칙). 아래에서는 `p2win`이라고 부른다. 빌드에 실패하면 오류 전문을 기록하고 멈춘다(F0).

## 1. 시험 순서

모든 단계의 기본값은 48 kHz, 256 프레임이다.

| 순서 | 장치 | type | 목적 |
|---|---|---|---|
| 1 | 내장·일반 출력(WASAPI) | `wasapi-shared` | 경로 확인, 공유 모드 콜백 크기 확인 |
| 2 | 같은 장치 | `wasapi-exclusive` | 배타 모드 256 프레임 |
| 3 | USB 오디오 인터페이스 1 | `asio`(ASIO 빌드), 없으면 `wasapi-exclusive` | 단일 클록 장치 |
| 4 | USB 오디오 인터페이스 2(있으면) | 위와 같음 | 드라이버 차이 |
| 5 | 3·4 중 하나 | `asio`, `input=device inputs=1` | 장치 입력 경로(악기는 연결하지 않음, 입력 미연결 잡음만) |

각 단계:

1. **장치 목록:** `p2win list`. 시험할 출력 이름을 정확히 복사한다. 이름은 콘솔에만 나오며 로그 파일에는 남지 않는다.
2. **실행(출력 잠김 상태):**
   ```bat
   p2win run --allow-loopback-and-recover type=wasapi-shared device="<정확한 출력 이름>" rate=48000 buffer=256 seconds=120 level_db=-30 log=p2-step1.log
   ```
   WASAPI 공유 모드에서 256 프레임이 거부되면(`format`) 기록한 뒤 장치가 제시한 값으로 다시 실행한다. 그 값이 256보다 크면 `lead=3 aoo_ms=20`도 함께 준다(`docs/ARCHITECTURE.md` 4절의 리드 조건).
3. **상태 확인(약 10 s):** 2 s마다 나오는 `P2WIN status` 줄에서 `state=open`, `callbacks` 증가, `cb=256..256`, `rx_playing ≈ rx_ticks`, `tx_late=0`, `clock_ppm` 수십 이내, `steps=0`을 본다. 이 동안 소리가 나지 않아야 한다(잠금).
4. **출력 열기:** `r` 입력 후 Enter. `recover applied (output open)` 뒤에 −30 dBFS 잡음이 들려야 한다.
5. **유지(60 s 이상):** 끊김이나 잡음 변화가 있으면 대략의 시각을 적는다. `silenced`, `not_ready`, `missing`이 늘지 않아야 한다.
6. **비상 정지:** `s`. 즉시 무음이 되고 저절로 다시 나오지 않아야 한다(10 s 대기).
7. **재시작:** `t`. 새 `gen` 번호가 나오고 출력은 잠긴다. `r`을 눌렀을 때만 다시 들린다.
8. **장치 분리(WASAPI 단계에서 한 번):** 출력 중에 USB 장치를 뽑거나 기본 형식을 바꾼다. `state=faulted`와 결함 이름이 나오고 소리가 다시 나지 않아야 한다. 재연결 뒤에는 `t`와 `r`로만 재개한다.
9. **종료:** `q` 또는 `seconds` 경과. 마지막 `P2WIN e2e a->b` 줄을 기록한다. 5단계(`input=device`)는 `not measured`가 정상이다.

## 2. 판정

| 기준 | 성공 | 실패 |
|---|---|---|
| S1 열기 | `device_open rate=48000 buffer=256 outputs=2` | F1: 열기 오류(오류 이름 기록), 다른 레이트·버퍼로 열림 |
| S2 잠금 시작 | `r` 전 무음 | F2: `r` 전에 소리가 남 → **즉시 `s`, 기록, 시험 중단(안전 결함)** |
| S3 명시 Recover | `r` 뒤에만 소리 | F3: 적용 실패(outcome/reason 기록) |
| S4 연속성 | 60 s 동안 `silenced`, `not_ready`, `missing`, `tx_late`, `rx_late` 증가 0 | F4: 증가(시각, 값 기록). 공급 부족 잠금은 정책상 다시 `r`이 필요하다 |
| S5 장치 시계 | \|`clock_ppm`\| < 200, `steps` 0(분리·재시작 제외) | F5: 큰 ppm 또는 반복 계단 |
| S6 정지·결함 | `s`·분리 뒤 무음 유지 | F6: 저절로 재개 → **안전 결함, 시험 중단** |
| S7 지연 | `e2e a->b identified_pct` ≥ 99.9, `latency_ms_p50` 기록 | F7: 식별 < 99.9 % |
| S8 CPU | 프로세스 CPU 10 % 미만(참고) | 참고 기록만 |

`e2e a->b`는 A(실제 장치)의 입력 시각에서 B(가상 장치)의 출력까지다. 스피커까지의 음향 지연(드라이버 출력 버퍼, DAC)은 포함되지 않는다. 가상 장치 기준치는 `docs/TESTING.md`에 있다(18 s, p50 약 24 ms).

## 3. 로그 수집

`p2-stepN.log`와 함께 다음을 남긴다. 장치 이름, 사용자 이름, 경로는 적지 않는다.

- 단계 번호와 type, 콘솔의 `P2WIN config`, `device_open`, 마지막 `status`, `e2e` 줄
- 들은 결과: 소리 유무, 끊김 시각, 잡음 변화
- Windows 버전, 드라이버 버전(ASIO는 제조사 패널의 버퍼 설정 포함)
- 실패한 경우 콘솔 전체 출력

## 4. 범위 밖

실제 악기·마이크 입력 송신과 음질, 10분 이상 장시간 안정성, 다참가자. 두 PC 간 LAN·인터넷은 `docs/PAIR_TEST_GUIDE_KO.md`(`p2win pair`)를 따른다.
