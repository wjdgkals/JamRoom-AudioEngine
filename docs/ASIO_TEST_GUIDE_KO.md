# 실제 ASIO 장치 시험 안내 (Ampero II · Scarlett Solo)

Stage 4.5.5i. 이 안내의 단계는 **아직 실제 장치에서 실행된 적이 없다(NOT TESTED)**. CI에서 확인한 것은 ASIO를 켠 Windows 빌드와 장치 없는 시험뿐이다(드라이버는 한 번도 로드되지 않았다). 처음 실행하는 사람이 결과를 기록한다. 물리 장치를 연결해 실행하고 기록한 경우에만 "실제 ASIO 시험 성공"으로 적는다.

## 0. 원칙

- **소리 안전:** 헤드폰은 귀에서 떼고, 인터페이스 출력 볼륨(모니터 노브)은 최소에서 시작한다. 시험 신호는 −30 dBFS 광대역 잡음이며 프로그램이 −12 dBFS 이상을 내보내지 않는다. 출력은 `r`을 입력하기 전에는 잠겨 있다. `s`는 즉시 정지다. 잠긴 출력은 스스로 다시 열리지 않는다.
- **네트워크:** 이 시험은 PC 안의 127.0.0.1 루프백만 쓴다. 외부로 아무것도 보내지 않는다.
- **SDK와 실행 파일:** ASIO SDK는 Steinberg 공식 사이트에서 사용자가 직접 받는다. SDK와 ASIO 빌드 실행 파일은 개인 시험용이며 저장소에 올리거나 배포하지 않는다(`docs/LICENSING.md` 3절).
- **드라이버 소유:** 시험 중에는 DAW, 브라우저, 다른 오디오 프로그램을 모두 닫는다. ASIO 드라이버는 대부분 한 프로그램만 열 수 있다.
- **로그:** 로그 파일에는 장치 이름과 채널 이름을 쓰지 않는다. 콘솔에 나온 이름은 보고할 때 지워도 된다.

## 1. 준비

| 항목 | 내용 |
|---|---|
| PC | Windows 10/11 x64. 절전 모드 해제, 전원 계획 "고성능" 권장 |
| 장치 | Ampero II(USB 오디오) 또는 Focusrite Scarlett Solo. USB 허브 없이 PC에 직접 연결 |
| 드라이버 | 제조사 홈페이지의 최신 ASIO 드라이버(Hotone Ampero II 드라이버, Focusrite Control/ASIO 드라이버). 설치 후 재부팅 |
| 빌드 도구 | Visual Studio 2022(C++ 데스크톱 개발), CMake 3.22 이상, Git, Python 3 |
| ASIO SDK | https://www.steinberg.net/asiosdk 에서 ZIP을 받는다. GPLv3 옵션으로 사용한다. 검증된 패키지 SHA-256: `ef5c3d2d6ce0ee83adfd90dad9fc1c77a7e0e82e46218312ff610919503d8da6`(ASIO 2.3). 다른 패키지면 `asio_compat.py`가 아무것도 바꾸지 않고 멈춘다 |

PowerShell에서 SDK 해시 확인:

```powershell
Get-FileHash -Algorithm SHA256 C:\Downloads\asiosdk.zip
```

## 2. ASIO 빌드

**명령 하나로 한다:** `tools\windows\build.cmd -AsioSdkZip <받은 ZIP>`(`docs/START_HERE_KO.md` 1절). 프로그램은 `out\JamRoomTest\p2win.exe`에 생긴다. 아래는 같은 일을 손으로 하는 방법이며, 앞의 명령이 실패했을 때만 쓴다.

```bat
git clone https://github.com/wjdgkals/JamRoom-AudioEngine.git && cd JamRoom-AudioEngine
git checkout research/autonomous-audio
git clone https://github.com/sonosaurus/sonobus.git sonobus
git -C sonobus checkout 35f1062dab196b9838a4bb529c4bf6592b7f5987
rem SDK ZIP을 C:\asio\asiosdk.zip 에 두고 C:\asio 에 압축을 푼다 (C:\asio\ASIOSDK\common\iasiodrv.h 가 있어야 한다)
python tools\asio\asio_compat.py sonobus C:\asio\ASIOSDK C:\asio\asiosdk.zip
cmake -S . -B build-asio -G "Visual Studio 17 2022" -A x64 -DJAE_WINDOWS_DEVICE=ON -DJAE_ASIO=ON -DJAE_ASIO_SDK=C:\asio\ASIOSDK -DJAE_SONOBUS_SOURCE=%CD%\sonobus
cmake --build build-asio --config Release
ctest --test-dir build-asio -C Release -R "^(control_|core_|session_|timeline_|bridge_)" -LE realtime --output-on-failure
```

