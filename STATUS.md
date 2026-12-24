# STATUS.md — 현재 상태와 체크포인트

예약 실행 사이의 상태 저장소다. 절차는 `AUTONOMY.md`에 있다. 시각은 모두 UTC다.

- 실행 잠금: `.autonomy/lock`(`tools/autonomy/autonomy.sh`로만 바꾼다).
- 일시정지: `.autonomy/control`의 `mode`(`active` 또는 `paused`).

## 현재 상태

| 항목 | 값 |
|---|---|
| 활성 브랜치 | `research/autonomous-audio` |
| 출발 커밋 | `76248c2`(`research/stage455j1-bridge`, 4.5.5j.1 승인) |
| 검증된 기준선 | `80d471f`(run-20261224-1407에서 승격): Linux·Windows CI 결정적·실시간 회귀, pluginval, 2 프로세스 단계, 256 기본값 벤치(Linux 120 s, Windows 30 s) 통과. 새니타이저는 엔진 코드가 같은 `eea40bc`에서 통과. **128·64 장시간 안정 제품 기준선이 아니다.** 이전 기준선은 `76248c2` |
| 후보 커밋 | `71552d0`(APR-003 기본값 전환 + 모드 3 배출량 측정 수정. **검증 CI 진행 중, 기준선 아님**). 이전 후보 `623e91d`는 CI 51603944256·51603947478 전체 성공 |
| 마지막 완료 단계 | 4.5.5j.1 Bridge Stabilization(2026-12-24 승인) |
| 개발 전략 | Development Strategy V3(2026-12-24, `DECISIONS.md` D-029): 목표 구조 `docs/AUDIO_ENGINE_TARGET_ARCHITECTURE.md`, Phase A–H(`ROADMAP.md` 3절) |
| 진행 단계 | Phase A 자율 작업 끝(Linux 128·64 브릿지 언더런은 **미해결**, BL-002/Phase F). APR-003 기본값 검증 중. **Phase B** 시작(BL-012) |
| 현재 작업 | BL-012 B1 전체 지연 분해(+ APR-003 검증 CI 확인) |
| 다음 작업 | ① CI 51609950146·51609953428 반영: 새 회귀가 있으면 원인 확인, 필요시 `previousDefaults()`로 되돌림 ② BL-012 B2·B3 |
| 제품 기본값 | 256/256/리드 2/AOO 10 ms, 브릿지 body 축·poll 기상(변경 없음). 개발 브랜치 기본 동작(D-032, 최종 제품 설정 아님): `leadSlack` 켬, 점유 보정 모드 3, `txLateBlocks`=리드. `supplyHoldMs` 0 |
| 미해결 문제 | 여유를 넘는 공급 공백 한 번이 Recover까지의 무음이 되는 문제(`supplyHoldMs`는 기본 꺼짐), 128·64 브릿지 언더런(BL-002), 반복 장치 정지 뒤 모드 3의 느린 지연 회복(BL-011), 128 장시간 지연 성장(BL-004), 실제 ASIO·DAW·인터넷 미검증(BL-201–203) |

## 현재 작업

```
id: BL-012 B1 (Phase B)
level: 2 (측정), 엔진 변경이 생기면 3
goal: 단계별 지연표(측정 종류 표시)와 재사용할 수 있는 이중 여유 확인
done_when: 64·128·256의 방향별 분해표, 시작 위상에 따른 여분 블록의 크기와 원인, 줄일 후보 1개 이상
last_commit: 71552d0(APR-003), 검증 CI 진행 중
candidate_commit: 71552d0
next_command: 1) Windows 51618678867의 ABSUM 줄로 APR-003 회귀 판정(사전 기준은 진행 중 CI 표) 2) 회귀가 없으면 71552d0 승격, 있으면 previousDefaults()로 되돌림 3) BL-012 B3 시작 여분 블록 정리 옵션
open_questions: Windows 4인 장애 묶음 잠금이 새 기본값 때문인지. B1은 끝남(docs/LATENCY_B1.md)
```

## 진행 중 CI

