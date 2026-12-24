# STATUS.md — 현재 상태와 체크포인트

예약 실행 사이의 상태 저장소다. 절차는 `AUTONOMY.md`에 있다. 시각은 모두 UTC다.

- 실행 잠금: `.autonomy/lock`(`tools/autonomy/autonomy.sh`로만 바꾼다).
- 일시정지: `.autonomy/control`의 `mode`(`active` 또는 `paused`).

## 현재 상태

| 항목 | 값 |
|---|---|
| 활성 브랜치 | `research/autonomous-audio` |
| 출발 커밋 | `76248c2`(`research/stage455j1-bridge`, 4.5.5j.1 승인) |
| 검증된 기준선 | `71552d0`(run-20261224-1447에서 승격, APR-003 기본값): 결정적 162(Windows 161)·실시간 7, 새니타이저 2종, pluginval, 256 direct·bridge 120 s, 4명 256 600 s가 Linux·Windows에서 통과. 128 120 s는 Windows direct·bridge와 Linux direct 통과, **Linux 128 브릿지는 불합격(BL-002 미해결)**. 개발 기준선이며 최종 제품 설정도, 128·64 장시간 안정 기준선도 아니다. 이전: `80d471f` |
| 후보 커밋 | `4e2f292`(BL-027 `steadyRefill`, 옵션 기본 꺼짐, 기본 경로 불변). CI 51652112596·51652115935 진행 중. 끝나기 전에는 승격하지 않는다. 이전 후보 `c09afd7`의 CI는 끝났고(기본 경로 회귀 없음) 이 후보로 대체. 다중 참가자 묶음(multi)은 두 후보 모두 돌리지 않았다 |
| 마지막 완료 단계 | 4.5.5j.1 Bridge Stabilization(2026-12-24 승인) |
| 개발 전략 | Development Strategy V3(2026-12-24, `DECISIONS.md` D-029): 목표 구조 `docs/AUDIO_ENGINE_TARGET_ARCHITECTURE.md`, Phase A–H(`ROADMAP.md` 3절) |
| 진행 단계 | Phase A 추가 결함 BL-027: 원인 확정, 옵션 구현(CI 대기). Linux 128·64 브릿지 언더런은 **미해결**(BL-002/Phase F). **Phase B**: B1, B3, B3b 완료 |
| 현재 작업 | BL-027 CI 확인 |
| 다음 작업 | CI 결과 반영 → BL-027 기본 켬 요청(APR-004) 작성 → BL-012 B2 |
| 제품 기본값 | 256/256/리드 2/AOO 10 ms, 브릿지 body 축·poll 기상(변경 없음). 개발 브랜치 기본 동작(D-032, 최종 제품 설정 아님): `leadSlack` 켬, 점유 보정 모드 3, `txLateBlocks`=리드. `supplyHoldMs` 0 |
| 미해결 문제 | 시작 약 2초의 가짜 언더런(BL-027: 128에서 2초 전에 Recover하면 무음이 될 수 있음을 가상 시험으로 확인, 해결 옵션은 기본 꺼짐), 여유를 넘는 공급 공백 한 번이 Recover까지의 무음이 되는 문제(`supplyHoldMs`는 기본 꺼짐), 128·64 브릿지 언더런(BL-002), 반복 장치 정지 뒤 모드 3의 느린 지연 회복(BL-011), 128 장시간 지연 성장(BL-004), 실제 ASIO·DAW·인터넷 미검증(BL-201–203) |

## 현재 작업

