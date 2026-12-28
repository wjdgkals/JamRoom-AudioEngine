# BL-023 옵션 정리와 제품 기본값 제안

상태: **제안**(2026-12-27, run-20261227-0057). 이 문서는 기본값을 바꾸지 않는다. 기본값 변경과 옵션 제거는 사용자 승인 대상이다(`AUTONOMY.md` 5절). 근거는 모두 가상 장치와 루프백이고, 실제 ASIO·DAW·인터넷에서는 확인하지 않았다.

## 1. 결론

1. 지금 기본값은 2명일 때 회선이나 장치가 한 번 흔들리면 **Recover를 누를 때까지 무음**이 된다. 이것을 없애는 옵션은 `supplyHoldMs`(제한된 무음 유지, APR-002) 하나다. 나머지는 이것이 켜져 있어야 2명에서 효과가 있다.
2. 제품 후보는 `supplyHoldMs=500`, `conceal`, `adaptive`(Balanced), `skipStall` + `deviceStallMs=5000`이다. `sincResampler`와 스테레오는 음질 선택이고 안정성과 무관하다.
3. 후보 전체를 켜도 **문제가 없는 회선에서는 지연이 7프레임(0.15 ms, `sincResampler`의 몫)만 늘고 끊김이 없다**(`candidate-*`).
4. 기본으로 켜기 전에 실제 두 컴퓨터에서 후보와 지금 기본값을 비교해야 한다(BL-203, 5절). APR-002·006·009의 승인 조건이 그 확인이다.

## 2. 후보 조합 시험(`candidate-256/128/64`)

2명, 25초 가운데 10초 동안 양쪽에 장애를 동시에 넣는다. 조건 2가지(`wireless`: 흔들림·손실·순서 바뀜·25 ms 멈춤, `everything`: 여기에 40 ms 두절과 작업자 정지)에 **장치 자체의 정지(18–60 ms)**와 시계 차이를 더했고, 시드 3개씩 양쪽을 세어 12번이다. 일부러 심하게 만든 조건이며 평균적인 회선의 모습이 아니다.

| 켠 것(그 밖은 기본값) | 잠김 256 / 128 / 64 | 끊긴 횟수 | 무음 합계(ms) | 끝난 뒤 늘어난 지연(평균 ms) |
|---|---|---|---|---|
| 없음(지금 기본값) | **12 / 12 / 12** | 12 / 12 / 12 | 잠긴 뒤는 세지 않음 | — |
| 유지 | 0 / 0 / 0 | 53 / 120 / 174 | 3861 / 5048 / 6357 | 13.8 / 7.5 / 4.8 |
| 유지 + `conceal` | 0 / 0 / 0 | 53 / 120 / 174 | 2801 / 2997 / 3851 | 13.8 / 7.5 / 4.8 |
| 유지 + `skipStall` | 0 / 0 / 0 | 71 / 126 / 165 | 4635 / 5176 / 6013 | 16.4 / 3.6 / 3.0 |
| 유지 + `adaptive` | 0 / 0 / 0 | 38 / 45 / 99 | 2053 / 1792 / 3217 | 41.6 / 40.4 / 23.0 |
| 유지 + `conceal` + `adaptive` | 0 / 0 / 0 | 38 / 45 / 99 | 1425 / 888 / 2158 | 41.6 / 40.4 / 23.0 |
| 유지 + `conceal` + `skipStall` | 0 / 0 / 0 | 71 / 126 / 165 | 3413 / 2975 / 3389 | 16.4 / 3.6 / 3.0 |
| 유지 + `conceal` + `skipStall` + `adaptive` | 0 / 0 / 0 | 66 / 87 / 83 | 2722 / 2035 / 2021 | 19.6 / 17.0 / 17.3 |
| 모두(`sinc`, 스테레오 포함) | 0 / 0 / 0 | 66 / 87 / 83 | 2819 / 2181 / 2035 | 19.6 / 17.0 / 17.3 |
| 모두, 유지만 끔 | **12 / 12 / 12** | 12 / 12 / 12 | — | — |

다시 재는 방법: `B=128 mdev candidate-parts`(시험 묶음에는 없음). 지연은 장애가 끝나고 약 2–4초 뒤의 값이고, 남은 여유는 그 뒤 몇 분에 걸쳐 줄어든다(`docs/ADAPTIVE_BL013.md` 7절).