| 워크플로 | 실행 ID | 커밋 | 입력 | 목적 | 시작 |
|---|---|---|---|---|---|
| Windows | 51618678867 | `23931aa`(엔진은 `71552d0`과 같음) | defaults_ab | 새·이전 기본값을 같은 실행기에서 번갈아 각 10회(4인 `loss5_conceal`, `churn`). **사전 기준:** 새 기본값에서 `no_ready_sources` 잠금이 이전보다 많거나, 실패 횟수가 한 시나리오에서 4회 이상 더 많으면 회귀로 본다. 추가 반복은 하지 않는다 | 2026-12-24 |

## CI 이력 (최근 것을 위에 추가)

| 날짜 | 워크플로 | 실행 ID | 커밋 | 입력 | 결과 |
|---|---|---|---|---|---|
| 2026-12-24 | Linux | 51609950146 | `71552d0` | 새 기본값: bridge, sanitizers, multi, 120 s 256·128 | build-test(162, 실시간 7), ASan/UBSan·TSan(162), **multi 전부**(4명 600 s, 장애·교체 포함) 성공. 벤치: 256 P/P, 128 direct P, bridge **F**(언더런 2, BL-002 미해결) |
| 2026-12-24 | Windows | 51609953428 | `71552d0` | 새 기본값: bridge, multi, 120 s 256·128 | msvc(161, JUCE 3, 실시간 7), bridge 전부 성공: **256·128 direct·bridge P/P**. multi: 2·3·4명 정상 전부 P(4명 120·600 s 포함), 6명 0/3 F(이전 기본값에서도 실패), 장애 묶음 F 4건(`gap100_n6`, `churn_n6`, `churn_n4_r1`은 과거에도 실패한 종류. **`loss5_conceal_n4`는 처음 실패**, 잠금 이유 미기록) |
| 2026-12-24 | Linux·Windows | 51603944256·51603947478 | `623e91d` | bridge, bench `30\|256\|direct bridge` | 둘 다 전체 성공(이전 기본값의 마지막 기준) |
| 2026-12-24 | Windows | 51600595891 | `80d471f` | bridge, bench `30\|256\|direct bridge` | **전체 성공**. 결정적 158, JUCE 3, 실시간 7, `host_recover_after_pluginval` 통과, 256 P/P |
| 2026-12-24 | Linux | 51600592252 | `80d471f` | bridge, 120 s 256 기본값, 128 `slack=1,occ=3,txlate=3`, 128 `hold_ms=500` | build-test 성공(159, 실시간 7), 브릿지 2 프로세스 단계 모두 통과(BL-026 재발 없음). 벤치: 256 P/P. 옵션 128 direct P, bridge **F**(언더런 3, 2.7 ms 무음 3개. 도구는 PASS로 표시했으나 기준에 따라 F로 기록, `623e91d`에서 도구 수정). `hold_ms=500` F/F(예상된 판정: 공백 각 1건이 10.7 ms 무음 뒤 재개, 잠금 0) |
| 2026-12-24 | Windows | 51594992628 | `eea40bc` | bridge, 120 s 256 기본값, 128 `slack=1,occ=3,txlate=3`, 128 `hold_ms=500` | msvc·bridge_ci 전 단계 성공. 벤치: 256 P/P, 옵션 128 **P/P**(무음 0), `hold_ms=500` F/F(10.7 ms 무음 뒤 자동 재개, 잠금 0. 유지가 일어나면 FAIL이 정상) |
| 2026-12-24 | Linux | 51594989593 | `eea40bc` | 같음 + sanitizers | build-test, 새니타이저 2종 성공. bridge 실패(`host_recover_after_pluginval`, BL-026), 벤치 미실행 |
| 2026-12-24 | Windows | 51591023884 | `dd8ba15` | bridge, 120 s 256 기본값, 256·128·64 `slack=1,occ=3,txlate=2/3/4` | **msvc 실패**(시험 변수 `far`가 Windows 매크로와 충돌, `eea40bc`에서 수정). 벤치: 256 기본값 P/P, 옵션 256 P/P, 128 **P/P**, 64 direct P·bridge F(언더런 111) |
| 2026-12-24 | Linux | 51591020201 | `dd8ba15` | 같음 + sanitizers | build-test 성공. 벤치: 256 기본값 direct F(1–2블록, 송신 지각)·bridge P, 옵션 256 P/P, 128 direct P·bridge F(언더런 1), 64 direct P·bridge F(언더런 15). 새니타이저는 새 CI 시작으로 취소(새 실행이 다시 수행) |
| 2026-12-24 | Windows | 51584750224 | `f8c76fa` | bridge, 120 s 기본값 256·128 direct·bridge, `slack=1,occ=3` 128·64 | msvc 성공, 벤치 일부 실패(측정): 256 P/P, 기본값 128 F/F(지속 무음), 옵션 128 F/F(2.6 ms 무음 3개, 1개), 옵션 64 direct P |
| 2026-12-24 | Linux | 51584746934 | `f8c76fa` | 같음 + sanitizers | build-test, 새니타이저 2종 성공, 벤치 일부 실패(측정): 256 P/P, 기본값 128 direct F(지속 무음)·bridge F(2.6 ms), 옵션 128 **P/P**, 옵션 64 direct F(1–4 ms 무음 49개) |
| 2026-12-24 | Windows | 51581451043 | `5953b91` | bridge, bench `120\|256 128\|direct bridge` | msvc 성공, 벤치 실패(측정): direct 256 1블록, direct·bridge 128 무음(`no_ready_sources`) |
| 2026-12-24 | Linux | 51581447675 | `5953b91` | 같음 | build-test 성공, 벤치 실패(측정): 256 통과, direct·bridge 128 무음(`no_ready_sources`) |
| 2026-12-24 | Windows | 51574085712 | `76248c2` | bridge, bench `30\|256\|direct bridge` | 성공(msvc, bridge) |
| 2026-12-24 | Linux | 51574089197 | `76248c2` | bridge, bench `30\|256\|direct bridge` | 성공(build-test, bridge) |
| 2026-12-24 | Windows | 51569651645 | `ab43203` | bridge, bench `120\|128 64\|direct bridge bridge:wake=event` | msvc 성공, 벤치 일부 실패(측정) |
| 2026-12-24 | Linux | 51569654974 | `ab43203` | 같음 | build-test 성공, 벤치 일부 실패(측정) |
| 2026-12-24 | Windows | 51562830213 | `39f8e1f` | bridge, 30 s 전 구성 + 120 s 유망 구성 | msvc 성공, 벤치 일부 실패(측정) |
| 2026-12-24 | Linux | 51562834115 | `39f8e1f` | 같음 | build-test 성공, 벤치 일부 실패(측정) |
| 2026-12-24 | Windows | 51558124422 | `363d947` | bridge, 30 s 전 구성 | msvc 성공, 벤치 일부 실패(측정) |
| 2026-12-24 | Linux | 51558127964 | `363d947` | 같음 | build-test 성공, 벤치 일부 실패(측정) |