- `asio_compat.py`는 "retyped 7 declarations (9 IASIO calls) and 3 callbacks"를 출력해야 한다.
- 실행 파일: `build-asio\p2win_artefacts\Release\p2win.exe`. 아래에서는 `p2win`이라고 부른다.
- 빌드나 시험이 실패하면 오류 전문을 저장하고 멈춘다(기록: F0).

## 3. 장치 확인 (소리 나지 않음)

```bat
p2win list
```

`type=asio available outputs=N`이 나오고 장치 이름이 보여야 한다. 이름을 정확히 복사한다(예: 제조사 드라이버 이름 그대로).

드라이버가 제공하는 설정을 확인한다. `probe`는 장치를 열기만 하고 시작하지 않는다(콜백 없음, 소리 없음).

```bat
p2win probe type=asio device="<정확한 이름>" rate=48000 buffer=64
p2win probe type=asio device="<정확한 이름>" rate=48000 buffer=128
p2win probe type=asio device="<정확한 이름>" rate=48000 buffer=256
p2win probe type=asio device="<정확한 이름>" rate=48000 buffer=128 inputs=1
```

기록할 것(각 줄 그대로 복사):

| 항목 | `P2WIN probe` 필드 |
|---|---|
| 협상된 샘플레이트·버퍼 | `rate=` `buffer=` (요청과 다를 수 있다. 많은 ASIO 드라이버는 제조사 제어판의 버퍼 설정을 따른다) |
| 드라이버 보고 지연 | `input_latency_frames=` `output_latency_frames=` (ms 포함) |
| 지원 샘플레이트 | `sample_rate=` 줄들 |
| 지원 버퍼 | `buffer_size=` 줄들 |
| 비트 깊이 | `bit_depth=` |

요청한 버퍼가 적용되지 않으면 제조사 제어판(Focusrite Control의 ASIO 설정, Ampero II 드라이버 패널)에서 버퍼를 64/128/256으로 바꾼 뒤 다시 probe한다.

## 4. 시험 순서

모든 단계는 48 kHz다. 각 단계는 120초이며, 끝나면 로그 파일을 보관한다.

| 단계 | 장치 버퍼 | 엔진 블록 | 명령 추가 인자 | 목적 |
|---|---|---|---|---|
| A1 | 256 | 256 | `buffer=256 block=256 lead=2 aoo_ms=10` | 기존 안정 기준선 |
| A2 | 128 | 128 | `buffer=128 block=128 lead=2 aoo_ms=5` | 핵심 목표 128 |
| A3 | 64 | 64 | `buffer=64 block=64 lead=2 aoo_ms=5` | 핵심 목표 64 |
| A4 | 64 | 128 | `buffer=64 block=128 lead=1 aoo_ms=5` | 장치·네트워크 블록 분리 |
| A5 | 128 → 64 → 256 | 128 | `buffer=128 block=128 lead=2 aoo_ms=5 buffers=128,64,256` | 실행 중 버퍼 변경(`b`) |
| A6 | A1–A4 중 통과한 가장 작은 버퍼 | 같음 | `inputs=1 input=device` | 장치 입력 경로(처음에는 악기를 연결하지 않는다) |

A2–A4가 실패해도 버퍼를 무조건 키우지 않는다. 실패 단계의 로그를 그대로 보관하고 다음 단계로 넘어간다.

실행 예(A2):

```bat
p2win run --allow-loopback-and-recover type=asio device="<정확한 이름>" rate=48000 buffer=128 block=128 lead=2 aoo_ms=5 seconds=120 level_db=-30 log=A2.log
```

진행:

