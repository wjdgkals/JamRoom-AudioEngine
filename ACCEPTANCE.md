# ACCEPTANCE.md — 안전 계약, 안정 기준선, 검증 기준

모든 변경은 이 문서의 기준으로 판정한다. 이 문서의 1절(안전 계약)과 4절(판정 규칙)을 완화하는 변경, 2절 기준선의 기본값을 바꾸는 변경은 사용자 승인 대상이다(`AUTONOMY.md` 5절).

주의: 기준 커밋 `76248c2`는 연구 단계의 완료 지점이다. 64·128 저지연 장시간 안정성이 해결된 제품 기준선이 아니다. 단계별 세부 판정은 `docs/TESTING.md`, `docs/ACCEPTANCE_455F1.md`에 있다.

## 1. 전역 안전 계약 (변경·완화 금지)

| # | 계약 | 확인 |
|---|---|---|
| S1 | 출력은 열 때마다, 결함·Stop 뒤마다 **잠긴 상태로 시작**한다. 명시적 Recover만 출력을 연다 | `session_*`, `engine_multi_*`(정지·Recover), `bridge_*` |
| S2 | **전역 출력 자동 재개 금지.** 결함, 비상 정지, 마감 초과(`deliverable`/코어 `missedDeadline`)는 스스로 풀리지 않는다. 참가자별 복구(S7)의 개선은 이 계약 안에서 한다 | `session_handoff`, `session_final_gate` |
| S3 | 모든 출력 샘플은 **천장 0.5** 이하다. 플러그인은 원격 PCM을 다시 0.5로 제한한다 | `virtual_*` 안전, 실시간 판정의 천장 초과 0 |
| S4 | Stop 뒤 출력은 무음이다. 오래된 PCM을 재생하지 않는다(언더런 블록은 0) | `nonzero_after_stop=0`, `bridge_*` |
| S5 | 실시간 스레드(장치 콜백, DAW `process()`)에서 할당·잠금·블로킹 대기·파일/콘솔 I/O·소켓 금지. 유일한 예외는 연구 옵션 이벤트 기상의 블로킹하지 않는 신호 1회다(기본 꺼짐, `docs/VST3_BRIDGE_IO.md` 3절) | 코드 리뷰, `core_*` 무할당, `bridge_realtime_*`(폴링·하이브리드는 DAW 신호 0) |
| S6 | 자기 PCM은 자기 출력에 섞지 않는다. 출력은 송신으로 재유입되지 않는다 | `bridge_*`, `engine_multi_*` |
| S7 | 참가자별 스트림 복구(4.5.5e)는 열린 출력 안에서 해당 슬롯만 다룬다. 유일한 송신자의 공백은 전역 잠금이다. **승인된 예외(APR-002, 2026-12-24, 기본 꺼짐 옵션 `supplyHoldMs`):** 이미 열린 출력의 일시적 공급 부족은 최대 500 ms 예산 안에서 0을 내며 기다리고, 넘으면 잠근다(`docs/SUPPLY_HOLD.md`). **승인된 예외(APR-006, 2026-12-25, 기본 꺼짐):** `conceal`과 `supplyHoldMs`를 둘 다 켰을 때만, 그 기다림의 처음 최대 10 ms는 0 대신 직전 원본에서 만든 감쇠하는 보완 소리를 낸다. 시간은 500 ms 예산에 포함하고, 모든 잠금은 보완 소리를 즉시 끊는다(`docs/CONCEAL_BL014.md` 6절) | `engine_recovery_*`, `engine_recovery_allout` |
| S8 | 다른 프로세스(공유 메모리)·네트워크의 값은 신뢰하지 않는다. 범위 검사, 비유한 표본은 0 | `bridge_*` |
| S9 | 로그·진단에 이름, 식별자, 개인 경로, 토큰을 남기지 않는다 | 리뷰 |

## 2. 안정 기준선 (보존 대상)

