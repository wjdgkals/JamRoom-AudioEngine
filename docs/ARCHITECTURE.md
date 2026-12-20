# 구조 — P2 직접 AOO 엔진

P2 엔진은 오디오 장치 콜백과 AOO 송수신을 분리한 저지연 합주 엔진이다. 장치 계층(`DeviceSession`)과 공통 Audio Core(`VirtualDevice`)를 그대로 쓰고, 그 위에 송신(TX)·수신(RX) 작업자와 위치 기반 전달 큐를 얹는다. 실시간 가상 장치, 결정적 시험 장치, Windows JUCE WASAPI 어댑터가 모두 같은 코어를 거친다.

## 1. 구성

```
 DeviceBackend (SimDevice | ManualDevice[시험] | JuceBackend WASAPI)
        │  capture(ins,n) → render(outs,n)          [장치 스레드, RT]
 DeviceSession: 잠금 시작, 결함, 마감, gate, timeline.publish
   ├─ CaptureFeed → InputPath.capture + 캡처 프레임 수(원자)
   ├─ SourceFeed  → FrameQueue.read(출력 위치, n) → Packet.a
   └─ VirtualDevice(Audio Core): 개인 믹스, 출력 천장 0.5, Recover/Stop
 DeviceTimeline ── StreamClock(비RT 리더: TX·RX 작업자마다 하나)
 TX 작업자: 캡처 프레임 ≥ (s+1)·B → InputPath.pull(B)
            → aoo_source_process(tag = 적분형 스트림 시각) → UDP
 RX 작업자: 수신 틱 k의 기한 = clock.timeUs(k·B) + B/4
            → aoo_sink_process(tag = 그 스트림 시각)
            → FrameQueue.write(출력 위치 (k+L)·B)
 소유자: open/start/stop/restart/Recover/Stop, 상태 보고
```

| 역할 | 위치 | 스레드 |
|---|---|---|
| 공통 Audio Core, EngineControl | `include/jamroom/`, `src/core/` | 장치·소유자 |
| 장치 계층 | `platform/windows/VirtualDevice.hpp`, `platform/windows/device/DeviceSession.hpp`, `DeviceTimeline.hpp`, `InputPath.hpp`, `Trace.hpp`, `EngineStats.hpp`. 이름과 달리 Windows 전용이 아니며 Linux에서도 빌드된다 | 장치 |
| Windows 어댑터 | `platform/windows/device/JuceWasapi.hpp`(JUCE 7 WASAPI, 선택적 ASIO) | JUCE 장치·메시지 |
| P2 엔진 | `src/engine/P2Engine.hpp`: Port(루프백 UDP), FrameQueue, StreamClock, TagAxis, P2Engine | TX·RX·소유자 |
| 실시간 가상 장치 | `platform/windows/device/SimDevice.hpp` | 가상 장치 |
| 측정 | `tools/Measure.hpp`(식별 신호 추적, 종단 지연) | 소유자 |

## 2. 실시간 경계

- 장치 콜백에서 하는 일은 `InputPath.capture`, 원자 카운터 갱신, `FrameQueue.read`(복사), Audio Core 믹스뿐이다. 블로킹 대기, 할당, 소켓, 로그는 없다. 큐와 링은 열 때 할당한다.
- 작업자가 대기, AOO 호출, 소켓을 맡는다. 장치 콜백과는 원자 변수만 공유한다.
- 출력은 열 때마다, 결함이 날 때마다 잠긴 상태로 시작한다. 명시적 Recover만 출력을 연다. 결함과 비상 정지는 스스로 재개하지 않는다. 모든 출력 샘플은 0.5 이하로 제한된다.

## 3. 장치 시계