"벤치 일부 실패(측정)"는 빌드, 결정적 시험, pluginval, 2 프로세스 단계는 통과했고 실시간 벤치의 일부 구성이 실패했다는 뜻이다(`BENCHMARKS.md` 2.3절).

## 승인 대기열

| ID | 상태 | 요청 | 근거 | 권장 | 승인 없이 가능한 일 |
|---|---|---|---|---|---|
| APR-001 | 승인됨(2026-12-24) | 4.5.5j.1 종료 | `DECISIONS.md` 2절 | — | — |
| APR-002 | 승인됨(2026-12-24, 기본 꺼짐 옵션으로만. 조건은 `DECISIONS.md` 2절) | 유일한 송신자의 짧은 공백을 전역 잠금이 아니라 **제한된 무음**으로 다루는 옵션(안전 계약 S7 변경). 열린 출력에서만, 최대 시간(예: 500 ms) 동안 0을 내고, 그 안에 스트림이 기존 재동기와 페이드로 돌아오면 계속한다. 넘으면 지금처럼 잠근다. 마감 초과, 결함, Stop, 권한 상실은 변경 없음 | `docs/SILENCE_BL001.md` 1절. 2인에서 약 30 ms 끊김 한 번이 Recover를 누를 때까지의 무음이 된다(결정적 `pair-gap`, `pair-stall`) | 승인 권장(먼저 기본 꺼짐 옵션으로 구현). 대안: ① 현행 유지, 앱이 Recover를 안내 ② 버퍼 확대(지연 증가, 긴 끊김은 못 막음). 위험: 상대가 끊긴 동안 출력이 최대 시간만큼 열린 상태로 남는다(값은 0) | 언더런 자체를 줄이는 작업(`leadSlack` 측정, BL-019) |
| APR-003 | **조건부 승인됨**(2026-12-24, 조건은 `DECISIONS.md` 2절) | `leadSlack`, 점유 보정 모드 3, `txLateBlocks`를 개발 브랜치 기본 동작으로 | `docs/SILENCE_BL001.md` 9절, D-032 | 되돌리기: `previousDefaults()`, 도구 `legacy=1` | 128·64의 제품 기본값 전환과 최종 제품 설정 확정은 승인되지 않음 |