| 항목 | 기준 | 근거 |
|---|---|---|
| 제품 기본값 | 장치 256 / 네트워크 256 / 리드 2 / AOO 10 ms, PCM16 모노, 48 kHz | `docs/ASIO_FIRST_455I.md` 4절 |
| 256 실시간 | Linux·Windows CI 4명 600 s 통과 기록 유지. 2인 30 s·120 s direct·bridge 통과 | `BENCHMARKS.md` |
| 128·64 2인 120 s | **현재 미달**(BL-001). 목표: direct·bridge 모두 Linux·Windows CI 통과. 달성 전에는 회귀 기준이 아니라 개선 목표다 | `BENCHMARKS.md` 2.3절 |
| 결정적 회귀 | `ctest -LE realtime` 전부 통과. 현재 139개(`JAE_BRIDGE_PLUGIN=OFF`, 도구 켬, 로컬 Linux). **시험 개수 감소 금지**(삭제는 대체 시험과 함께, 근거 기록) | 4.5.5j.1 |
| 브릿지 | `bridge_*` 결정적 18개, 실시간 64/128/256 + event/hybrid 128, pluginval 엄격도 10 SUCCESS, `tools/bridge_ci.sh` 11단계 통과 | 4.5.5j.1 CI `76248c2` |
| 새니타이저 | ASan/UBSan, TSan에서 결정적 회귀와 `bridge_realtime_128*` 통과. UBSan은 출력에서 `runtime error`를 확인 | 4.5.5j.1 |
| Windows | MSVC x64 빌드·결정적 시험·JUCE 어댑터 시험 통과, mingw 교차 빌드(브릿지) 통과 | CI `51574085712` |
| 브릿지 지연 | 왕복 = DAW 최대 블록 1개(64: 1.333 ms, 128: 2.667 ms, 256: 5.333 ms). 늘리면 비용을 기록하고 승인 | `docs/VST3_BRIDGE_IO.md` 5절 |
| ASIO Direct | ASIO 활성 빌드(`asio.yml`) 통과 유지. 실제 드라이버는 미검증 상태 그대로 표기 | 4.5.5i |

## 3. 변경 유형별 필수 검증

| 변경 유형 | 로컬 | CI |
|---|---|---|
| 문서만 | 링크·사실 확인 | 없음 |
| 시험 도구·CI 입력 | 해당 도구 실행 1회, 결정적 회귀 | 해당 워크플로 1회 |
| 계측 추가(동작 불변) | 결정적 회귀, 해당 새니타이저 | Linux + Windows 1회 |
| 엔진·장치·브릿지 동작 변경(버그 수정, 연구 옵션) | 결정적 회귀 + 재현 시험(수정 전 실패, 수정 후 통과) + ASan/UBSan + TSan + 관련 실시간 | Linux + Windows(`bridge=true` 등 관련 입력), 256 기준선 포함 벤치 |
| 플러그인 | 위 + pluginval 엄격도 10(Linux, 가상 디스플레이) | `bridge=true`(Windows pluginval 포함) |
| 기본값·안전 계약·핵심 엔진 | **승인 필요** | — |

추가 원칙:
- 결함을 고칠 때는 결정적 재현 시험을 먼저 만든다. 실시간에서만 재현되면 계측으로 원인을 확인한 근거를 남긴다.
- 연구 옵션은 기본 꺼짐으로 추가하고, 꺼진 경로가 기존과 같음을 시험으로 보인다.
- 경고는 코드에서 고친다(MSVC, mingw, GCC). 경고 설정을 끄지 않는다.
- **실패했던 결정적 재현 시험은 삭제하지 않고** 장기 회귀로 보존한다(예: `guard-dose`, `pair-gap`, `pair-stall`, `pair-hold`, `slack-*`, `txlate-*`, `hold-*`).
- 제어 기능(클록 보정, 점유율 보정, 버퍼 목표 변경, `leadSlack`, 무음 유지, 손실 보완)에 닿는 변경은 함께 켠 조합에서도 시험한다(`docs/AUDIO_ENGINE_TARGET_ARCHITECTURE.md` 3.1, 4절).

### 3.1 통합 회귀 상황(BL-024)

매 실행마다 전부 돌리지 않는다. 변경 범위와 위험에 맞는 상황을 고르고, **Phase 완료 때는 그 Phase에 관련된 상황 전체**를 수행한다.

