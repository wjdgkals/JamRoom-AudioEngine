# DAW에서 JamRoom Bridge(VST3) 시험 안내 (Cakewalk 기준, 다른 DAW로 확장 가능)

Stage 4.5.5j. 이 안내의 단계는 **아직 실제 DAW에서 실행된 적이 없다(NOT TESTED)**. 지금까지 확인한 범위는 다음뿐이다.

- 플러그인 빌드(Linux 로컬, Windows CI)
- pluginval 검증
- 최소 시험 호스트(`bridgehost`)와 본체(`p2bridge mode=body`)를 함께 띄운 2 프로세스 시험
- 모의 DAW 벤치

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
- **샘플레이트:** 48 kHz만 지원한다. 44.1 kHz 프로젝트에서는 연결되지 않고 소리가 그대로 통과한다(의도된 동작).
- **배포:** 직접 빌드한 플러그인과 실행 파일은 개인 시험용이다. 다른 사람에게 배포하지 않는다(`docs/LICENSING.md`).

## 1. 준비

| 항목 | 내용 |
|---|---|
| PC | Windows 10/11 x64. 전원 계획 "고성능" 권장 |
| DAW | Cakewalk by BandLab(또는 Cakewalk Sonar). 다른 DAW는 6절 참고 |
| 장치 | 공급사 ASIO 드라이버가 설치된 오디오 인터페이스(예: Ampero II, Scarlett Solo) |
| 빌드 도구 | Visual Studio 2022(C++ 데스크톱 개발), CMake 3.22 이상, Git |

## 2. 빌드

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

명령 프롬프트에서 본체를 먼저 실행한다. 본체는 플러그인을 기다리며, 1초마다 상태를 출력한다.

```bat
build\Release\p2bridge.exe --allow-loopback-and-recover 1800 mode=body block=256 lead=2 aoo_ms=10 > body_D1.log
```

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
| 프로젝트 샘플레이트 44.1 kHz로 변경 | 상태 "JamRoom needs 48 kHz", 본체 `bridge_refused reason=rate_not_supported`. 소리 통과만 |
| 오디오 내보내기(Export, 오프라인 렌더) | 상태 "Offline render", 본체 `bridge_fault reason=stopped`. 결과 파일에 원격 소리 없음. 끝나면 Recover |
| 프로젝트 저장 후 다시 열기 | 플러그인 스위치(Send/Receive/Monitor)가 복원됨. 다시 열 때 출력은 잠김(Recover 필요) |
| DAW 종료 | 본체 `bridge_fault reason=disconnected`. 본체는 다음 플러그인을 기다림 |
| DAW 실행 중 `p2win probe type=asio ...` | `error=daw_bridge_active`로 거부(장치를 열지 않음) |

## 5. 기록할 결과

- 본체 로그의 이벤트 줄 전부(`bridge_open`, `bridge_fault`, `bridge_refused`, `plugin_stop`, `plugin_recover`, `recover_applied`)와 마지막 `status` 3줄(`records`, `underruns`, `overflows`).
- 플러그인 창 아래 줄: "Bridge latency", "Underruns", "Dropped blocks".
- Windows 버전, DAW 이름과 버전, 장치 모델·드라이버 버전, ASIO 버퍼, 들은 소리(끊김·클릭·이중 소리), 실패 시 그 시각.

판정(기록용):

- **DAW 호환성 시험 성공(해당 DAW·버퍼):** D1–D6이 표의 기대대로 동작하고, D2에서 2분간 `underruns`가 늘지 않으며 끊김이 들리지 않는다.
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
