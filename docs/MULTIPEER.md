# Stage 4.5.5d 다중 참가자 구조 (CP1 설계)

> 범위: 같은 호스트의 UDP 루프백과 합성 PCM. 외부 인터넷, NAT, 계정·방 서버는 없다. 제품 안전 계약은 바꾸지 않는다.

## 1. 단일 참가자에 묶여 있던 곳 (기준 `99224a0`)

| 위치 | 단일 참가자 가정 |
|---|---|
| `P2Engine` `Port tx_, rx_` | 각 소켓이 `connect()`로 상대 소켓 하나에 고정된다. 받은 패킷의 송신자를 구분하지 않는다 |
| `P2Engine::setupAoo` | `aoo_source` 하나에 sink(=상대 RX) 하나를 `add_sink`로 붙이고, `aoo_sink` 하나로 받는다 |
| `P2Engine::queue_` | `FrameQueue` 하나: 받은 PCM 전체가 한 큐로 간다 |
| `P2Engine::fill` | `packet.a`만 채우고 `whoA = 1`로 고정, `b`는 쓰지 않는다 |
| `Packet` (`VirtualDevice.hpp`) | 모노 평면 `a`, `b`와 `readyA/B`, `whoA/B` 두 칸으로 고정 |
| `VirtualDevice` | 열 때 Audio Core 소스를 정확히 두 개(`a_`, `b_`) 등록하고 코어 용량도 2로 준비한다. 참가자 교체(`renew`)는 "다른 한 슬롯이 등록돼 있음"을 전제로 한다 |
| `DeviceSession` | `readyA = readyB = false` 후 fill, `sourceA/B()`만 노출 |
| `p2dev`, `vdev` | 엔진 두 개를 서로 `connect`하고 A→B, B→A 두 방향만 측정한다. 측정은 수신 출력과 송신 식별 신호의 정규화 상관(한 신호)이다 |

`AudioCore`는 이미 소스 32개(`maxSources`), 소스별 gain·pan·mute, 소스별 미터, 소스 핸들의 incarnation을 지원한다. `EngineControl`의 gain/pan/mute/state 명령도 `SourceHandle` 기준이다. 따라서 병목은 코어가 아니라 그 아래(Packet·VirtualDevice)와 P2 엔진의 전송 구조다.

## 2. AOO가 제공하는 것 (SonoBus `35f1062`의 AOO; CP7에서 `send_format` 1줄 수정, `third_party/README.md`)

- `aoo_source`는 sink 목록을 가진다(`add_sink`/`remove_sink`, `sink_mutex_` 쓰기 잠금으로 스레드 안전). `send()`는 한 블록을 **한 번 인코딩**하고 같은 패킷을 sink마다 보낸다. 재전송 요청과 포맷 요청은 sink별로 처리된다.
- `aoo_sink`는 들어오는 source마다 `source_desc`를 만들고 `process()`에서 **모든 source를 한 버퍼에 합산**한다. 따라서 sink 하나로는 참가자별 PCM을 분리할 수 없다.
- 메시지 라우팅은 `handle_message(..., endpoint, reply)`의 `endpoint` 포인터와 OSC 주소의 id로 한다. 소켓 주소는 AOO가 아니라 호스트가 구분한다.

## 3. 설계 후보

| 후보 | 내용 | 장점 | 단점 |
|---|---|---|---|
| A. 참가자마다 P2Engine 한 쌍 | 상대마다 엔진(source+sink+작업자 2개)을 따로 둔다 | 기존 코드 그대로 | 장치·DeviceSession이 하나뿐이라 엔진 여러 개가 한 장치를 공유할 수 없다. 작업자 2N개, 같은 입력을 N번 인코딩 |
| B. sink 하나로 모두 받기 | AOO sink 합산 결과를 그대로 재생 | 가장 단순 | 참가자별 볼륨·팬·음소거·미터·준비 상태가 불가능. 한 참가자의 결손이 합산 신호 전체를 바꾼다 |
| **C. source 1 + 참가자별 sink, 작업자 2개 (선택)** | 송신은 source 하나에 sink N개. 수신은 참가자 슬롯마다 sink·FrameQueue·통계를 두고 RX 작업자 하나가 모든 슬롯을 같은 틱에 처리 | 인코딩 1회, 참가자별 PCM·상태 분리, 작업자 수 고정, 기존 1:1과 같은 시간 축(틱 k → 블록 k+lead) | RX 틱의 처리 시간이 참가자 수에 비례한다(측정해 판단) |
| D. 참가자별 RX 작업자 | C에서 RX 작업자만 슬롯마다 둔다 | 한 참가자의 처리 지연이 다른 참가자의 틱을 늦추지 않는다 | 스레드 N개, 깨우기 지터 N배. 루프백 측정에서 RX 틱 비용이 문제일 때만 검토 |

