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
| 후보 커밋 | `5188f9c`(APR-004 기본 켬 `a0d3a2a` + 원인 표시·시험). CI 51695012338·51695015488 진행 중. Windows 4명 600 s 실패가 설명될 때까지 승격하지 않는다 |
| 마지막 완료 단계 | 4.5.5j.1 Bridge Stabilization(2026-12-24 승인) |
| 개발 전략 | Development Strategy V3(2026-12-24, `DECISIONS.md` D-029): 목표 구조 `docs/AUDIO_ENGINE_TARGET_ARCHITECTURE.md`, Phase A–H(`ROADMAP.md` 3절) |
| 진행 단계 | Phase A 추가 결함 BL-027: 기본 켬(APR-004 조건부), CI 확인 중. **Phase B 구현 완료**(B1–B3, 마지막 후보는 D-039로 기각). 다음은 **Phase C1**. 128·64 브릿지 언더런은 미해결(BL-002/Phase F) |
| 현재 작업 | APR-004 검증 마무리(Windows 4명 600 s 실패 확인) |
| 다음 작업 | BL-013 C1(재생 마감까지 남은 시간의 참가자별 계측과 권장 여유 계산, 동작 불변) → C2 적응형 버퍼 |
| 제품 기본값 | 256/256/리드 2/AOO 10 ms, 브릿지 body 축·poll 기상(변경 없음). 개발 브랜치 기본 동작(D-032·D-037, 최종 제품 설정 아님): `leadSlack` 켬, 점유 보정 모드 3, `txLateBlocks`=리드, `steadyRefill` 켬. `supplyHoldMs` 0, `trimStart`·`slackPerPeer` 꺼짐 |
| 미해결 문제 | **실제 데이터 부족 한 번이 Recover까지의 무음이 되는 문제**(2명 128에서 불규칙 지각 최대 16 ms면 8/8 잠김. BL-013, BL-010), Windows 4명 600 s 실패 1건(원인 미확정), 128·64 브릿지 언더런(BL-002), 반복 장치 정지 뒤 모드 3의 느린 지연 회복(BL-011), 128 장시간 지연 변화(BL-004), 실제 ASIO·DAW·인터넷 미검증(BL-201–203) |

## 현재 작업

```
id: APR-004 (BL-027 기본 켬)
level: 3 (구현 뒤 독립 리뷰 1명)
goal: steadyRefill을 개발 브랜치 기본값으로 켜고, 가짜 언더런과 실제 데이터 부족을 구분해 검증한다
done_when: 결정적 회귀, 2~4명 비교, 지연·여유 측정, 독립 리뷰, 양 OS CI(256·128 direct·bridge, multi, 새니타이저, refill A/B)
done: 기본 켬(a0d3a2a), 원인 표시와 리뷰 반영(75f733d), 결정적 185/185, 문서
candidate_commit: 5188f9c
next_command: gh api repos/wjdgkals/JamRoom-AudioEngine/actions/runs/51695012338 (Linux), 51695015488 (Windows). Windows multi의 n4_very_long과 silence 줄의 end_reason을 먼저 본다
open_questions: Windows 4명 600 s 실패(51684470337)가 실행기 정지인지. 근거: 잠긴 두 명은 not_ready 0·missing 0(데이터는 있었음), 가상 장치 콜백이 최대 20.5·18.7 ms 늦음, 가짜 끊김 0, 같은 실행의 다른 두 명은 정상. 잠금 이유는 로그에 없어 미확정. 다시 실패하고 end_reason이 deadline이 아니면 refill=0과 비교하고, 원인이 이 전환이면 되돌린다
```

## 진행 중 CI

| 워크플로 | 실행 ID | 커밋 | 입력 | 목적 | 시작 |
|---|---|---|---|---|---|
| Linux | 51695012338 | `5188f9c` | sanitizers, bridge, bench `30\|256\|direct bridge` | 리뷰 반영본(원인 표시) 회귀, TSan 시간 초과 확인 | 2026-12-25 00:36 |
| Windows | 51695015488 | 같음 | bridge, multi, 같은 bench | 같음. 4명 600 s 실패의 재시험(1/2회), 이번에는 잠금 이유가 로그에 남는다 | 같음 |

## CI 이력 (최근 것을 위에 추가)