읽는 법:
- **유지**가 지속 무음을 없앤다. 다른 어떤 옵션도 대신하지 못한다.
- **`conceal`**은 끊긴 횟수와 지연을 바꾸지 않고 무음만 26–50 % 줄인다.
- **`adaptive`**는 끊김을 줄이는 대신 지연을 늘린다. 이 시험처럼 내 장치가 최대 60 ms씩 여러 번 멈추면 `skipStall` 없이는 멈춘 시간이 지연으로 남아 40 ms까지 는다. **`adaptive`를 켤 때는 `skipStall`도 함께 켜는 것이 맞다**(256·128에서 지연 약 42 → 20 ms, 40 → 17 ms). 대가로 끊김은 256·128에서 는다(38 → 66, 45 → 87).
- `skipStall`만 유지에 더하면 256에서는 이득이 없었다(끊김 53 → 71, 지연 13.8 → 16.4 ms). 장치가 자주 멈추지 않는 PC에서는 차이가 없다. 실제 드라이버의 정지 빈도를 모르므로 이 항목의 근거가 가장 약하다.

## 3. 옵션별 제안

분류: **고정**(기본 경로로 굳히고 스위치 제거) / **정책**(정책 모드가 정함) / **설정**(사용자나 앱이 고름) / **진단**(시험·비교용, 제품 API에서 숨김)

| 옵션 | 지금 기본값 | 제안 | 분류 | 기본값을 바꾸기 전에 필요한 것 |
|---|---|---|---|---|
| `block`, `lead`, `aooBufferMs` | 256 / 2 / 10 ms | 유지. 128 / 3 / 5 ms는 후보 | 설정(하나의 "지연" 항목으로 묶음) | BL-101, BL-201 |
| `autoLead` | 켜짐(APR-010) | 유지 | 고정 | BL-201·202 뒤 스위치 제거(승인) |
| `supplyHoldMs` | 0 | **500** | 고정 | BL-203, 승인(계약 S7의 예외) |
| `supplyHoldRefill` | 10 | 유지 | 고정 | — |
| `recovery.conceal` | 꺼짐 | **켬** | 고정 | 악기 청취(BL-025), 승인(APR-006 조건 ⑩) |
| `concealFrames`, `rampFrames` | 480, 64 | 유지 | 고정 | — |
| `adaptive.on` | 꺼짐 | **켬, Balanced** | 정책(Low Latency·Balanced·Stability) | BL-203, 승인 |
| `slackPerPeer`, `trimStart` | 꺼짐 | 제거 후보. `adaptive`가 앞의 것을 포함하고, 뒤의 것은 시작 때 256에서 5.3 ms를 줄이지만 여유도 그만큼 준다 | — | `adaptive`의 기본 켬이 확정된 뒤, 승인 |
| `skipStall` + `deviceStallMs` | 꺼짐, 0 | **켬, 5000** | 고정(한 가지 "장치 정지" 정책) | BL-201, APR-009를 대체하는 새 요청 |
| `leadSlack`, `txLateBlocks`, `steadyRefill`, `aooResendLimit=-2` | 켜짐 | 유지 | 고정 | BL-201·203 뒤 스위치 제거(승인) |
| 점유 보정 모드 | 5 | 유지. 모드 1–4 제거 후보 | 고정 | BL-038의 나쁜 조건을 실측한 뒤, 승인. 그전에는 `occ=3`이 비교와 되돌리기에 필요하다 |
| `sincResampler` | 꺼짐 | **켬** | 고정 | 청취, 승인(BL-104). 지연 0.15 ms |
| `limiter` | 꺼짐 | **켬** 후보. 천장을 넘지 않으면 아무것도 바꾸지 않고 지연도 없다(`docs/LOUDNESS_BL049.md`) | 고정 | 악기 청취, 승인(BL-104) |
| `repeatAfter` | 0 | 유지. 손실이 있는 회선의 후보(1). 보내는 양이 두 배라 회선에 따라 다르다(`docs/REPEAT_BL050.md`) | 설정 또는 정책 | BL-203에서 실제 손실과 대역폭 확인, 승인 |
| `repeatAuto` | 꺼짐 | 유지. 실측에서 손실이 확인되면 `repeatAfter` 대신 이것이 후보(`docs/REPEAT_BL050.md` 8절) | 정책 | BL-203에서 실제 손실과 대역폭 확인, 승인 |
| `net.priority` | 꺼짐 | 유지. 무선 회선의 후보(`docs/PRIORITY_BL052.md`) | 고정 또는 설정 | BL-203에서 켠 것과 끈 것의 비교, 승인 |
| `sendChannels` | 1 | 유지(모노) | 설정(보내는 사람이 고름) | BL-104 |
| `resetOnResume`, `resetOnArrival`, `resyncBlocks`, `starveBlocks`, `staleArrivals` | 기본값 | 유지 | 고정 | — |
| `occupancy`의 세부 값, `clockHorizonSec`, `trim*Sec`, `leadSlackMarginUs`, `rxPhase` | 기본값 | 유지 | 진단 | — |
| `nominalTags`, `fixedPpm`, `sinkDllHz`, `previousDefaults()`, `setRxFault`, `StreamLog` | 꺼짐 | 유지 | 진단 | — |
| `txQuantum`, `wake` | 0, sleep | 유지 | 진단(가변 콜백 BL-108, 이벤트 기상 BL-102) | 실제 DAW |