| 상황 | 관련 Phase | 현재 시험(있으면) |
|---|---|---|
| 정상 네트워크 | 전체 | `engine_vdev`, `engine_multi_*`, 실시간 벤치 |
| 송신 작업자 순간 지연 | A, B | `txlate-stall`, `txlate-limit` |
| 수신 작업자 순간 지연 | A, B | `slack-hold`, `slack-stall`, `slack-limit`, `slack-other`, `slot-wait`, `recover-*`(own worker) |
| 패킷 손실 | D | `engine_recovery_*`(5 % 손실), `resend-loss-*`, `resend-three`, `resend-zeros`, 보완 `conceal-loss-*`, `conceal-sizes-*`, `conceal-mix-*`, `conceal-pair` |
| 재전송이 닿지 않는 손실, 요청 없는 사본 | D | `repeat-loss-*`, `repeat-same-*`, `repeat-stop`, `repeat-stall`, `repeat-back-*`, `repeat-answers`, `repeat-options-*`, `repeat-parts`, `repeat-parts-swapped`(`docs/REPEAT_BL050.md`) |
| 사본의 자동 켬·끔(손실, 모자란 회선, 여러 명) | D | `repeat-auto-*`, `engine_repeat_rule_*`(`docs/REPEAT_BL050.md` 8절) |
| 재전송 요청량, 모자란 대역폭 | D | `resend-load-*`, `resend-follows`, `resend-spell`, `resend-again` |
| 패킷 순서 변경 | C, D | `resend-order`, `resend-needless`, `mixed-wireless-*` |
| 네트워크 지터 | B, C, D | p2lat WAN 조건(4.5.5i), `recover-irregular-*`, `margin-hold-*`, `margin-advice-*` |
| 자기 장치 콜백 정지 | A, F | `device-held-*`, `life-short-*`(짧은 멈춤 뒤 이어지기, 옵션 `skipStall`) |
| 장치 클록 편차 | C, E | `engine_clock_clock-*` |
| 샘플레이트·블록 크기가 다른 상대 | C, E | `rate-far-*`, `rate-blocks`, `rate-ticks`, `rate-fold`, `pair-*` |
| 두 컴퓨터의 시계 차이 | C | `headroom-*`, `engine_clock_clock-host`, 큰 콜백·44.1 kHz와 함께 `drift-callbacks-*`, 나아진 회선에 지연이 남지 않는지 `drift-calms` |
| 적응형 버퍼 크기 변경 | C | `adapt-late-*`, `adapt-once-*`, `adapt-ramp`, `adapt-again`, `adapt-same`, `adapt-three` |
| 클록 보정과 버퍼 변경 동시 | C | `adapt-mixed`(100 ppm), `adapt-once-*`(점유 보정으로 줄이기) |
| 빼는 중에 상대가 끊김, 겨우 넘긴 멈춤 | A, C | `goal-gap-*`, `goal-lent*` |
| 상대 장치의 멈춤 뒤 내 작업자의 지연 | A, C | `never-*` |
| 점유 보정 과다 배출 | A, C | `guard-dose`, `goal-256/128/64`, `goal-rhythm` |
| 장치를 연 직후(1 s) Recover | A | `early-recover`, 두 장치 동시 시작은 `refill-start` |
| 짧은 통신 장애 | A, D | `pair-gap`, `pair-stall`, `hold-return`, `fill-return-*`, `fill-variable`, `fill-rate`, `recover-256/128/64`, `engine_recovery_*` |
| 장시간 통신 장애 | A, D | `hold-timeout`, `fill-long`, `fill-budget`, `engine_recovery_*`(3 s) |
| 복구 중 추가 장애 | A, D | `hold-repeat`, `fill-repeat`, `fill-flap`, `fill-fault`, `recover-irregular-*`, `conceal-resync-*` |
| 정지·소유권 철회·상실 뒤의 송신(장치를 다시 연 뒤 포함), 정지와 Recover가 겹침 | A, F, H | `engine_multi_send-*`(`send-orders`, `send-orders-at-once`: 소유자 호출 15가지의 모든 세 단계 순서 뒤의 송신 요청. 작업 스레드, 동시 호출, `removePeer`는 들어 있지 않음), `engine_multi_open-busy`, `consumer_build`(앱이 내부로 우회할 수 없음), `bridge_safety_stop`, `pair_keys`(BL-057–059) |
| 복구 중 사용자 Stop | A, D | `hold-stop`, `fill-stop`, `fill-revoke`, `engine_recovery_*`(재동기 중 정지) |
| 참가자 입장·퇴장, 스트림 교체 | 전체 | `engine_multi_*`, `hold-leave`, `fill-leave`, `fill-restart`, `fill-takeover` |
| 다른 참가자 장애가 정상 참가자에 미치는 영향 | A, D | `engine_recovery_*`, `slack-other`, `slot-wait`, `slot-limit`, `mixed-other-*` |
| 가변 DAW 콜백 | F | `bridge_*`(가변 블록), `engine_clock_clock-variable*` |
| 모노·스테레오 혼합, 형식 변경 | E | `stereo-mixed-*`, `stereo-change`, `stereo-same-*`(장애 여러 개), `stereo-loss-*`, `stereo-daw-*`, `stereo-stop`, 한 패킷에 들어가지 않는 블록 `stereo-parts-*` |
| 버퍼 변경 중 장애, 복구 중 버퍼 변경 | C, D | `adapt-trouble`, `adapt-stop`, `adapt-long`, `adapt-lost` |
| 들어오는 중의 회선 멈춤 | C, D | `first-late-*`, `adapt-first` |
| 상대가 스트림을 다시 시작(짧은 간격으로 여러 번, 늦은 옛 데이터) | C, D | `stream-again-*`, 형식 유실 `again-lost-*`, `again-calm`, `engine_remote_formats`, 통계 `account-blocks` |
| 수신 대기열이 넘침(몰려온 데이터, 장치 정지와 함께) | C, D | `overrun-*`, `engine_remote_overrun`·`stale`·`bursts` |
| 내 장치의 큰 콜백(리드보다 긴 것) | F | `callback-long-*`, `engine_pair_large`, `autolead-*`, `body_log_refused` |
| 큰 콜백과 흔들리는 회선, 시계 차이가 함께 | C, F | `uneven-callbacks-*` |
| 상대의 큰 장치 콜백 | D, F | `resync-bursts-*`, `resync-twice`, `recover-callbacks` |
| 위 장애 여러 개가 동시에, 양방향으로 | A, C, D | `mixed-wireless-*`, `mixed-lossy-*`, `mixed-busy-*`, `mixed-everything-*`(`docs/MIXED_BL024.md`) |
| 제품 후보 옵션을 모두 켠 조합(장애 동시, 내 장치 정지, 정상 회선) | A, C, D, H | `candidate-256/128/64`(`docs/OPTIONS_BL023.md`), 4명 `band-256/128/64`(`docs/BAND_BL046.md`) |
| 앱에 알리는 상태와 할 일(정지, 회선 두절, 드라이버 멈춤, 결함, 소유자 멈춤) | A, H | `summary-*`(`docs/INTEGRATION.md`) |
| 여러 명의 합이 출력 천장을 넘음 | F, H | `core_loud`, `loud-256/128/64`(`docs/LOUDNESS_BL049.md`) |
| 연주 중 내 입력 크기 변경·음소거·송신 시작, 입력이 최대 크기에 닿음 | B, H | `input_*`, `input-256/128/64`(`docs/INPUT_BL053.md`) |
| 여섯 명: 전원 장애, 한 명만 장애, 장치가 모두 다름, 퇴장·재입장, 함께 쓰는 올림, 20분 | 전체 | `six-*`, `six-mixed-*`, `six-leave-*`, `repeat-auto-six-*`, `loud-six-*`, 옵션을 모두 더한 `six-full-*`·`six-full-line-*`, `session-six-*`(long)(`docs/SIX_PLAYERS.md`) |
| 장시간 지연 누적 | C | `engine_clock_hour`(long), 드물게 흔들리는 20분 합주 `session-*`(long), 120 s·600 s 벤치 |
| DAW의 버퍼·레이트 변경(플러그인, 본체, 엔진), 44.1 kHz 프로젝트 | F | `life-daw-*`, `daw-rate-same-*`, `daw-rate-other-*`, `body_log_rates`, `bridge_restart_epoch`, `bridge_restart_race`, `bridge_displaced` |
| 장치를 다시 열기(크기·레이트 변경, 반복), 드라이버 멈춤 | A, F | `life-size-*`, `life-adapt`, `life-closed-*`, `life-often-*`, `life-hang-*`, `engine_pair_reopen`, `engine_pair_silent`, `engine_pair_stall` |

