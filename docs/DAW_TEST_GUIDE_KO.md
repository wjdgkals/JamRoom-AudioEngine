# DAW에서 JamRoom Bridge(VST3) 시험 안내 (Cakewalk 기준, 다른 DAW로 확장 가능)

Stage 4.5.5j. 이 안내의 단계는 **아직 실제 DAW에서 실행된 적이 없다(NOT TESTED)**. 지금까지 확인한 범위는 다음뿐이다.

- 플러그인 빌드(Linux 로컬, Windows CI)
- pluginval 검증
- 최소 시험 호스트(`bridgehost`)와 본체(`p2bridge mode=body`)를 함께 띄운 2 프로세스 시험
- 모의 DAW 벤치
- 결과 로그: 흉내 낸 DAW와 시험 호스트로 확인(BL-017)

처음 실행하는 사람이 결과를 기록한다. 실제 DAW에서 실행하고 기록한 경우에만 "DAW 호환성 시험 성공"으로 적는다. 구조는 `docs/VST3_BRIDGE_IO.md`를 참고한다.

## 0. 원칙

- **장치 소유:** VST 모드에서는 DAW가 오디오 인터페이스(ASIO)를 연다. JamRoom 본체는 장치를 열지 않는다. Standalone 도구(`p2win`)는 플러그인이 활성 상태인 동안 장치 열기를 거부한다(`error=daw_bridge_active`).
- **소리 안전:**
  - 헤드폰은 귀에서 떼고, DAW 마스터와 인터페이스 출력은 최소에서 시작한다.
  - 본체의 출력은 열릴 때마다 **잠겨 있다.** 플러그인 창에서 **Recover**를 눌러야 원격 소리가 들린다.
  - **Stop**은 즉시 원격 소리를 끈다. 잠긴 출력은 스스로 다시 열리지 않는다.
  - 원격 소리는 플러그인 안에서 ±0.5(−6 dBFS)로 제한된다.
- **입력:** 처음 단계(D1–D6)는 마이크와 악기를 연결하지 않는다. 트랙 입력은 비워 두거나 DAW에 이미 있는 오디오 클립을 쓴다. 실제 악기 시험(D7)은 앞 단계가 모두 정상일 때 별도로 판단한다.
- **네트워크:** 본체의 상대(B)는 같은 PC 안의 가상 참가자이며 127.0.0.1 루프백만 쓴다. 외부로 아무것도 보내지 않는다.
- **샘플레이트:** 48 kHz와 44.1 kHz 프로젝트를 지원한다(44.1 kHz는 BL-055부터, 실제 DAW 확인 전). 그 밖의 레이트에서는 연결되지 않고 소리가 그대로 통과한다(의도된 동작). 순서대로 하는 시험은 48 kHz에서 한다.
- **배포:** 직접 빌드한 플러그인과 실행 파일은 개인 시험용이다. 다른 사람에게 배포하지 않는다(`docs/LICENSING.md`).

## 1. 준비

| 항목 | 내용 |
|---|---|
| PC | Windows 10/11 x64. 전원 계획 "고성능" 권장 |
| DAW | Cakewalk by BandLab(또는 Cakewalk Sonar). 다른 DAW는 6절 참고 |
| 장치 | 공급사 ASIO 드라이버가 설치된 오디오 인터페이스(예: Ampero II, Scarlett Solo) |
| 빌드 도구 | Visual Studio 2022(C++ 데스크톱 개발), CMake 3.22 이상, Git |

## 2. 빌드

**`tools\windows\build.cmd`로 이미 만들었으면(`docs/START_HERE_KO.md` 1절) 이 절은 건너뛴다.** `out\JamRoomTest\JamRoom Bridge.vst3` 폴더를 아래의 VST3 폴더에 복사하고, 본체는 `out\JamRoomTest\p2bridge.exe`를 쓴다.

```bat
git clone https://github.com/wjdgkals/JamRoom-AudioEngine.git && cd JamRoom-AudioEngine
git checkout research/autonomous-audio
cmake -S . -B build -G "Visual Studio 17 2022" -A x64 -DJAE_WINDOWS_DEVICE=ON -DJAE_BRIDGE_PLUGIN=ON
cmake --build build --config Release --target jamroom_bridge_VST3 p2bridge
```

