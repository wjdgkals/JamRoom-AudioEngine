# ACCEPTANCE.md — 안전 계약, 안정 기준선, 검증 기준

모든 변경은 이 문서의 기준으로 판정한다. 이 문서의 1절과 2절을 완화하는 변경은 사용자 승인 대상이다(`AUTONOMY.md` 5절). 단계별 세부 판정은 `docs/TESTING.md`, `docs/ACCEPTANCE_455F1.md`에 있다.

## 1. 전역 안전 계약 (변경·완화 금지)

| # | 계약 | 확인 |
|---|---|---|
| S1 | 출력은 열 때마다, 결함·Stop 뒤마다 **잠긴 상태로 시작**한다. 명시적 Recover만 출력을 연다 | `session_*`, `engine_multi_*`(정지·Recover), `bridge_*` |
| S2 | **자동 출력 재개 금지.** 결함, 비상 정지, 마감 초과(`deliverable`/코어 `missedDeadline`)는 스스로 풀리지 않는다 | `session_handoff`, `session_final_gate` |
| S3 | 모든 출력 샘플은 **천장 0.5** 이하다. 플러그인은 원격 PCM을 다시 0.5로 제한한다 | `virtual_*` 안전, 실시간 판정의 천장 초과 0 |
| S4 | Stop 뒤 출력은 무음이다. 오래된 PCM을 재생하지 않는다(언더런 블록은 0) | `nonzero_after_stop=0`, `bridge_*` |
| S5 | 실시간 스레드(장치 콜백, DAW `process()`)에서 할당·잠금·블로킹 대기·파일/콘솔 I/O·소켓 금지. 유일한 예외는 연구 옵션 이벤트 기상의 블로킹하지 않는 신호 1회다(기본 꺼짐, `docs/VST3_BRIDGE_IO.md` 3절) | 코드 리뷰, `core_*` 무할당, `bridge_realtime_*`(폴링·하이브리드는 DAW 신호 0) |
| S6 | 자기 PCM은 자기 출력에 섞지 않는다. 출력은 송신으로 재유입되지 않는다 | `bridge_*`, `engine_multi_*` |
| S7 | 참가자별 스트림 복구(4.5.5e)는 열린 출력 안에서 해당 슬롯만 다룬다. 유일한 송신자의 공백은 전역 잠금이다 | `engine_recovery_*`, `engine_recovery_allout` |
| S8 | 다른 프로세스(공유 메모리)·네트워크의 값은 신뢰하지 않는다. 범위 검사, 비유한 표본은 0 | `bridge_*` |
| S9 | 로그·진단에 이름, 식별자, 개인 경로, 토큰을 남기지 않는다 | 리뷰 |

## 2. 안정 기준선 (보존 대상)

| 항목 | 기준 | 근거 |
|---|---|---|
| 제품 기본값 | 장치 256 / 네트워크 256 / 리드 2 / AOO 10 ms, PCM16 모노, 48 kHz | `docs/ASIO_FIRST_455I.md` 4절 |
| 256 실시간 | Linux·Windows CI 4명 600 s 통과 기록 유지. 2인 30 s direct·bridge 통과 | `BENCHMARKS.md` |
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

## 4. 실시간 판정 규칙

- **PASS:** 양방향 식별 100 %, 브릿지 언더런 0, 결함 0, 출력 잠금(`output_locks`) 0, 천장 초과 0, Stop 뒤 무음, 측정 상태 `ok`.
- 식별률만으로 PCM 무결성을 판단하지 않는다. AOO 손실·gap, 슬롯 상태(`silenced_after_recover`, `not_ready_after`), 지연 성장(`growth`)을 함께 본다.
- 측정 불가는 0 ms가 아니다.
- **모든 실행을 기록한다.** 실패한 실행을 빼거나 재실행으로 덮지 않는다. 같은 커밋·입력의 재실행은 원인 분리용 1회만 허용하고, 두 결과를 함께 적는다.
- 공유 클라우드 실행기 결과는 실제 PC(MMCSS, ASIO 하드웨어 콜백) 결과가 아니다. 실행 환경(로컬 컨테이너, Linux CI, Windows CI)을 표에 적는다.
- 작은 블록 실시간 시험은 가상 장치 스핀 `vdev_spin_us=300` 이하로 실행한다(CPU 포화 방지).

## 5. 완료(Definition of Done)

항목 하나가 끝났다고 하려면:
1. 완료 기준을 측정으로 충족했다(미충족이면 미완료로 기록).
2. 3절의 필수 검증을 수행했고, CI 실행 ID와 결과를 `STATUS.md`에 남겼다.
3. 기준선(2절) 회귀가 없다.
4. 관련 문서(`docs/`, `BENCHMARKS.md`, `DECISIONS.md`)를 갱신했다.
5. 남은 위험과 미검증 항목을 적었다.