### 3.3 6인 검증(2026-12-28, D-105)

**기존 기준은 바꾸지 않는다.** 1절과 4절의 판정을 6명에도 그대로 쓴다. 방법과 결과는 `docs/SIX_PLAYERS.md`에 있다.

| 블록 | 6명에서의 위치 | 다음 단계로 가는 조건인가 |
|---|---|---|
| 256 | 안정성 **필수** | 그렇다 |
| 128 | 저지연 목표 | 결과와 남은 문제를 적는다. 통과하지 못하면 미달로 남긴다 |
| 64 | 연구, 선택 | 아니다. 실패는 F로 기록하고 해결된 것으로 적지 않는다 |

6명에서 확인하는 것: 정상 회선, 서로 다른 장치 버퍼와 샘플레이트, 모노·스테레오 혼합, 참가자별 시계 차이, 일부의 손실·지연, 장치 정지와 재연결, 퇴장과 재입장, 여러 명의 동시 손실 보완, 합의 클리핑, 장시간 지연 누적, CPU·메모리, 올림·내림 대역폭.

- **번짐 금지:** 한 참가자의 장애가 정상 참가자끼리의 소리를 끊거나 지연을 바꾸면 F다.
- 사본 보내기(`repeatAfter`, `repeatAuto`)는 6명의 올림 대역폭과 다른 참가자에게 주는 영향을 함께 잰다.
- 가상 시간의 장시간 시험과 실제 시간 시험을 따로 적는다. 조합마다 1–3회로 제한한다.
- 실행기 한 대가 여섯 명을 처리한 결과로 실제 PC의 6명 안정성을 판단하지 않는다. 그 실패도 기록에서 지우지 않는다.