| 날짜 | 워크플로 | 실행 ID | 커밋 | 입력 | 결과 |
|---|---|---|---|---|---|
| 2026-12-24 | Linux | 51684467976 | `a0d3a2a` | bridge, multi, sanitizers, refill_ab, 120 s 256·128 direct·bridge | build-test(184, 실시간 7), 벤치 4개 P, **multi 전부 성공**(2~6명, 4명 600 s, 장애·교체 12/12), ASan/UBSan 성공. TSan **F**: 새 시험 `refill-mix-4`가 900 s 제한 초과(경합 보고 0, 시험을 나눔). refill A/B(128, 각 5회): 끔 실패 1/20·가짜 끊김 7, 켬 실패 0/20·가짜 끊김 0 |
| 2026-12-24 | Windows | 51684470337 | 같음 | bridge, multi, defaults_ab(refill), 같은 bench | msvc(183, JUCE 3, 실시간 7), 벤치 4개 P. refill A/B: 끔·켬 모두 실패 0/20, 가짜 끊김 5 → 0. multi **F**: 2·3명과 4명 20·120 s는 전부 P. **4명 600 s F**(두 명의 출력이 1분대에 잠김, 이전 두 후보는 통과), `churn_n4_r2` F(`deadline`), 6명 3/3·장애 2건·진단 5/8 F |
| 2026-12-24 | Linux | 51675861569 | `ca5d719` | bridge, 120 s 256 poll, 128 poll·event | build-test 성공. 벤치 256 poll P, 128 poll P, 128 event **F**(언더런 2: 본체 기상 5.3 ms와 그에 따른 밀림, 5.3 ms 무음, 출력 유지. BL-002) |
| 2026-12-24 | Windows | 51675864682 | 같음 | 같음 | msvc 성공. 벤치 256 poll P, 128 poll P, 128 event **F**(언더런 0. 상대 송신 13.5 ms 정지로 데이터 부족 → `no_ready_sources` 잠금, 28.1 s 무음. 브릿지·BL-027과 무관, BL-010·BL-013) |
| 2026-12-24 | Linux | 51667583851 | `7ced0e8`(엔진 `603ea79`) | bridge, multi, sanitizers, 120 s 256·128 | build-test(179, 실시간 7), bridge(벤치 4개 모두 P, 128 bridge 언더런 0), ASan/UBSan, TSan 성공. multi **F**: `gap100_n6` 1건(p3→p0이 19.3 s에 끊김, BL-027과 같은 모양, 미확정). 2–4명은 600 s 포함 전부 P |
| 2026-12-24 | Windows | 51667580290 | 같음 | bridge, multi, 같은 bench | msvc 성공. 벤치 256 P/P, 128 direct P, 128 bridge **F**(언더런 9, 본체 깨어남 최대 1.81 ms, 모의 DAW 지각 12회). multi **F**: 6명만 4건(20 s 1/3, `churn_n6`, 진단 2/8). 2–4명은 600 s 포함 전부 P |
| 2026-12-24 | Windows | 51652115935 | `e5cc205`(엔진 `4e2f292`) | bridge, 120 s 256·128 `refill=0/1` | **전체 성공**. 벤치 8개 모두 P |
| 2026-12-24 | Linux | 51652112596 | 같음 | 같음 + sanitizers | build-test **F**(결정적 175, 실시간 6/7: `bridge_realtime_128`). 벤치: 256 direct·bridge, 128 direct는 P. 128 bridge는 `refill=0` **F**(언더런 2, 본체 깨어남 최대 3.55 ms), `refill=1` **F**(언더런 4, 3.29 ms). 옵션과 무관한 BL-002. ASan/UBSan, TSan 성공 |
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
| APR-004 | **조건부 승인됨**(2026-12-24, 조건은 `DECISIONS.md` 2절) | `steadyRefill`을 개발 브랜치 기본 동작으로 | `docs/START_TRIM.md` 6.5절, D-037 | 되돌리기: `steadyRefill=false`, 도구 `refill=0`, `legacy=1` | 최종 제품 기본값 확정과 다른 옵션의 기본 켬은 승인되지 않음 |

## 실행 이력 (최근 것을 위에 추가)

| 실행 ID | 시작 → 끝 커밋 | 잠금 | 항목 | 결과 요약 |
|---|---|---|---|---|
| run-20261224-2253(대화형) | `75be01c` → `5188f9c` + 문서 | 정상 획득·해제 | APR-004, BL-012 B3 | 승인 기록과 기본 켬, 끊김 원인 구분(데이터 부족·가짜·손실), 시험 추가, 독립 리뷰 1명(표시 오류 등 반영), CI 실패 2건 분류, AOO 프레임 지정 후보 기각. refill A/B 양 OS에서 가짜 끊김 12 → 0. Windows 4명 600 s 실패 1건 미확정, CI 2개 진행 중 |
| run-20261224-2157 | `d5a500a` → `ca5d719` + 문서 | 정상 획득·해제 | BL-002 분류 계측 | 이전 CI 2개 반영(2–4명 전부 통과, 6명과 Windows 128 브릿지 실패). 언더런 원인 분류와 시험 1개 추가, 결정적 180/180, 실시간 7/7, 새니타이저 보고 0. 로컬 128에서 원인 2종이 섞여 있음을 확인. CI 2개 진행 중 |
| run-20261224-1957 | `d30a4a5` → `603ea79` + 문서 | 정상 획득·해제 | BL-012 B2(BL-027 마감) | BL-027 CI 반영과 APR-004 요청. 한 명을 기다리며 모두의 여유를 줄이는 문제를 재현하고 `slackPerPeer` 옵션(기본 꺼짐)으로 해결, 시험 4개, 독립 리뷰 1명(시험·진단 지적 4건 반영). 결정적 179/179, 실시간 7/7. Windows 128 브릿지 실패(BL-002). CI의 multi·새니타이저 진행 중 |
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