시험과 도구가 쓰는 스위치는 승인 뒤에도 바로 지우지 않는다. 먼저 제품 API에서 숨기고, 실측이 끝난 뒤 지운다.

### 켜는 순서(제안)
1. `supplyHoldMs` + `conceal`: 효과가 가장 크고, 문제가 없는 회선에서는 아무것도 바꾸지 않는다.
2. `skipStall` + `deviceStallMs`: 실제 드라이버의 정지 양상을 본 뒤.
3. `adaptive`(Balanced): 실제 회선의 지각 분포를 본 뒤. 2와 함께 켠다.
4. `sincResampler`: 청취 뒤. 앞의 것과 무관하게 정할 수 있다.

## 4. 앱에서 쓸 상태와 제어

이미 있는 것(`P2Engine`):

| 앱이 알아야 할 것 | API |
|---|---|
| 출력이 열렸는가, 왜 잠겼는가 | `session().outputOpen()`, `lastOutputEnd()`(`no_ready_sources`, `deadline`, `stopped`, `fault`) |
| 참가자마다 들리는가 | `peerStream()`(`playing`, `gap`, `starved`, `resync`), `peerState()` |
| 끊김 기록 | `takeOutage()`(원인, 길이, 자동 재개 여부) |
| 권장 버퍼 | `advisedBlocks()`, `bufferBlocks()` |
| 제어 | `submitRecover`, `emergencyStop`, `submitMix`, `setAdaptivePolicy`, `setSendChannels`(다시 열 때 적용), `addRemote`/`removePeer` |

추가한 것(2026-12-27, run-20261227-0157, 추가만 하는 변경):
- **한 번에 읽는 상태 요약 `summary()`.** 출력 상태, 잠긴 이유, 사용자가 할 일, 송신 상태, 참가자별 상태와 받은 쪽에서 기다리는 소리의 길이. 사용 순서와 뜻은 `docs/INTEGRATION.md`에 있다.
- **"장치가 응답하지 않음"(`notResponding`).** 결함과 다른 상태다. `skipStall`만 켰을 때 드라이버가 멈춘 동안에도 출력이 열린 것으로 보이던 빈틈(`docs/LIFECYCLE_BL022.md` 10.3절)을 요약에서 메운다. `session().outputOpen()`의 뜻은 바꾸지 않았다.
- 확인: `summary-*`(결정적). 요약이 `wait`라고 한 때의 Recover는 거부되고 `recover`라고 한 때는 적용된다. 안내대로 하면 출력이 열리고 상대가 들린다. 요약을 읽어도 출력 표본이 같다. 네트워크 지연이 없는 가상 시험에서 `waitingMs`의 평균은 잰 지연과 1 ms 안에서 같다.
- 두 컴퓨터용 도구가 요약이 바뀔 때마다 `PAIR ... app output=... action=...`을 남긴다. 실제 장치에서 안내가 맞는지 이 줄로 확인한다.

남은 것: 실제 드라이버에서 0.25초와 1초가 알맞은지(BL-201). 앱과의 연결은 이 저장소 밖의 일이다.

## 5. 사용자가 확인할 것

`docs/PAIR_TEST_GUIDE_KO.md`의 방법으로 두 컴퓨터에서 같은 회선, 같은 장치로 두 번 잰다. 다른 옵션은 바꾸지 않는다.

| 회차 | 두 컴퓨터에 더하는 옵션 |
|---|---|
| 지금 기본값 | `block=128` |
| 후보 | `block=128 hold_ms=500 conceal=1 adapt=1 skip=1 stall_ms=5000` |