## 실행 이력 (최근 것을 위에 추가)

| 실행 ID | 시작 → 끝 커밋 | 잠금 | 항목 | 결과 요약 |
|---|---|---|---|---|
| run-20261224-1407 | `82d4082` → `623e91d` + 문서 | 정상 획득·해제 | Phase A 마무리(BL-020, BL-019, BL-026, BL-021) | 통계 읽기 경합 수정(TSan 5 → 0), `txlate-variable` 추가(결정적 160/160), CI 2개 반영, 벤치가 언더런을 PASS로 표시하던 문제 수정, 128 브릿지 언더런을 BL-002로 이관, APR-003 근거 정리. 엔진 변경 없음 |
| run-20261224-1344 | `1a5f105` → `80d471f` + 문서 | 정상 획득·해제 | BL-026 | 회귀 근거 없음(기준선도 같은 부하에서 6/24 잠김, 현재 0/24). 잠금 이유 로그, `early-recover` 시험, 벤치 유실 방지. 엔진 변경 없음. CI 2개 진행 중 |
| run-20261224-1335(대화형) | `3bf3f3d` → `caf6253` | 정상 획득·해제 | 전략 V3 반영 | 목표 구조 문서, Phase A–H 로드맵, 백로그 재분류(BL-022–026 추가), 통합 회귀 상황표, 실사용 평가(B) 분리, 핵심 개발 절차. 엔진 코드 변경 없음. CI는 새로 시작하지 않음(진행 중 검증 보호) |
| run-20261224-1313(대화형) | `0585e67` → `eea40bc` + 문서 | 정상 획득·해제 | BL-021, MSVC 수정 | APR-002 승인 기록과 구현(기본 꺼짐), 결정적 시험 10개 추가, 비교 CI 반영(옵션 128: Windows P/P, Linux P/F), 최종 CI 진행 중 |
| run-20261224-1257 | `cb061cb` → `dd8ba15` + 문서 | 정상 획득·해제 | BL-001, BL-019 | CI 비교 반영: 옵션으로 지속 무음 0. 남은 1–4 ms 무음의 원인(늦은 송신 블록 0 전송)에 `txLateBlocks` 옵션(기본 꺼짐)과 결정적 시험 2개 추가. CI 확인 진행 중 |
| run-20261224-1158 | `84c5062` → `cc73bdf` + 문서 | 정상 획득·해제 | BL-001, BL-003 | 지속 무음 원인 확정(점유 보정 과다 배출 → 언더런 → 유일 송신자 전역 잠금). AOO 수신 블록 폐기 결함 수정, 연구 옵션 2개(기본 꺼짐), 결정적 시험 9개 추가. CI 비교 진행 중. APR-002·003 등록 |
| setup-20261224 | `76248c2` → 자율 체계 커밋 | 대화형 세션 | 자율 체계 구축 | 관리 문서 8종, 잠금 도구, 일시정지 스위치. 엔진 변경 없음 |