선택: **C**. 근거: 요구사항(인코딩 최소화, 작업자를 참가자 수에 비례해 늘리지 않음)을 만족하고, 단일 장치·단일 DeviceSession 구조를 유지한다. RX 틱 처리 시간(`rx_tick_max_us`)을 기록해 D가 필요한지 판단한다.

## 4. 구조

```
장치 콜백 ─ capture → InputPath ───────────────► TX 작업자: InputPath.pull → aoo_source_process(1회)
         └ fill: 슬롯 i마다 FrameQueue[i].read          → aoo_source_send → 활성 슬롯의 sink 주소마다 sendto
                 → Packet.planes[i], ready[i], who[i]
                 → VirtualDevice: 슬롯 i = 코어 소스 i      RX 작업자(1개): 틱 k에 RX 소켓을 비우며 송신 주소로 슬롯을 찾음
                 → AudioCore 개인 믹스(gain/pan/mute)        → 활성 슬롯마다 aoo_sink_process → FrameQueue[i].write(k+lead)
```

### 4.1 Packet과 VirtualDevice (CP2)

- `Packet`은 고정 크기 `packetSources = 8`개의 모노 평면과 `ready[]`, `who[]`를 가진다. 장치 계층 용량(8)은 Audio Core 용량(32)과 별개이며, 8명 합주를 보장한다는 뜻이 아니다.
- `DeviceSession::setSources(n)`(열기 전, 1..8, 기본 2)이 `VirtualDevice::open(..., sources)`로 전달되어 코어 소스 n개를 등록한다. 코어는 n+1개 용량으로 준비해 교체용 여분 한 칸을 둔다.
- 슬롯 i의 `who[i]`가 바뀌면(새 참가자 incarnation) 콜백 스레드가 코어 처리 전에 그 슬롯의 소스를 지우고 새로 등록한다. 새 소스는 기본 믹스(gain 1, 중앙, 음소거 아님)로 무음에서 램프된다. 이전 핸들로 온 명령은 `staleSource`로 거부된다. 기존 A/B의 의미(4.5.4c)를 슬롯 수만 늘려 그대로 쓴다. 다른 등록 소스가 없으면(슬롯 1개) 여분 칸에 새 소스를 먼저 등록한 뒤 옛 소스를 지운다. 그래서 교체가 출력 잠금을 일으키지 않는다.
- 기존 `PcmFeed`(SonoBus 경로 시험)는 슬롯 0, 1을 그대로 쓴다. 기존 A/B 시험은 필드 이름만 `planes[0]/[1]`, `ready[0]/[1]`, `who[0]/[1]`로 바꿔 같은 의미로 유지한다.

### 4.2 참가자 슬롯 (CP3, CP4)

엔진은 `maxPeers = packetSources`개의 슬롯을 열기 전에 힙에 한 번 할당한다(실시간 경로에서 할당 없음). 슬롯 하나:

| 항목 | 소유 |
|---|---|
| 제어어 `ctl = epoch << 2 \| state` (vacant/active/removing), 상대 TX·RX 주소, `who`(엔진 안에서 유일한 참가자 incarnation) | 소유자 스레드가 쓰고 release로 게시 |
| `aoo_sink`와 그 endpoint | 소유자가 만들고(작업자가 쓰지 않는 vacant 상태에서) 지운다(RX 작업자가 제거를 확인한 뒤) |
| `FrameQueue` | 작성자 RX 작업자, 독자 장치 콜백. 슬롯 단어에 epoch 하위 16비트를 넣어 다른 incarnation의 PCM은 절대 일치하지 않는다 |
| TX 쪽 sink 등록 | TX 작업자가 epoch 변화를 보고 `add_sink`/`remove_sink`를 직접 호출하고 확인(`txAck`) |
| 참가자별 통계(재생 틱, 지각, 누락, 큐 점유) | 각 필드는 쓰는 스레드가 하나 |

수명:

1. `addPeer` (소유자): vacant 슬롯을 골라 주소·who를 쓰고, 열린 상태면 sink를 만들어 `ctl = (epoch+1, active)`를 게시한다.
2. TX·RX 작업자: 다음 스텝에서 epoch 변화를 확인한다. TX는 sink를 등록하고, RX는 그 슬롯을 처리 목록에 넣는다. 각각 ack를 남긴다.
3. 장치 콜백: active 슬롯만 읽는다. vacant/removing 슬롯은 0과 not ready, `who = 0`으로 두고 큐의 소비 위치만 진행한다.
4. `removePeer` (소유자): `ctl = (epoch+1, removing)`. 장치는 다음 콜백부터 그 슬롯을 읽지 않는다. 작업자는 sink 사용을 멈추고 ack한다.
5. `reap` (소유자): 두 작업자의 ack가 epoch에 도달하면 sink를 지우고 slot을 vacant로 돌린다. 작업자가 돌지 않으면(닫힘) 즉시 정리한다.
6. 같은 슬롯에 새 참가자: 새 epoch·새 who. 장치는 새 who로 코어 소스를 교체하므로 이전 참가자의 gain/pan/mute가 남지 않는다. 이전 epoch로 쓴 큐 단어는 읽히지 않는다.