### 3.2 짧은 끊김과 지속 무음의 구분

둘을 같은 문제로 세지 않는다. 아래는 **기록과 원인 분류의 구분**이고, 4절의 PASS 조건은 그대로다.

| 구분 | 정의 | 판정 |
|---|---|---|
| 짧은 끊김 | 사용자 조작 없이 원격 소리가 돌아온 공백 | 횟수, 길이, 원인을 기록한다. 4절을 어기면 그대로 F다. `supplyHoldMs`로 돌아온 실행도 PASS가 아니다 |
| 지속 무음 | 명시적 Recover 전까지 소리가 돌아오지 않음 | F. 종료 이유를 함께 적는다 |
| ↳ 공급 부족(`no_ready_sources`) | 원격 데이터 공백에서 시작 | 복구 구조(BL-010)의 대상 |
| ↳ 안전 잠금(`deadline`, `stopped`, `fault`, 권한 상실) | 계약 S1·S2에 따른 잠금 | 자동 해제 금지. 원인(스케줄링, 장치)을 따로 다룬다 |

- 복구 기능의 합격은 결정적 장애 주입으로 먼저 판단한다. 실시간 벤치는 그 뒤 확인용이다.
- 복구나 보완이 엔진 결함(쓸 수 있는 PCM 폐기, 가짜 언더런)을 가리면 불합격이다. 원본 손실은 보완 전 값으로 센다.

## 4. 실시간 판정 규칙

