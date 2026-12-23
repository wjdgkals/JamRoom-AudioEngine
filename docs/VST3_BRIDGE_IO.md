# ASIO Direct와 VST3 Bridge의 공통 PCM 입출력 경계 (Stage 4.5.5i CP5, 설계만)

상태: **설계 문서**다. VST3 플러그인은 구현하지 않았고, 이 문서의 어떤 경로도 DAW나 실제 장치에서 실행되지 않았다. 대상 엔진은 `src/engine/P2Engine.hpp`(P2, SonoBus AOO 유지)다.

## 1. 목표와 원칙

- 두 모드가 같은 엔진 코어를 쓴다. 다른 것은 "누가 콜백을 부르는가"뿐이다.
  - **ASIO Direct(Standalone):** JamRoom이 장치를 연다. `DeviceBackend`(JUCE ASIO/WASAPI)가 콜백을 부른다.
  - **VST3 Bridge:** DAW가 장치를 소유한다. DAW가 플러그인의 `process()`를 부르고, 플러그인이 같은 콜백 계약으로 엔진에 블록을 넘긴다. **이 모드에서 JamRoom은 오디오 장치를 열지 않는다.**
- PCM은 Godot나 JSON 제어 경로로 가지 않는다. 엔진과 콜백 사이에서만 오간다.
- 출력 안전 계약(열 때 잠김, 명시적 Recover, 결함 후 자동 재개 없음, 표본 천장 0.5)은 두 모드에서 같다.

## 2. 현재 경계(이미 있는 것)

```
DeviceBackend ──open/start/stop/close──▶ DeviceSession ──▶ P2Engine
   (장치 스레드) capture(ins,ch,n) → render(outs,ch,n)
                 started(rate,buffer) / fault(reason)
```

- `DeviceSink`의 네 함수(`started`, `capture`, `render`, `fault`)가 이미 장치 독립 경계다. 엔진은 콜백 크기 n이 매번 달라도 동작한다(n과 네트워크 블록 B가 독립: CP3에서 dev ≠ block 조합으로 확인).
- 시간 정보는 콜백 프레임 누적(위치)과 콜백 진입 호스트 시각뿐이다(`DeviceTimeline`). 장치 드라이버의 하드웨어 시각을 쓰지 않는다.

따라서 VST3 Bridge는 **`DeviceBackend`의 새 구현 하나**(`HostBackend`)로 붙인다. 엔진, FrameQueue, AOO 경로는 바꾸지 않는다.

## 3. HostBackend (Bridge용 어댑터)

| DeviceBackend 함수 | Bridge에서의 의미 |
|---|---|
| `outputs()` | 빈 목록 또는 "DAW" 하나. 장치를 열거하지 않는다 |
| `open(request, actual)` | 장치를 열지 않는다. `setupProcessing`(레이트, 최대 블록)과 버스 배치를 `actual`에 그대로 쓴다. 요청 레이트와 다르면 실패를 보고한다(재샘플링 안 함) |
| `start(sink)` | `setActive(true)` 이후 첫 `process()`부터 `sink.capture/render`를 부르도록 무장 |
| `stop()` / `close()` | `setActive(false)` 또는 플러그인 해제. 진행 중인 `process()`가 끝난 뒤 반환(원자 상태 + 스핀, 오디오 스레드는 대기하지 않음) |

`process(data)` 한 번 = 장치 콜백 한 번:

1. `data.numSamples == 0`(파라미터만 전달)이면 아무것도 하지 않는다.
2. 입력 버스 → `sink.capture(ins, ch, n)`.
3. `sink.render(outs, ch, n)` → 출력 버스. 잠금 상태면 0.
4. 할당, 잠금, 대기, 로그 없음(기존 실시간 규칙 그대로).

## 4. 시간축

| 항목 | ASIO Direct | VST3 Bridge |
|---|---|---|
| 콜백 주체 | 드라이버 스레드 | DAW 오디오 스레드(여러 스레드일 수 있다) |
| 콜백 크기 | 대부분 고정(드라이버 버퍼) | 가변. 최대 블록 이하의 임의 크기, 자동화 분할로 1프레임도 가능 |
| 위치 | 콜백 프레임 누적 = 장치 시간 | 같은 방식(플러그인이 받은 프레임 누적). DAW의 `ProcessContext.projectTimeSamples`는 **쓰지 않는다**(재생 위치는 되감기·루프로 뒤로 간다) |
| 정지 | 장치 정지 = 콜백 없음 | DAW 정지 중에도 대부분 `process()`가 계속 온다. 일부 DAW는 정지 중 호출을 멈춘다 |
| 오프라인 렌더 | 해당 없음 | `kOffline` 처리 모드: 실시간 아님. **엔진을 열지 않거나 출력 잠금**(네트워크 PCM은 실시간에서만 의미) |

- 엔진의 `StreamClock`은 위치와 호스트 시각만 쓰므로 가변 블록에서도 같은 식이다. 다만 DAW가 블록을 몰아 부르면(버스트) 진입 시각 지터가 커진다. 리드 조건(`lead·B − B/4 > 최대 콜백`)은 **DAW 최대 블록** 기준으로 정한다.
- 콜백이 멈췄다 다시 오면(DAW 정지, 장치 재시작) 위치는 연속인데 호스트 시각이 뛴다. 기존 계단 판정(10 ms 이탈 4회)이 이를 축 계단으로 처리한다. Bridge에서는 **명시적 일시정지 신호**를 추가해 계단 판정 전에 출력을 잠근다(5절).