```
id: BL-027 (Phase A 추가)
level: 3 (독립 리뷰 1명 완료: 시험 유효성 1건, 지연·여유 문구 2건 반영. 수정본의 재리뷰는 하지 않음)
goal: 재생 중 가짜 언더런과 그로 인한 출력 잠김을 없앤다(옵션 steadyRefill)
done: 결정적 재현, 원인 확정, 구현, refill-* 시험 3개, 문서(docs/START_TRIM.md 6절)
done_when: CI 2개에서 기본 경로 회귀 없음(128 bridge 실패는 BL-002일 수 있음)
candidate_commit: 4e2f292
next_command: gh api repos/wjdgkals/JamRoom-AudioEngine/actions/runs/51652112596 (Linux), 51652115935 (Windows). 벤치 stream 줄의 refills와 silence_gap(t_ms 약 2020)을 refill=0/1로 비교한다
ci_so_far: Windows msvc 성공. Linux build-test **실패**: 결정적 175/175, 실시간 6/7(bridge_realtime_128: 언더런 44, 모의 DAW 지각 43/1873회, 본체 깨어남 최대 8.2 ms, wrong_pcm 0). 엔진을 쓰지 않는 시험이고 브릿지 코드는 바뀌지 않았다. 시험 스레드 자체가 늦어 측정 무효 조건이며 실행기 정지로 추정한다. 다음 Linux CI에서 다시 실패하면 BL-002로 조사한다
open_questions: trimStart와 함께 켤 때 무작위 지각에서 22초 시점에 나빴던 원인(keepSurplus 30초 규칙으로 추정). 기본 켬을 단독으로 요청할지 trimStart와 묶을지
```

## 진행 중 CI

| 워크플로 | 실행 ID | 커밋 | 입력 | 목적 | 시작 |
|---|---|---|---|---|---|
| Linux | 51652112596 | `e5cc205`(엔진 `4e2f292`) | bridge, sanitizers, bench `120\|256 128\|direct direct:refill=1 bridge bridge:refill=1` | 기본 경로 회귀, 옵션 비교 | 2026-12-24 |
| Windows | 51652115935 | 같음 | bridge, 같은 bench | 같음 | 같음 |

## CI 이력 (최근 것을 위에 추가)