재시작(`restart`, 장치 새 generation)은 작업자를 멈춘 상태에서 모든 sink와 source를 새로 만들고 active 슬롯을 다시 등록한다. 출력은 다시 잠겨 명시적 Recover를 기다린다.

### 4.3 개인 믹싱

참가자별 볼륨·팬·음소거는 기존 `EngineControl` 명령(gain/pan/mute)을 슬롯의 현재 `SourceHandle`로 보낸다. 미터는 `state` 명령 결과의 소스 미터(pre-fader peak/rms, post peak)다. 소유자는 `sourceOf(slot)`과 `whoOf(slot)`으로 핸들이 원하는 참가자의 것인지 확인하고, 교체 경합 시 명령은 `staleSource`로 거부된다(다른 참가자에게 적용되지 않음).

### 4.4 안전 계약 (변경 없음)

출력은 열 때 잠기고 명시적 Recover로만 열린다. 비상 정지·장치 오류·권한 상실은 스스로 풀리지 않는다. 출력 상한 0.5. 준비된 소스가 하나도 없으면 기존대로 `noReadySources` → 출력 잠금(모든 참가자 공급 단절 = 전체 잠금). 준비된 참가자가 하나라도 있으면 그 블록은 계속 렌더되고 결손 참가자는 무음이다(코어의 기존 동작). 일시 공급 부족의 자동 복구는 추가하지 않는다.

### 4.5 비용 예상

- 메모리: 슬롯당 FrameQueue 16 × 4 KiB ≈ 64 KiB + AOO sink 버퍼(10 ms, PCM16). 슬롯 8개면 엔진당 큐 약 0.5 MiB(힙, 열기 전 할당).
- CPU: TX는 인코딩 1회 + 패킷 N개 전송. RX는 틱마다 sink N개 처리와 큐 N개 쓰기. 장치 콜백은 큐 N개 읽기와 코어 믹스 N개 소스.
- 네트워크: 참가자당 PCM16 모노 48 kHz ≈ 768 kbit/s + 헤더, 송신은 상대 수에 비례.

## 5. 측정 방법 (CP5, CP6)

공통 구현: `tools/MultiMeasure.hpp` (결정론적 시험 `mdev`와 실시간 도구 `p2multi`가 같은 판정을 사용).

- 참가자마다 다른 시드의 식별 잡음(`trace::ident`, 시드 1001 + 1000·i)을 보낸다.
- 출력을 256 프레임 블록마다 **모든 참가자 신호의 선형 결합으로 동시에 최소제곱 적합**한다. 참가자 하나당 탭 3개(지연 lag−1, lag, lag+1)를 쓴다. AOO 동적 리샘플링은 스트림을 프레임 일부만큼 늦추는데(선형 보간), 정수 지연 하나로는 이를 표현할 수 없어 다른 참가자의 잔여 성분이 모든 잔차에 남았다(CP5 첫 구현에서 n3 이상 판정 실패의 원인).
- 참가자 q의 판정: **다른 참가자의 적합 성분을 뺀 잔차를 q의 탭 3개로 회귀한 다중 상관 R ≥ 0.8**. 지연은 처음 8192 프레임 상관 탐색(임계 0.08)으로 찾고, 블록마다 ±2 프레임 추적한다. 참가자가 하나면 1:1 기준(최적 단일 지연 상관 ≥ 0.8) 이상으로 엄격하다.
- gain 추정 = q의 탭 합(모노·좌·우). 개인 믹스의 gain·pan·mute 검증에 사용한다.
- 판정 구간의 모든 블록을 센다. 실패 블록도 분모에 포함하며, 통과 블록만 골라 지연을 재지 않는다.
- 실시간 도구는 8블록 연속 실패 시 지연을 다시 탐색한다(장치 일정 이동 대응, 횟수를 `reacquired`로 보고). `mdev`는 의도된 실패 구간이 있어 재탐색을 끈다.
- 지연(실시간): 청취자 장치의 handoff 시각 − 송신자 InputPath ring에 그 입력 프레임이 들어온 시각. 같은 프로세스, 같은 steady clock을 쓴다.
- 방법 검증:
  - `mdev`: 전체 적합의 블록 잔차 NMSE 최악 1.4e-6(2명) ~ 6.2e-6(8명). mute 참가자의 gain 0과 pan 좌우 비율을 확인했다.
  - `p2multi`(음성 대조): 청취자 자신의 신호는 출력에 없다(로컬 모니터 없음). 같은 분석이 이를 한 블록도 식별하지 않아야 하며, 이를 판정 조건에 포함한다.

## 6. 결과 요약

- 결정론적 결과(CP5)와 실시간 결과(CP6): `docs/TESTING.md`의 Stage 4.5.5d 절.
- 복구 설계(CP8)와 그 구현(Stage 4.5.5e): `docs/RECOVERY_455E.md`, 결과는 `docs/TESTING.md` 3c절.