- 스트림 시각은 **장치 프레임 위치의 함수**다. 작업자가 실제로 실행된 시각은 태그에 쓰지 않는다. 작업자가 언제 깨어날지만 호스트 시각으로 정한다.
- 시각 정보는 콜백 프레임 수(누적 = 위치)와 콜백 진입 호스트 시각(steady clock)뿐이다. 고정 JUCE 7.0.8은 WASAPI `IAudioClock` 위치와 ASIO `ASIOTime`을 콜백에 넘기지 않는다.
- `StreamClock`은 지수 망각 최소제곱(20 s 지평, 2 s 최소 구간)으로 레이트를 추정한다. 10 ms 넘는 이탈이 4회 연속이면 축 계단으로 판정한다(첫 유효 적합 전에도 공칭 레이트 기준으로 검사).
- 태그는 적분형이다: `tag(s) = tag(s−1) + B / 추정 레이트`. 오프셋 갱신과 계단은 태그에 들어가지 않고 누락 프레임으로만 나타난다. AOO의 시간 DLL은 태그 간격만 사용한다.
- 정확도 한계: 콜백 진입 지터가 그대로 들어간다. WASAPI에서는 콜백 진입과 실제 DAC 시각 사이에 버퍼 깊이만큼 상수 차이가 있다(지연에만 영향). 드라이버가 버린 샘플 수는 직접 알 수 없어 계단 크기로 근사한다.
- 서로 다른 컴퓨터 사이의 측정에는 시계 오프셋 추정이 필요하다. `Trace.hpp`의 시각은 한 호스트 안에서만 비교한다.
- 장치 간 드리프트 보정은 AOO 동적 리샘플링에 맡기며, 이 엔진에서 따로 완성하지 않았다.

## 4. 전달 큐(FrameQueue)

- RX 블록 k는 출력 위치 `(k+L)·B`에 쓴다(L = 리드 블록 수).
- 장치는 `[pos, pos+n)` 구간을 위치로 찾아 복사한다. 빠진 블록 범위는 0으로 채우고 `missing`을 센다. 일부가 비면 그 소스는 준비되지 않은 것으로 처리된다.
- 지난 위치에 대한 쓰기(late)는 버리고 센다. 오래된 PCM은 재생하지 않는다.
- 리드 조건: `lead·B − B/4 > 최대 콜백`. AOO 싱크 버퍼는 상대 장치의 최대 콜백 버스트보다 커야 한다.

## 5. 알려진 동작(제품 정책 그대로)

- 준비된 소스가 없는 콜백이 한 번이라도 있으면 Audio Core가 출력을 잠근다(`noReadySources`). 명시적 Recover 전에는 재개하지 않는다. 가변 콜백 버스트가 AOO 버퍼(10 ms)를 넘을 때 재현된다. 20 ms 버퍼에서는 정상이지만 지연이 늘어난다.
- 공급 부족(큐 누락, AOO 싱크 비재생)과 장치 결함을 구분하는 설계는 향후 과제이며, 자동 재개는 어떤 경우에도 하지 않는다.
- 적합 레이트 태그는 AOO 동적 리샘플링을 유발한다(블록 상관 ≥ 0.88). 공칭 태그 비교 모드(`nominal_tags=1`)는 표본 단위로 일치하지만 장치 간 드리프트를 전달하지 않는다.

## 6. Windows 어댑터

`tools/p2win/p2win.cpp`는 한 프로세스 안에 엔진 두 개를 둔다. A는 실제 장치(JUCE WASAPI, 선택적 ASIO), B는 소리 없는 가상 장치다. 둘은 127.0.0.1 루프백으로 연결된다.

- 장치 선택은 정확한 이름으로만 한다(기본 장치로 대체하지 않음). `list`는 이름을 콘솔에만 출력하고 로그 파일에는 쓰지 않는다.
- 기본 입력은 합성 신호다. `input=device`일 때만 장치 입력을 쓴다.
- A의 출력은 사용자가 `r`을 입력할 때만 열린다. `s`는 비상 정지, `t`는 명시적 재시작(새 generation, 다시 잠김)이다.
- 출력 레벨은 −60…−12 dBFS로 제한된다(기본 −30).
- MSVC 빌드는 Windows CI에서 확인했다. 실제 장치 실행은 **NOT TESTED**다. 시험 절차는 `docs/PC_TEST_GUIDE.md`에 있다.
- Windows에서 작업자 대기는 고해상도 대기 타이머(`tools/WinTimer.hpp`)를 쓴다. 기본 타이머 틱(약 15.6 ms)으로는 5.3 ms 주기를 지킬 수 없다.