1. 시작 후 약 10초 동안 2초마다 나오는 `P2WIN status`를 본다. `state=open`, `callbacks` 증가, `cb=128..128`(협상 버퍼), `tx_late=0`, `rx_ticks`와 `rx_playing`이 함께 증가, `clock_ppm`이 수십 이내, `steps=0`이어야 한다. 이 동안 소리가 나지 않아야 한다(잠금).
2. 출력 볼륨이 최소인지 확인하고 `r` + Enter. `recover applied (output open)` 뒤 아주 작은 잡음이 들리면 정상이다. 볼륨을 조금만 올려 확인한다.
3. 문제가 있으면 즉시 `s` + Enter(비상 정지).
4. A5에서는 30초쯤 `b` + Enter로 다음 버퍼로 바꾼다. 출력이 다시 잠기므로 `r`을 다시 입력한다. 두 번 반복한다(128→64→256).
5. 그대로 120초가 끝나기를 기다린다(`q`로 일찍 끝내면 결과가 짧아진다).

A6(장치 입력): 처음에는 입력 단자에 아무것도 연결하지 않은 채 실행한다(입력 잡음만 전달). 그 결과가 정상일 때만, 별도로 판단해 기타를 연결하고 인터페이스 입력 게인을 낮게 둔 상태에서 같은 명령을 다시 실행한다. 이때 모니터 출력과 엔진 출력이 겹쳐 두 번 들리는지(이중 모니터링) 기록한다.

## 5. 기록할 결과

각 단계 로그(`A1.log` …)에서 다음 줄을 그대로 보관한다.

| 줄 | 의미 |
|---|---|
| `P2WIN config` | 요청한 설정 |
| `P2WIN device_open`, `P2WIN driver` | 실제 협상된 레이트·버퍼, 드라이버 보고 입출력 지연 |
| `P2WIN status`(마지막 3줄) | 콜백 수, 콜백 크기 범위, 누락, TX/RX 지연, 클록 |
| `P2WIN e2e a->b` | 엔진 경로 지연(p50/p99/max)과 식별률(`identified_pct`). 처음 `r`을 누르고 1초 뒤부터 센다. 도중에 `s`, `t`, `b`를 누르면 그만큼 낮아진다(A5). `input=device`(A6)에는 알아볼 신호가 없어 `not measured`로 나오며 정상이다. A6은 `callbacks`와 `status` 줄, 들은 소리로 본다 |
| `P2WIN callbacks` | 콜백 간격 p50/p99/p999/max, 1.5배 넘게 늦은 콜백 수 |
| `P2WIN estimate` | 한쪽 방향 추정 = 엔진 경로 + 드라이버 입력 지연 + 드라이버 출력 지연(상대도 같은 장치·버퍼라고 가정, 네트워크 제외) |

함께 적을 것: Windows 버전, 장치 모델과 펌웨어, 드라이버 버전, 제조사 제어판의 버퍼 설정, 들은 소리(끊김·잡음·클릭 여부), 실패 시 그 시각.

판정(기록용):

- **실제 ASIO 시험 성공:** 물리 장치에서 `device_open`과 `driver` 줄이 나오고, `r` 이후 `missing`과 `not_ready`가 늘지 않으며, `e2e a->b`의 `identified_pct`가 100에 가깝고, 끊김이 들리지 않음.
- **부분 성공:** 열리고 소리는 나지만 누락·지연 경고가 있음. 실패한 항목과 시각을 적는다.
- **실패:** 열리지 않음(`error=device open` 줄과 `format_check` 값), 또는 즉시 결함.

## 6. 알려진 제한

- 이 시험의 상대(B)는 같은 PC 안의 가상 장치다. 실제 2인 합주 지연은 상대 PC의 드라이버 지연과 네트워크 지연이 더해진다(`P2WIN estimate`는 상대가 같은 장치라고 가정한 추정이다).
- 많은 ASIO 드라이버는 프로그램이 요청한 버퍼 대신 제어판 설정을 쓴다. `driver` 줄의 `buffer=`가 실제 값이다.
- 드라이버가 버퍼 변경이나 리셋을 알리면 엔진은 출력을 잠근다. 다시 듣려면 `r`이 필요하다(자동 재개 없음).