## 5. 생명주기와 모드 전환

```
Idle ─open→ Opened(잠김) ─start→ Running(잠김) ─Recover→ Running(열림)
  ▲            │                    │  fault / pause / 버퍼·레이트 변경 → Running(잠김)
  └──close─────┴──────stop──────────┘
```

| 사건 | 처리 |
|---|---|
| DAW `setActive(false)`, 플러그인 bypass | `stop()`: 출력 잠금, 엔진 정지. 재개 시 잠긴 채 시작 |
| DAW 레이트·최대 블록 변경(`setupProcessing` 재호출) | `close()` → `open()`. 새 generation, 잠김 |
| 처리 모드 오프라인 | 엔진 미시작 또는 출력 0 |
| 콜백 장기 부재(정지 중 호출 중단) | TX/RX 작업자는 위치가 진행하지 않으므로 대기. 재개 첫 콜백에서 축 계단 → 잠김 |
| Standalone ↔ Bridge 전환 | 한 프로세스에서 두 모드를 동시에 열지 않는다. 전환은 `close()` 완료 후 다른 백엔드로 `open()`. 참가자 세션(네트워크 연결)은 유지 가능하지만 PCM 경로는 새 generation |
| 같은 ASIO 장치를 DAW와 Standalone이 동시에 원함 | **Standalone이 열지 않는다.** Bridge 인스턴스가 활성인 동안 Standalone의 장치 열기는 "DAW가 장치를 사용 중" 오류로 거부(로컬 IPC 표지). 드라이버의 단일 소유 제한에 기대지 않는다 |

어느 경우에도 출력은 스스로 다시 열리지 않는다. Bridge UI의 "Recover" 버튼(또는 플러그인 파라미터 하나)만 연다.

## 6. 채널과 모노·스테레오

- 엔진 내부 전송은 현재 모노(참가자당 1채널)다. 공통 규칙:
  - 입력: 선택된 한 채널(기본 왼쪽) 또는 L+R 평균(−6 dB). 4.5.5i 범위에서는 정책만 정한다.
  - 출력: 개인 믹스(참가자별 gain/pan)를 스테레오 버스에 쓴다. 출력 버스가 모노면 L+R 합 −3 dB.
- VST3 버스 배치: 기본 입력 스테레오 1, 출력 스테레오 1. 모노 트랙 삽입을 위해 모노 배치도 수락(`setBusArrangements`).
- 사이드체인(다른 트랙을 송신원으로)은 이후 단계.

## 7. 피드백과 중복 모니터링 방지

| 위험 | 방지 |
|---|---|
| 내 연주가 엔진을 거쳐 다시 내 출력으로 | 엔진은 자기 송신 PCM을 개인 믹스에 넣지 않는다(기존 계약: 자기 슬롯 없음) |
| 원격 참가자 PCM이 다시 송신으로(루프) | 송신은 `capture` 입력만 쓴다. 출력 버스를 송신 입력으로 되돌리지 않는다. Bridge에서 플러그인 출력이 같은 트랙 입력으로 라우팅되면 DAW 루프가 된다 → 플러그인을 **트랙 삽입이 아닌 별도 리턴/버스**에 두는 안내, 그리고 입력과 직전 출력의 상관이 높으면 송신 차단(이후 단계 검토) |
| DAW 입력 모니터링 + 인터페이스 직접 모니터링 + 엔진 | 엔진은 로컬 모니터를 내보내지 않는다(기본). 로컬 모니터는 DAW나 인터페이스가 맡는다. 시험 안내(`ASIO_TEST_GUIDE_KO.md` A6)에서 이중 청취를 기록 |
| 플러그인 인스턴스 둘 이상 | 프로세스 전역 단일 엔진 소유. 두 번째 인스턴스는 비활성(출력 0) + 경고 |

## 8. 지연 보고

- Bridge는 `getLatencySamples()`로 **0**을 보고한다. 원격 PCM은 실시간 도착물이라 DAW의 플러그인 지연 보정(PDC)으로 앞당길 수 없다. 0이 아니면 DAW가 다른 트랙을 늦춰 전체 모니터링 지연이 늘어난다.
- 사용자에게는 네트워크 경로 지연(엔진 측정)과 DAW 버퍼를 따로 보여준다.

## 9. 미결 항목

1. SonoBus VST3(`SonoBusAudioProcessor`)의 처리 경로를 재사용할지, P2 엔진을 감싸는 새 최소 플러그인을 만들지(GPLv3 호환 확인 필요).
2. DAW별 정지 중 `process()` 호출 여부, 블록 분할 정책 실측(Reaper, Cubase, Studio One, Ableton).
3. 다중 스레드 `process()` 호출 DAW에서 위치 누적의 원자성.
4. 로컬 IPC 장치 소유 표지의 형식과 비정상 종료 시 해제.

## 10. 완료 기준(다음 단계용)

- `HostBackend` 단위 시험: 가변 블록(1…최대), 0프레임 호출, 정지·재개, 레이트 변경, 오프라인 모드.
- 기존 결정적 시험을 HostBackend로 다시 실행(콜백 패턴만 DAW형으로 바꿔 지연·누락 동일 확인).
- 실제 DAW 실행은 사용자 PC에서만 판정한다.