- 구성 단계에서 SonoBus(JUCE 7.0.8)를 받고 체크섬을 확인한다. `Verified ... pinned files (juce_plugin.sha256)`가 나와야 한다.
- 플러그인 위치: `build\jamroom_bridge_artefacts\Release\VST3\JamRoom Bridge.vst3`(폴더). 이 폴더 전체를 `C:\Program Files\Common Files\VST3\`에 복사한다(관리자 권한 필요).
- 본체 위치: `build\Release\p2bridge.exe`

빌드가 실패하면 오류 전문을 저장하고 멈춘다(기록: F0).

## 3. Cakewalk 설정

1. Edit → Preferences → Audio → Playback and Recording: Driver Mode = **ASIO**.
2. Audio → Devices: 시험할 인터페이스의 입력·출력을 선택한다.
3. Audio → Driver Settings:
   - Sampling Rate = **48000**.
   - ASIO 버퍼는 제조사 제어판(ASIO Panel 버튼)에서 256으로 시작한다.
4. File → Preferences → File → VST Settings: VST3 폴더 스캔(Scan). 플러그인 목록에 "JamRoom Bridge"(제작사 "JamRoom")가 보여야 한다.
5. 새 프로젝트를 만들고, 프로젝트 샘플레이트가 48 kHz인지 확인한다.

## 4. 시험 순서

### 공통: 본체 실행

명령 프롬프트에서 본체를 먼저 실행한다. 본체는 플러그인을 기다리며, 1초마다 상태를 출력한다. **D1부터 D7까지 한 번에 이어서 하고, 결과는 `log=`에 적은 파일 하나에 모인다**(화면에도 같은 내용이 나온다).

```bat
build\Release\p2bridge.exe --allow-loopback-and-recover 3600 mode=body block=256 lead=2 aoo_ms=10 log=daw_256.log
```

본체 창에서 글자를 치고 Enter를 누른다.

| 키 | 언제 |
|---|---|
| `1`–`7` | 그 단계(D1–D7)를 **시작하기 직전**. 이후의 끊김, 버튼, 연결 횟수가 그 단계의 몫으로 기록된다. 앞 단계로 돌아가도 된다(이어서 더해진다) |
| `x` | 끊김, 잡음, 이중 소리처럼 **이상한 소리를 들었을 때 바로**. 시각이 남는다 |
| `q` | 시험을 마칠 때. 단계별 요약을 쓰고 끝난다. Ctrl+C나 창 닫기로 끝내도 요약이 남는다 |

- 같은 이름의 로그가 이미 있으면 시작하지 않는다(앞 결과를 지우지 않기 위해서). 이름을 바꾼다. D6의 "본체 다시 실행"도 새 이름으로 한다.

- 상대(가상 참가자 B)는 440 Hz 사인파(진폭 0.1, −20 dBFS)를 보낸다. Recover 뒤에는 이 소리가 들려야 한다.
- 블록 128 시험은 `block=128 lead=3 aoo_ms=5`, 64 시험은 `block=64 lead=4 aoo_ms=5`로 실행한다(4.5.5i 후보 설정).
- 로그에는 장치 이름이나 경로가 남지 않는다.

### 단계

| 단계 | 내용 | 확인할 것 |
|---|---|---|
| D1 | 오디오 트랙 1개에 JamRoom Bridge 삽입. 입력 없음, 재생 정지 상태 | 플러그인 창 상태: "Connected. JamRoom output is locked: press Recover to start." 본체 로그: `bridge_open rate=48000 daw_max_block=<버퍼>`. 아직 소리 없음 |
| D2 | 플러그인 창에서 **Recover** | 본체 로그 `plugin_recover -> accepted`, `recover_applied`. 상태: "Connected. Sending and receiving." 440 Hz가 작게 들림. 2분간 끊김·클릭 여부 |
| D3 | DAW 재생·정지·되감기·루프를 여러 번 | 소리가 계속되어야 함(장치 시간은 DAW 재생 위치와 무관). 정지 중 DAW가 플러그인 호출을 멈추면 본체가 `bridge_fault reason=stalled`로 잠근다. 이 경우 Recover로 복구되는지와 DAW 정지 시의 동작을 기록 |
| D4 | 모니터: 플러그인 "Monitor input (dry)" 켬/끔, DAW 입력 모니터링(트랙의 Input Echo) 켬/끔 | 입력이 두 번 들리는지(이중 모니터링). DAW 입력 모니터링을 쓸 때는 플러그인 Monitor를 끄는 것이 권장 설정 |
| D5 | ASIO 버퍼 변경(256 → 128 → 64, 제조사 제어판) | 매번 본체 로그 `bridge_fault reason=restarted` 또는 `disconnected` 뒤 `bridge_open`(잠김). Recover로 복구. 플러그인 창의 "Bridge latency: N samples"가 새 버퍼와 같은지 |
| D6 | 수명주기 | 아래 표 |
| D7 | (별도 판단) 악기 입력 | 입력 게인을 낮게 두고 트랙 입력을 인터페이스 입력으로 지정. 본체 상태 줄의 `daw_peak_at_peer`가 0보다 커지는지(상대에 도달). 이중 모니터링 여부 |

D6 수명주기 항목:

| 동작 | 기대 |
|---|---|
| 플러그인 Bypass(Cakewalk FX bypass) | 원격 소리가 사라지고 입력만 통과. 본체는 결함 없음. 해제하면 원격 소리 복귀(Recover 불필요) |
| 플러그인 Stop | 원격 소리 즉시 꺼짐. 본체 `plugin_stop -> emergency_stop=1`. Recover로 복구 |
| 본체 창 닫기(Ctrl+C) | 원격 소리 꺼짐, 플러그인 상태 "Waiting for JamRoom". DAW는 계속 동작해야 함 |
| 본체 다시 실행 | `bridge_open`(잠김) → Recover로 복구 |
| 같은 프로젝트에 JamRoom Bridge 두 번째 삽입 | 두 번째 창: "Busy" 상태로 소리 통과만. 첫 번째 제거 후 두 번째를 다시 활성화하면(트랙 FX 끔/켬) 인계 |
| 프로젝트 샘플레이트 44.1 kHz로 변경 | 본체 `bridge_fault`(restarted 또는 disconnected) 뒤 `bridge_open rate=44100`(잠김). Recover로 복구. 음높이가 바뀌지 않아야 함 |
| 프로젝트 샘플레이트 96 kHz로 변경(장치가 되면) | 상태 "JamRoom needs 48 or 44.1 kHz", 본체 `bridge_refused reason=rate_not_supported`. 소리 통과만 |
| 오디오 내보내기(Export, 오프라인 렌더) | 상태 "Offline render", 본체 `bridge_fault reason=stopped`. 결과 파일에 원격 소리 없음. 끝나면 Recover |
| 프로젝트 저장 후 다시 열기 | 플러그인 스위치(Send/Receive/Monitor)가 복원됨. 다시 열 때 출력은 잠김(Recover 필요) |
| DAW 종료 | 본체 `bridge_fault reason=disconnected`. 본체는 다음 플러그인을 기다림 |
| DAW 실행 중 `p2win probe type=asio ...` | `error=daw_bridge_active`로 거부(장치를 열지 않음) |

## 5. 기록할 결과

**로그 파일 전체**와, 로그가 알 수 없는 다음 항목을 함께 남긴다.

- Windows 버전, DAW 이름과 버전, 장치 모델·드라이버 버전, ASIO 버퍼. 이름, 주소, 파일 경로는 적지 않는다(로그에도 남지 않는다).
- 들은 소리(끊김·클릭·이중 소리), 표의 기대와 다르게 움직인 항목.
- 플러그인 창의 상태 문구와 맨 아래 숫자("Underruns", "Dropped blocks").

로그의 맨 끝 `BODY summary` 아래에 단계마다 다음 줄이 나온다. `step=0`은 첫 키를 누르기 전이다.

| 줄 | 값 | 뜻 |
|---|---|---|
| `BODY step=N` | `longest_clean_s` | **먼저 볼 값.** 출력이 열린 채 빠진 소리가 하나도 없던 가장 긴 시간. D2는 120 이상이어야 한다 |
| | `underruns`, `dropped_blocks` | 본체가 늦어 DAW가 무음을 낸 호출 수, 본체에 닿지 못한 입력 블록 수 |
| | `locks no_ready`, `deadline` | 저절로 잠긴 횟수(데이터 공백, 본체의 처리 지각). Recover를 누를 때까지 무음이다 |
| | `you_marked` | `x`를 누른 횟수 |
| `... events` | `opened`, `recover_pressed`, `recover_applied`, `stop_pressed`, `refused`, `second_plugin` | 연결, 플러그인 버튼, 거부(레이트·블록), 두 번째 플러그인이 끼워진 횟수. `recover_pressed`가 `recover_applied`보다 많으면 눌러도 열리지 않은 때가 있다 |
| | `faults restarted`, `disconnected`, `stopped`, `stalled` | 연결이 끝난 이유: 버퍼나 레이트 변경, 플러그인 제거·DAW 종료, 오프라인 렌더, DAW가 부르지 않음(D3)이나 연속 지각 |
| `... daw` | `calls`, `other_size` | DAW가 플러그인을 부른 횟수와, 그중 알려 준 버퍼보다 작은 크기로 부른 횟수. 0이 아니면 블록을 나누는 DAW다 |
| | `bunched`, `late` | 앞 호출의 길이에 비해 절반보다 빨리 온 호출, 1.5배보다 늦게 온 호출. **언더런이 `bunched`가 많은 단계에 몰리면** DAW가 호출을 몰아서 하는 것이다(BL-002의 `daw_interval`) |
| | `send_off_s`, `one_channel_s`, `peak_at_peer` | Send를 껐거나 Bypass인 시간, 입력이 한 채널이던 시간, 상대에게 닿은 가장 큰 소리(D7) |
| `quality ... peer->daw` | `original_pct`, `interruptions`, `ticks_cut` | 상대의 소리가 DAW로 넘어가기까지의 품질(`docs/QUALITY_BL025.md`). **플러그인에서 생긴 언더런은 여기 없다.** 위의 `underruns`를 본다 |
| `quality ... daw->peer` | 같음 | 내 소리가 상대에게 들린 품질 |

연결 하나가 끝날 때마다 나오는 `BODY session=` 줄에는 프로젝트의 레이트(`rate`), 버퍼(`daw_max_block`), 호출 크기의 범위(`size_min`, `size_max`), 가장 긴 호출 간격(`longest_ms`), 본체가 깨어나는 데 걸린 시간(`body_wake_us`)이 있다. 그 아래 `underrun` 줄은 언더런 하나하나의 원인이다(`docs/VST3_BRIDGE_IO.md` 9.6절). 이벤트 줄(`bridge_open`, `bridge_fault`, `bridge_refused`, `plugin_stop`, `plugin_recover`, `recover_applied`)은 일어난 순서대로 있다.

판정(기록용):

- **DAW 호환성 시험 성공(해당 DAW·버퍼):** D1–D6이 표의 기대대로 동작하고, D2에서 `longest_clean_s`가 120 이상이고 끊김이 들리지 않는다.
- **부분 성공:** 연결과 소리는 되지만 언더런, 결함 또는 기대와 다른 수명주기 동작이 있다. 항목과 시각을 적는다.
- **실패:** 플러그인이 목록에 없음, 로드 실패, DAW 멈춤·충돌, 연결 안 됨.

## 6. 다른 DAW로 확장

같은 표를 쓰고 DAW별 메뉴만 바꾼다. 확인할 차이:

| 항목 | 확인 |
|---|---|
| 드라이버·레이트 | ASIO, 48 kHz 프로젝트 |
| 정지 중 플러그인 호출 | DAW마다 정지 중에도 `process`를 부르는지 다르다(D3). 부르지 않으면 정지 200 ms 뒤 본체가 잠근다 |
| 블록 크기 | 일부 DAW는 자동화나 루프 경계에서 블록을 나눈다. 플러그인은 1–1024 가변을 지원한다. 최대 블록이 1024를 넘는 설정(일부 DAW의 큰 재생 버퍼)은 거부된다 |
| 플러그인 지연 보고 | 0을 보고한다. DAW의 지연 보정(PDC)이 다른 트랙을 늦추지 않는지 확인 |
| 다중 스레드 처리 | 여러 트랙에 걸친 처리 스레드가 바뀌어도 단일 인스턴스면 문제없다. 다중 인스턴스는 첫 인스턴스만 연결된다 |

## 7. 알려진 제한

- 상대(B)는 같은 PC 안의 가상 참가자다. 실제 2인 합주 지연에는 상대 PC의 장치 지연과 네트워크 지연이 더해진다.
- 원격 소리는 기본이 모노이며 양쪽 채널에 같게 나온다. 본체를 `stereo=1`로 실행하면 DAW 트랙의 좌우를 그대로 보낸다(`docs/STEREO_BL015.md`, 실제 DAW 미검증). 브릿지 자체는 스테레오다(`docs/VST3_BRIDGE_IO.md` 8절).
- 브릿지의 추가 지연은 왕복 1 DAW 블록이다(48 kHz에서 64 → 1.3 ms, 128 → 2.7 ms, 256 → 5.3 ms).
- 64 프레임에서는 본체가 1.3 ms 안에 깨어나지 못하면 언더런이 난다(리눅스 클라우드 측정에서 관측). Windows에서의 동작은 측정되지 않았다.