- **PASS:** 양방향 식별 100 %, 브릿지 언더런 0, 결함 0, 출력 잠금(`output_locks`) 0, 천장 초과 0, Stop 뒤 무음, 측정 상태 `ok`.
- **끊김 0회와 손실 0회는 다르다(APR-005 조건 4).** 잃은 블록을 0으로 채운 구간은 원본 재생이 아니다. 도구의 `loss` 줄(`zeroed_ms`, `original_ms`)과 `original` 판정을 함께 본다(`docs/RESEND_BL029.md` 6.4절).
- 식별률만으로 PCM 무결성을 판단하지 않는다. AOO 손실·gap, 슬롯 상태(`silenced_after_recover`, `not_ready_after`), 지연 성장(`growth`)을 함께 본다.
- 측정 불가는 0 ms가 아니다.
- **모든 실행을 기록한다.** 실패한 실행을 빼거나 재실행으로 덮지 않는다. 같은 가설의 재시험은 최대 2회이고, 모든 결과를 함께 적는다.
- 짧은 시험(결정적, 20–30 s)으로 후보를 고르고, 유망한 후보만 120 s 이상 장시간 시험한다.
- 공유 클라우드 실행기 결과는 실제 PC(MMCSS, ASIO 하드웨어 콜백) 결과가 아니다. 실행 환경(로컬 컨테이너, Linux CI, Windows CI)을 표에 적는다.
- 작은 블록 실시간 시험은 가상 장치 스핀 `vdev_spin_us=300` 이하로 실행한다(CPU 포화 방지).

## 4a. 엄격한 기술 검증(A)과 실사용 합주 품질 평가(B)

**A. 엄격한 기술 검증**은 이 문서의 1–4절 그대로다. 엔진 결함에 의한 PCM 폐기 방지, 지속 무음 방지, 안전 계약, 회귀 기준, 측정 가능한 지연과 데이터 무결성을 본다. 기준에 미달한 시험을 PASS로 바꾸지 않는다.

**B. 실사용 합주 품질 평가**는 A와 따로 기록하는 평가다(BL-025). 모든 네트워크에서 끊김 0회는 물리적으로 보장할 수 없기 때문에 둔다.

| 지표 | 비고 |
|---|---|
| 원본 PCM 손실 비율 | 보완 전 값. 보완 뒤에도 숨기지 않는다 |
| 끊김 빈도, 지속 시간, 최장 끊김 | `silence` 줄 확장 |
| PLC 보완 비율 | Phase D 뒤 |
| 청감상 클릭·잡음 | 신호 지표 + 사용자 청취 |
| 지속 무음 발생 여부 | 있으면 A 기준 실패 |
| 자동 복구 시간 | 무음 유지·재동기 |
| 지연 평균과 상위 백분위, 장시간 성장 | 측정 종류 표시 |
| CPU | 엔진과 시험 장치 비용 구분 |

도구의 `quality`·`quality_output` 줄이 이 표를 낸다(`docs/QUALITY_BL025.md`). 판정에는 쓰지 않는다.

- 매우 드문 1–4 ms 손실은 원인과 청감 영향을 함께 판단한다. 엔진의 고칠 수 있는 결함이면 고친다. 불가피한 외부 장애면 적응형 버퍼와 PLC로 체감 품질을 높인다.
- 모든 가상 실행기에서 미세 손실이 한 번도 없을 때까지 같은 연구를 반복하지 않는다(`AUTONOMY.md` 1.4).
- 제품의 최종 수치 기준은 실제 청취·합주 결과를 근거로 제안하고 사용자 승인으로 확정한다. B 평가는 A 기준을 대체하지 않는다.

## 5. 완료(Definition of Done)

항목 하나가 끝났다고 하려면:
1. 완료 기준을 측정으로 충족했다(미충족이면 미완료로 기록).
2. 3절의 필수 검증을 수행했고, CI 실행 ID와 결과를 `STATUS.md`에 남겼다.
3. 기준선(2절) 회귀가 없다.
4. 관련 문서(`docs/`, `BENCHMARKS.md`, `DECISIONS.md`)를 갱신했다.
5. 남은 위험과 미검증 항목을 적었다.
6. 필수 검증(CI 포함)이 끝나지 않은 후보 커밋은 기준선으로 승격하지 않는다.
7. 미달 항목을 다른 Phase로 이관했다면 이관 사유와 받는 항목을 `BACKLOG.md`에 적었다(이관은 완료가 아니다).