| 날짜 | 워크플로 | 실행 ID | 커밋 | 입력 | 결과 |
|---|---|---|---|---|---|
| 2026-12-24 | Windows | 51644446844 | `7dc33fe`(엔진 `c09afd7`) | bridge, 120 s 256·128 `trim=0/1` | **전체 성공**(171, JUCE 3, 실시간 7). 벤치 8개 모두 P |
| 2026-12-24 | Linux | 51644443475 | 같음 | 같음 + sanitizers | build-test(172, 실시간 7), 새니타이저 2종 성공. 벤치 7 P, 128 bridge(`trim=1`) **F**(언더런 2, 본체 깨어남 최대 3.67 ms, BL-002) |
| 2026-12-24 | Windows | 51635369130 | `a1e55c9` | bridge, 120 s 256·128 `trim=0/1` | **전체 성공**. 벤치 8개 모두 P |
| 2026-12-24 | Linux | 51635365505 | `a1e55c9` | 같음 + sanitizers | build-test, 새니타이저 2종 성공. 벤치 8개 중 7 P, 128 bridge(옵션 끔) **F**(언더런 1, BL-002 미해결) |
| 2026-12-24 | Windows | 51618678867 | `23931aa` | defaults_ab(같은 실행기, 번갈아 각 10회) | **회귀 아님**(사전 기준). 새 기본값 실패 0/20, 이전 기본값 1/20(`churn` 99.37 %), 출력 잠금은 양쪽 0. 51609953428의 `loss5_conceal_n4` 잠금은 재현되지 않아 원인은 **미확정** |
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
| run-20261224-1857 | `4d01b3e` → `4e2f292` + 문서 | 정상 획득·해제 | BL-027 | 이전 CI 2개 반영. 시작 2초 가짜 언더런의 원인 확정과 결정적 재현(128에서 출력 잠김 확인), `steadyRefill` 옵션(기본 꺼짐), 시험 3개, 독립 리뷰 1명(시험 유효성·문구 지적 반영). Linux build-test에서 `bridge_realtime_128` 1건 실패(실행기 정지로 추정), 나머지 CI 진행 중 |
| run-20261224-1757 | `2ec7462` → `c09afd7` + 문서 | 정상 획득·해제 | BL-012 B3b | 이전 CI 2개 반영, 공백 뒤 여분 재발 해결, 128 공백 뒤 반복 끊김 발견(옵션에서 해결, 기본 경로는 남음), 리뷰 지적(반복 지각) 수정, 시험 6개 추가, BL-027 등록. CI 2개 진행 중 |
| run-20261224-1657 | `a76d8cb` → `a1e55c9` + 문서 | 정상 획득·해제 | BL-012 B3 | 시작 여분 원인 확인, `trimStart` 옵션(기본 꺼짐), 시험 4개, 독립 리뷰 1명(재현된 결함 1건 수정). 256 한 방향 −5.3 ms(가상). 공백 뒤 재발은 B3b로 남김. CI 2개 진행 중 |
| run-20261224-1447(대화형) | `1dd5e15` → `71552d0` + 도구·문서 | 정상 획득·해제 | APR-003, BL-012 B1 | 조건부 승인 기록과 기본값 전환, 되돌리기 경로, 모드 3 배출량 측정 결함 수정(전환에서 찾은 회귀), 시험 2개 추가, 독립 리뷰 1명, 양 OS 검증과 이전 기본값 대조, 기준선 승격, 지연 분해표 |
| run-20261224-1407 | `82d4082` → `623e91d` + 문서 | 정상 획득·해제 | Phase A 마무리(BL-020, BL-019, BL-026, BL-021) | 통계 읽기 경합 수정(TSan 5 → 0), `txlate-variable` 추가(결정적 160/160), CI 2개 반영, 벤치가 언더런을 PASS로 표시하던 문제 수정, 128 브릿지 언더런을 BL-002로 이관, APR-003 근거 정리. 엔진 변경 없음 |
| run-20261224-1344 | `1a5f105` → `80d471f` + 문서 | 정상 획득·해제 | BL-026 | 회귀 근거 없음(기준선도 같은 부하에서 6/24 잠김, 현재 0/24). 잠금 이유 로그, `early-recover` 시험, 벤치 유실 방지. 엔진 변경 없음. CI 2개 진행 중 |
| run-20261224-1335(대화형) | `3bf3f3d` → `caf6253` | 정상 획득·해제 | 전략 V3 반영 | 목표 구조 문서, Phase A–H 로드맵, 백로그 재분류(BL-022–026 추가), 통합 회귀 상황표, 실사용 평가(B) 분리, 핵심 개발 절차. 엔진 코드 변경 없음. CI는 새로 시작하지 않음(진행 중 검증 보호) |
| run-20261224-1313(대화형) | `0585e67` → `eea40bc` + 문서 | 정상 획득·해제 | BL-021, MSVC 수정 | APR-002 승인 기록과 구현(기본 꺼짐), 결정적 시험 10개 추가, 비교 CI 반영(옵션 128: Windows P/P, Linux P/F), 최종 CI 진행 중 |
| run-20261224-1257 | `cb061cb` → `dd8ba15` + 문서 | 정상 획득·해제 | BL-001, BL-019 | CI 비교 반영: 옵션으로 지속 무음 0. 남은 1–4 ms 무음의 원인(늦은 송신 블록 0 전송)에 `txLateBlocks` 옵션(기본 꺼짐)과 결정적 시험 2개 추가. CI 확인 진행 중 |
| run-20261224-1158 | `84c5062` → `cc73bdf` + 문서 | 정상 획득·해제 | BL-001, BL-003 | 지속 무음 원인 확정(점유 보정 과다 배출 → 언더런 → 유일 송신자 전역 잠금). AOO 수신 블록 폐기 결함 수정, 연구 옵션 2개(기본 꺼짐), 결정적 시험 9개 추가. CI 비교 진행 중. APR-002·003 등록 |
| setup-20261224 | `76248c2` → 자율 체계 커밋 | 대화형 세션 | 자율 체계 구축 | 관리 문서 8종, 잠금 도구, 일시정지 스위치. 엔진 변경 없음 |