로그에서 끊김 횟수와 길이, 잠긴 횟수, 전체 지연, 장치 정지 횟수를 비교한다. 이 결과가 있어야 3절의 기본값 변경을 승인 요청으로 올릴 수 있다. 지금은 새 승인 요청을 만들지 않는다.

## 6. 최종 단계의 다섯 분류(2026-12-28, D-105)

사용자가 정한 다섯 분류에 맞춘 **제안**이다. 기본값 변경과 옵션 제거는 승인 전에 하지 않는다. "모두 켜기"가 목표가 아니다.

| 분류 | 옵션 |
|---|---|
| **① 항상 켬** | 이미 켜짐: 점유 보정 모드 5, `leadSlack`, `txLateBlocks`, `steadyRefill`, `autoLead`, `aooResendLimit=-2`(적응형 재전송). 후보(승인 필요): `supplyHoldMs=500`(자동 복구), `conceal`(손실 보완), `sincResampler`, `limiter` |
| **② 사용자 정책** | `adaptive`(저지연·균형·안정), 블록과 버퍼(지연 하나로 묶음), `sendChannels`(모노·스테레오) |
| **③ 특정 환경에서만** | `repeatAuto`(왕복이 길고 손실이 있는 회선), `net.priority`(무선, 붐비는 공유기), `skipStall` + `deviceStallMs`(드라이버가 멈추는 PC. `adaptive`를 켜면 함께. 실제 장치 정지를 잰 뒤 ①로 옮길지 결정, APR-009) |
| **④ 진단·연구 전용** | `nominalTags`, `fixedPpm`, `sinkDllHz`, `previousDefaults()`, `setRxFault`, `StreamLog`, `txQuantum`, `wake`, 세부 제어 값 |
| **⑤ 측정 뒤 제거 가능** | `slackPerPeer`(`adaptive`에 포함), `trimStart`, 점유 보정 모드 1–4(모드 3은 BL-038 실측까지 필요), 항상 보내는 `repeatAfter`(`repeatAuto`가 실측에서 낫다면) |

| 후보 | 실제 이득(가상) | CPU | 네트워크 | 지연 | 상호작용과 위험 |
|---|---|---|---|---|---|
| `supplyHoldMs` | 2명의 지속 무음 12/12 → 0/12 | 거의 없음 | 없음 | 0. 단, 끊긴 뒤 남은 만큼 | APR-011의 수정이 함께 켜진다. 계약 S7의 예외라 승인 필요 |
| `conceal` | 무음 26–50 % 감소 | 끊길 때마다 참가자당 약 24–33 µs, 상한 있음(BL-033) | 없음 | 0 | 유지가 켜져야 2명에서 끝까지 동작 |
| `adaptive` | 끊김 감소 | 거의 없음 | 없음 | 회선이 나쁠 때 늘었다가 줄어듦 | `skipStall` 없이는 내 장치 정지가 지연으로 남음 |
| `skipStall` + `deviceStallMs` | 멈춘 뒤 옛 소리와 잠김 없음 | 없음 | 없음 | 줄어듦 | 멈춤이 잦으면 끊김이 는다. 근거가 가장 약함 |
| `sincResampler` | 고음 보존, 접힘 잡음 감소 | 참가자당 블록 시간의 약 0.06 % | 없음 | 0.15 ms | 청취 전 |
| `limiter` | 합의 찌그러짐 −21 → 약 −32 dB | 거의 없음 | 없음 | 0 | 청취 전. 천장을 넘지 않으면 아무 일도 하지 않음 |
| `repeatAuto` | 128, 1 % 손실: 잃은 블록 114 → 9 | 조금 | 켜진 동안 최대 2배 | 0 | 시도마다 짧은 끊김 5–9번. 6명 스테레오의 올림은 최대 약 14 Mbit/s(`docs/SIX_PLAYERS.md` 3.3절) |
| `net.priority` | **재지 않음** | 없음 | 없음 | 0 | 공유기가 무시할 수 있음 |

6명 예비 확인에서 후보 구성(① 전체 + `adaptive` + `skipStall`, 스테레오)은 전원 장애에서 잠김 0이었다(`docs/SIX_PLAYERS.md`). 남은 일: 6명에서의 CPU를 조건을 맞춰 비교하고, `limiter`와 `repeatAuto`를 함께 켠 후보를 확인한다.
