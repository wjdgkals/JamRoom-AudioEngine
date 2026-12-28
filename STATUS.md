# STATUS.md — 현재 상태와 체크포인트

예약 실행 사이의 상태 저장소다. 절차는 `AUTONOMY.md`에 있다. 시각은 모두 UTC다.

- 실행 잠금: `.autonomy/lock`(`tools/autonomy/autonomy.sh`로만 바꾼다).
- 일시정지: `.autonomy/control`의 `mode`(`active` 또는 `paused`).

## 현재 상태

| 항목 | 값 |
|---|---|
| 활성 브랜치 | `research/autonomous-audio` |
| 출발 커밋 | `76248c2`(`research/stage455j1-bridge`, 4.5.5j.1 승인) |
| 검증된 기준선 | `b640865`(run-20261226-0857에서 승격. BL-015 스테레오, BL-032, BL-016, 모두 기본값은 전과 같음): Linux 51918635055 전체 성공(결정적·실시간, 새니타이저 2종 각 3묶음, multi, 벤치 30 s 8/8). Windows 51908517847 전체 성공(4명 600 s, 6명 3/3, 벤치 8/8). **예외:** 120 s 벤치는 `8bc3099`에서만 돌렸고, 앞선 커밋의 BL-002·BL-028 실패는 미해결 그대로다. 개발 기준선이며 최종 제품 설정도, 128·64 장시간 안정 기준선도 아니다. 이전: `1b20a70`, `3ec9297`, `8bc3099`, `4cb0ec4`, `71552d0`, `80d471f` |
| 후보 커밋 | `1c31ca6`(BL-051)은 CI 확인 중(bridge는 두 플랫폼 모두 128 벤치 1건 F, BL-002). `1a21fb4`(BL-049): Linux 52214769978, Windows 52214815343 전체 성공. `7126e30`(BL-050): Windows 52226904456 전체 성공, Linux 52226906789는 256 브릿지 벤치 1건 F(BL-002, 미해결)이고 나머지 성공. 앞 후보 `891f9d0`(BL-048): Linux 52199332742, Windows 52199335399 전체 성공. 앞 후보 `fb7c4e5`(BL-047): Linux 52170949809, Windows 52168704220 전체 성공. 앞 후보 `73680d0`(BL-046, BL-045): Linux 52158492447, Windows 52158494829 전체 성공. 앞 후보 `a66e9a7`(BL-044, 측정만 바뀜): Linux 52134812018, Windows 52134814858 전체 성공. 앞 후보 `94a6f28`(BL-043): Windows 전체 성공(52120981632 bridge, 52127211574 msvc), Linux 52120979198은 build-test만 60분 제한으로 취소(558/620까지 통과, 실패 0). 그 앞 `b15db62`(APR-010): Linux 52102542316, Windows 52102539931 전체 성공. **기준선으로 올리지 않는다:** 모드 3보다 나쁜 조건이 남아 있다(BL-038) |
| 마지막 완료 단계 | 4.5.5j.1 Bridge Stabilization(2026-12-24 승인) |
| 개발 전략 | Development Strategy V3(D-029) + **2026-12-25 우선순위 조정(D-040, D-041)**: Phase C·D 연계, 예방과 복구의 분리, BL-010 앞당김. 목표 구조 `docs/AUDIO_ENGINE_TARGET_ARCHITECTURE.md` 3.2–3.3절, 순서 `ROADMAP.md` 3절 |
| 진행 단계 | **Phase C·D 연계 개발 중.** Phase A의 BL-028은 분류 완료. Phase B 구현 완료. 완료: BL-010 R1, BL-013 C1, BL-029(APR-005로 기본 적용). 128·64 브릿지 언더런은 미해결이고 최적화는 실제 장치 측정 뒤로 보류(BL-002) |
| 현재 작업 | BL-052 소리 패킷의 우선순위 표시(옵션). BL-051은 CI 2개의 나머지를 기다림 |
| 다음 작업 | CI 반영(BL-051 완료 처리) → `BACKLOG.md`에서 선정. 남은 자율 항목은 대부분 실제 장치·회선(BL-201–203)이나 승인을 기다린다. 기준선 승격은 BL-038의 미해결 조건을 적은 채 할 수 있는지 사용자 판단을 받는다. 다른 기본값 변경은 두 컴퓨터 비교(`docs/OPTIONS_BL023.md` 5절) 뒤 |
| 제품 기본값 | 256/256/리드 2/AOO 10 ms, 브릿지 body 축·poll 기상(변경 없음). 개발 브랜치 기본 동작(D-032·D-037·D-046, 최종 제품 설정 아님): `leadSlack` 켬, 점유 보정 **모드 5**(APR-008, D-074. 되돌리기 `occ=3`), `txLateBlocks`=리드, `steadyRefill` 켬, `aooResendLimit=-2`, **`autoLead` 켬**(APR-010, D-093. 되돌리기 `autolead=0`). `supplyHoldMs` 0, `trimStart`·`slackPerPeer` 꺼짐 |
| 미해결 문제 | 두 컴퓨터의 시계 차이로 인한 끊김(BL-004)은 기본값에서 해결(가상, 실제 두 컴퓨터 확인 전), **실제 데이터 부족 한 번이 Recover까지의 무음이 되는 문제**(2명 128에서 불규칙 지각 최대 16 ms면 8/8 잠김. BL-013, BL-010), 공유 실행기에서 콜백이 마감을 넘기면 잠김(BL-028, 분류 완료·회귀 근거 없음, 선점 원인은 실제 장치에서 확인), 128·64 브릿지 언더런(BL-002, 보류·미해결), 128 장시간 지연 변화(BL-004), 실제 ASIO·DAW·인터넷 미검증(BL-201–203) |

## 현재 작업

```
id: BL-052 소리 패킷에 우선순위 표시(Level 3, 옵션, 기본 꺼짐)
problem: 분류 = 네트워크 지터. 같은 공유기의 다른 트래픽(업로드, 영상) 뒤에 소리 패킷이 줄을 선다. 지금은 아무 표시도 하지 않는다
done_when: Linux에서 받은 패킷의 표시를 확인하는 결정적 시험, 꺼졌을 때 표시 없음, Windows에서 기능이 없거나 거부해도 소리에 영향 없음, 소유자와 작업자를 멈추지 않음, 독립 리뷰 1명, CI 2개
checkpoint: 구현 중
next_command: BL-051의 CI(Windows 52243382116, Linux 52243384988) 최종 결과 반영. 그 CI가 끝나기 전에는 새 CI를 시작하지 않는다(취소된다)
baseline: b640865 유지
open: 실제 무선 회선에서의 효과는 사용자 장비로만 알 수 있다(BL-203). APR-009, APR-011, BL-038의 미해결 ②③④는 그대로
```

## 진행 중 CI

| 워크플로 | 실행 ID | 커밋 | 입력 | 목적 | 시작 |
|---|---|---|---|---|---|
| Windows | 52243382116 | `507889e`(코드 `1c31ca6`) | bridge | BL-051 | 2026-12-28 |
| Linux | 52243384988 | 같음 | sanitizers(5분할), bridge | BL-051 | 2026-12-28 |

## CI 이력 (최근 것을 위에 추가)

| 날짜 | 워크플로 | 실행 ID | 커밋 | 입력 | 결과 |
|---|---|---|---|---|---|
| 2026-12-28 | Windows, Linux | 52243382116, 52243384988(일부) | `507889e`(코드 `1c31ca6`) | bridge, Linux는 sanitizers(5분할)도 | bridge **F, F**: 둘 다 128 브릿지 벤치 1건. Windows 언더런 4(`wake` 2, 본체 기상 최대 3.4 ms, `daw_interval` 2, 짧은 무음 3개 8 ms). Linux 언더런 1(`daw_interval`, 무음 2.7 ms). 나머지 벤치 3개씩 P, 새 옵션은 꺼짐. BL-002, 미해결. 앞 커밋 `a5a4991`의 bridge는 둘 다 성공. 재실행하지 않음. msvc, build-test, 새니타이저 진행 중(07:10) |
| 2026-12-28 | Windows, Linux | 52240277463, 52240280540 | `a5a4991`(코드 `8c2ee1e`) | bridge, Linux는 sanitizers도 | **취소**(로컬에서 `repeat-auto-loss-128` 실패를 찾아 `1c31ca6`으로 다시 시작). 취소 전까지 두 플랫폼의 bridge 성공, Windows 컴파일 성공. 시험 묶음과 새니타이저는 끝나지 않음. BL-051 |
| 2026-12-28 | Windows | 52226904456(최종) | `7126e30` | bridge | **전체 성공**(msvc, bridge). BL-050 |
| 2026-12-28 | Linux | 52226906789(최종) | 같음 | sanitizers(5분할), bridge | 실행 전체는 **F**(256 브릿지 벤치 1건, BL-002, 아래 줄). build-test 2/2, ASan/UBSan 5/5, TSan 5/5 성공 |
| 2026-12-28 | Linux | 52226906789(일부) | `7126e30` | sanitizers(5분할), bridge | bridge **F**: 256 브릿지 벤치 언더런 1(`wake`: 본체 기상 5.36 ms, 처리 10 µs. BL-002, 미해결). 나머지 벤치 3개와 bridge 시험은 성공, 새 옵션은 꺼져 있고 거른 사본 0. 재실행하지 않음. build-test와 새니타이저는 진행 중(05:09) |
| 2026-12-28 | Windows | 52226904456(일부) | 같음 | bridge | bridge 성공, msvc 진행 중(05:09) |
| 2026-12-28 | Windows | 52224038421 | `7303ef2` | bridge | bridge 성공. **msvc F, 컴파일 실패**(새 시험의 람다가 MSVC에서 거부됨, 시험은 돌지 않음. `7126e30`에서 수정). BL-050 |
| 2026-12-28 | Linux | 52214769978 | `64dbe35`(코드 `1a21fb4`) | sanitizers(5분할), bridge | **전체 성공**(build-test 2/2, bridge, ASan/UBSan 5/5, TSan 5/5). BL-049 |
| 2026-12-28 | Windows | 52214815343 | 같음 | bridge | **전체 성공**(msvc, bridge). BL-049 |
| 2026-12-28 | Windows | 52206981899 | `66364f2`(엔진 `891f9d0`, 시험 `6c66e9a`) | 기본(msvc만) | **전체 성공**. BL-048 |
| 2026-12-28 | Linux | 52199332742 | `5a85a87`(코드 `891f9d0`) | sanitizers(5분할), bridge | **전체 성공**(build-test 2/2, bridge, ASan/UBSan 5/5, TSan 5/5). BL-048 |
| 2026-12-28 | Windows | 52199335399 | `5a85a87`(코드 `891f9d0`) | bridge | **전체 성공**(msvc, bridge). BL-048 |
| 2026-12-27 | Windows | 52185976099 | `725a127`(코드 `3f3b466`) | bridge | bridge 성공. **msvc F, 컴파일 실패**(새 시험의 변수 이름 `near`가 Windows 매크로와 충돌, 시험은 돌지 않음. `61d5a81`에서 수정). BL-048 |
| 2026-12-27 | Linux | 52185973687(최종) | 같음 | sanitizers(5분할), bridge | build-test **F**: `drift-adapt` 64(BL-048의 결함, `61d5a81`에서 수정). bridge **F**: 128 브릿지 벤치 언더런 2(`daw_interval`: 모의 DAW 호출 지각, 원본 100 %, BL-002, 미해결). ASan/UBSan 4/5, TSan 4/5 성공. 실패한 새니타이저 2개도 `drift-adapt` 판정뿐이고 메모리·경합 보고는 0 |
| 2026-12-27 | Linux | 52170949809 | `80360e9`(코드 `fb7c4e5`) | sanitizers(5분할), bridge | **전체 성공**(build-test 2/2, bridge, ASan/UBSan 5/5, TSan 5/5). BL-047 |
| 2026-12-27 | Windows | 52168704220 | `80a64d2`(코드 `fb7c4e5`) | bridge | **전체 성공**(msvc, 실시간 21/21, bridge 벤치 언더런 0). BL-047 |
| 2026-12-27 | Windows | 52158494829 | `72ecfd7`(코드 `73680d0`) | bridge | **전체 성공**(msvc, bridge). BL-046 |
| 2026-12-27 | Linux | 52158492447(최종) | 같음 | sanitizers(5분할), bridge | **전체 성공**(build-test 2/2, bridge, ASan/UBSan 5/5, TSan 5/5). BL-046, BL-045 |
| 2026-12-27 | Windows, Linux | 52158494829, 52158492447(일부) | `72ecfd7`(코드 `73680d0`) | 위 참조 | Windows bridge, Linux build-test 2/2·bridge·ASan/UBSan 1/5 성공. Windows msvc, ASan/UBSan 4개, TSan 5개 진행 중(19:49) |
| 2026-12-27 | Windows | 52143348757(최종) | `71059f0`(코드 `f1f3cbc`) | bridge | 실행 전체는 **F**(bridge 벤치 2건, BL-002, 아래 줄). **msvc 성공**: 결정적 622/622, JUCE 3/3, 실시간 21/21. `engine_host_waits`: 기본 대기는 중앙값 10.3 ms 늦고 `EngineHost`는 0.2 ms. BL-045 |
| 2026-12-27 | Linux | 52134812018(최종) | `28a6772`(코드 `a66e9a7`) | sanitizers(5분할), bridge | **전체 성공**(build-test 2/2, bridge, ASan/UBSan 5/5, TSan 5/5). BL-044 |
| 2026-12-27 | Windows | 52143348757(일부) | `71059f0`(코드 `f1f3cbc`) | bridge | bridge **F**: 벤치 4개 중 브릿지 2개. 256은 언더런 3(`wake`, 본체 기상 최대 8.1 ms, 28.7 s에 양쪽 `no_ready_sources`로 잠김), 128은 언더런 16(`daw_interval` 10, `wake` 5, `backlog` 1, 짧은 무음 11개 40 ms). direct 2개는 P, 원본 100 %. 기상 p50·p99는 앞의 성공(52134814858)과 비슷하고 최댓값만 1.0–1.4 → 8.1–8.6 ms. 바꾸기 전후의 `p2bridge` 기계어가 같아(mingw, 58,002줄) BL-045의 회귀가 아니다. BL-002, 미해결. 재실행하지 않음 |
| 2026-12-27 | Linux | 52134812018(일부) | `28a6772`(코드 `a66e9a7`) | sanitizers(5분할), bridge | build-test 2/2, bridge, ASan/UBSan 4/5 성공. ASan/UBSan 1개와 TSan 5개 진행 중(16:47) |
| 2026-12-27 | Windows | 52134814858 | `28a6772`(코드 `a66e9a7`) | bridge | **전체 성공**(msvc, bridge). BL-044 |
| 2026-12-27 | Windows | 52127211574 | `6eb63c9`(코드 `94a6f28`, 시험 `b3768f3`) | 기본(msvc만) | **전체 성공**. BL-043 |
| 2026-12-27 | Linux | 52120979198(최종) | `67c9d19`(코드 `94a6f28`) | sanitizers(5분할), bridge | 실행 전체는 **취소**: build-test가 60분 제한에 걸림(결정적 558/620까지 통과, 실패 0, 실시간은 시작 못 함. 앞 실행은 같은 작업이 29분). bridge, ASan/UBSan 5/5, TSan 5/5 성공. `70668df`에서 둘로 나누고 52134812018이 다시 확인 |
| 2026-12-27 | Windows | 52120981632 | `67c9d19`(코드 `94a6f28`) | bridge | bridge 성공. **msvc F, 컴파일 실패**(새 시험이 C++20 문법을 씀. 엔진 코드와 무관, 시험은 하나도 돌지 않음. `b3768f3`에서 수정, 52127211574가 다시 확인) |
| 2026-12-27 | Linux | 52120979198(일부) | 같음 | sanitizers(5분할), bridge | bridge 성공(벤치 P, 언더런 0), ASan/UBSan 5/5, TSan 2/5 성공. build-test와 TSan 3개 진행 중(15:04) |
| 2026-12-27 | Linux | 52102542316 | `52cb5f4`(코드 `b15db62`) | sanitizers(5분할), bridge | **전체 성공**(build-test, bridge, ASan/UBSan 5/5, TSan 5/5). APR-010 |
| 2026-12-27 | Windows | 52102539931 | 같음 | bridge | **전체 성공**(msvc, bridge). APR-010 |
| 2026-12-27 | Windows | 52100775722 | `5165db1` | bridge | **취소**(로컬 회귀에서 결함 1건과 고칠 시험 6개를 찾아 최종 코드로 다시 시작) |
| 2026-12-27 | Linux | 52092159029 | `4968fba`(코드 `1dd7985`) | sanitizers(5분할), bridge | **전체 성공**. BL-042 |
| 2026-12-27 | Windows | 52092161662 | 같음 | bridge | **전체 성공**. BL-042 |
| 2026-12-27 | Linux | 52078199644 | `458eb48`(코드 `6901430`) | sanitizers(5분할), bridge | **전체 성공**(build-test, bridge, ASan/UBSan 5/5, TSan 5/5). BL-041 |
| 2026-12-27 | Windows | 52079721971 | `c8efdd3`(코드 `0ae0df5`) | 기본(msvc만) | **전체 성공**. BL-038 시험 추가 |
| 2026-12-27 | Windows | 52072571289 | `e347504`(코드 `6901430`) | bridge | **전체 성공**(msvc, bridge). BL-041 |
| 2026-12-27 | Linux | 52067435680(최종) | `ba65c91`(코드 `274ff87`) | sanitizers(5분할), bridge | 실행 전체는 **F**(128 브릿지 벤치 1건, BL-002). build-test, ASan/UBSan 5/5, TSan 5/5 성공 |
| 2026-12-27 | Linux | 52067435680(일부) | `ba65c91`(코드 `274ff87`) | sanitizers(5분할), bridge | build-test 성공. bridge **F**: 128 브릿지 벤치에서 언더런 1(원인 `daw_interval`: 모의 DAW 호출 지각 1회, 원본 100 %, BL-002). 나머지 벤치 3개 P. 새니타이저는 ASan/UBSan 5/5, TSan 3/5 성공, 나머지 2개 진행 중(07:25) |
| 2026-12-27 | Windows | 52067437508 | 같음 | bridge | **전체 성공**(msvc, bridge). BL-038 큰 콜백 |
| 2026-12-27 | Linux | 52054521513 | `91a381c`(코드 `f69a06c`) | sanitizers(5분할), bridge | **전체 성공**(build-test, bridge, ASan/UBSan 5/5, TSan 5/5). BL-040 |
| 2026-12-27 | Windows | 52054523401 | 같음 | bridge | **전체 성공**(결정적 573, JUCE 3, 실시간 17. 벤치 언더런 0). BL-040, BL-023 상태 요약 |
| 2026-12-27 | Linux | 52046201738 | `ae776bd`(코드 `8e13a87`) | sanitizers(5분할), bridge | **전체 성공**(build-test, bridge, ASan/UBSan 5/5, TSan 5/5). BL-023 상태 요약, BL-039 |
| 2026-12-27 | Windows | 52046203841 | 같음 | bridge | bridge 성공. **msvc 취소: 60분 제한**(결정적 566/566과 JUCE 3 성공에 53분, 실시간 시험 도중 중단. 실패한 시험은 없음, 실시간은 미완). `91a381c`에서 120분으로 늘리고 52054523401이 다시 확인 |
| 2026-12-27 | Windows | 52038811114 | `098c65d`(코드 `912150a`) | bridge, bench 기본값 | **전체 성공**(결정적 557, JUCE 3, 실시간 17. 벤치 4/4 P, 언더런 0). BL-039, BL-023 `candidate-*` |
| 2026-12-27 | Linux | 52034825923 | `dba1f6d`(코드 `e8a87e7`) | sanitizers(5분할), bridge, bench 기본값 | **전체 성공**(결정적 554, 실시간 17, 벤치 4/4 P·언더런 0, ASan/UBSan 5/5, TSan 5/5). BL-032 형식, BL-007 |
| 2026-12-27 | Windows | 52031499251 | `e8a87e7` | bridge, bench 기본값(30 s 256·128 direct·bridge) | **전체 성공**(결정적 553, JUCE 3, 실시간 17. 벤치 4/4 P, 언더런 0). BL-032 형식, BL-007 |
| 2026-12-27 | Linux | 52024532475 | `37faf20` | sanitizers(5분할), bridge, bench 30 s 256·128 direct·bridge | **전체 성공**(build-test, bridge, ASan/UBSan 5/5, TSan 5/5). BL-032 나머지 메시지, BL-018 |
| 2026-12-26 | Windows | 52026885977 | `bddeba1`(엔진 `37faf20`) | 기본(msvc만) | **전체 성공**(결정적 552, JUCE 3, 실시간 17). BL-032 나머지 메시지 |
| 2026-12-26 | Windows | 52024534444 | `37faf20` | bridge, bench 30 s 256·128 direct·bridge | bridge 성공(벤치 4/4 P, 언더런 0). **msvc F, 컴파일 실패**(시험의 변수 이름 `far`가 Windows 매크로와 충돌. `bddeba1`에서 수정, 52026885977이 다시 확인) |
| 2026-12-26 | Linux | 52012846658 | `d3c505c`(코드 `ac0a27c`) | sanitizers(5분할), bridge, bench 30 s 256·128 direct·bridge | **전체 성공**(build-test, bridge, ASan/UBSan 5/5, TSan 5/5). BL-017 DAW 시험 로그 |
| 2026-12-26 | Windows | 52019160280 | `6f8b201`(코드 `15a7d6b`) | 기본(msvc만) | **전체 성공**. BL-018 외부 녹음 분석 도구 |
| 2026-12-26 | Windows | 52011787990 | `f6e02db`(코드 `ac0a27c`) | bridge, bench 30 s 256·128 direct·bridge | **전체 성공**(결정적 547, JUCE 3, 실시간 17. 벤치 4/4 P, 언더런 0). BL-017 DAW 시험 로그 |
| 2026-12-26 | Windows | 52011755942 | `f6e02db` | bridge | **취소**(벤치 입력의 형식을 잘못 적어 17초 뒤 52011787990으로 다시 시작) |
| 2026-12-26 | Windows | 52005421960 | `5963e50`(코드 `97c4072`) | bridge, bench 30 s 256·128 direct·bridge | **전체 성공**(결정적 545, JUCE 3, 실시간 16. 벤치 4/4 P, 언더런 0). BL-017 전체 지연 측정 |
| 2026-12-26 | Linux | 52002787557 | `9b9a987`(코드 `60f72b4`) | sanitizers(5분할), bridge, 같은 bench | **전체 성공**(build-test 결정적 546·실시간 16, bridge 벤치 4/4 P·언더런 0, ASan/UBSan 5/5, TSan 5/5. 5분할로 시간 초과 해소, 가장 긴 것 약 85분). BL-033·036·037과 BL-017 지연 측정 확인 |
| 2026-12-26 | Windows | 52003941632 | `9b9a987`(코드 `60f72b4`) | bridge, bench 30 s 256·128 direct·bridge | **F, 컴파일 실패**(새 도구의 선언 하나를 MSVC가 함수로 해석. `97c4072`에서 수정). bridge도 `p2win`이 없어 F, 벤치 전에 멈춤 |
| 2026-12-26 | Windows | 51996723627 | `60b74d0`(코드 `f9f75a4`) | bridge, bench 30 s 256·128 direct·bridge | **전체 성공**(결정적 544, JUCE 3, 실시간 14. 벤치 4/4 P, 언더런 0). BL-033 |
| 2026-12-26 | Linux | 51986250357 | `8f071a0`(코드 `b68034d`) | sanitizers, bridge, bench 30 s 256·128 direct·bridge, `sinc=1` 끔·켬 | **취소로 끝남.** build-test, ASan/UBSan 3/3, bridge(벤치 전부 P) 성공. **TSan 3개는 120분 제한에 걸려 취소**(시험 544개 중 523개 통과, 경합 보고 0. 나머지 21개는 끝나지 않음). 시험이 늘어 3분할로 모자람. `533c454`에서 5분할로 바꾸고 52002787557이 다시 확인 |
| 2026-12-26 | Windows | 51984768870 | `09142c9`(코드 `b68034d`) | bridge, bench 30 s 256·128 direct·bridge | **전체 성공**(msvc, bridge. 벤치 전부 P). BL-037 |
| 2026-12-26 | Windows | 51978037356 | `82fc55a`(코드 `68a655d`) | bridge, bench 30 s 256·128 direct·bridge, `sinc=1` 끔·켬 | msvc 성공(결정적 533, JUCE 3, 실시간 14). bridge **F**: 벤치 7/8 P, 128 브릿지 `sinc=1`이 15.9초에 양쪽 모두 `no_ready_sources`로 잠겨 끝까지 무음(약 12 s). 두 수신 작업자가 최대 8.3·8.4 ms 늦게 깨어 여유(리드 3 = 8 ms)를 넘음. 늦거나 잃은 데이터 0, 브릿지 언더런 0. 실행기 정지로 추정하고 BL-002로 분류, `sinc`의 영향이라는 근거는 없음(1회라 배제도 못 함) |
| 2026-12-26 | Linux | 51971742992(최종) | `ea2088f`(코드 `17e6719`) | sanitizers, bridge, bench | 실행 전체는 **F**(128 브릿지 벤치 1건, BL-002). build-test, ASan/UBSan 3/3, TSan 3/3 성공 |
| 2026-12-26 | Windows | 51971744923 | `ea2088f`(코드 `17e6719`) | bridge, bench 30 s 256·128 direct·bridge | **전체 성공**(msvc, bridge. 벤치 4/4 P, 언더런 0, 원본 100 %) |
| 2026-12-26 | Linux | 51971742992(일부) | 같음 | sanitizers, bridge, 같은 bench | build-test, ASan/UBSan 3번 성공. 벤치 3/4 P, 128 브릿지 **F**(언더런 11: `wake` 6, `daw_interval` 4, `backlog` 1. 본체 기상 최대 5.6 ms, 모의 DAW 지각 11회, 원본 100 %. BL-002). 나머지 새니타이저 진행 중 |
| 2026-12-26 | Linux | 51947310615 | `c31f2ad`(코드 `6789b07`) | sanitizers, bridge, multi, bench 30 s 256·128 direct·bridge | **전체 성공**(build-test, bridge 4/4 P, multi, ASan/UBSan 3/3, TSan 3/3). APR-008 최종 코드 |
| 2026-12-26 | Windows | 51947308461 | 같음 | bridge, multi, defaults_ab `occ`, bench 30 s 256·128 direct·bridge, `occ=3` 비교 | msvc 성공. **비교: 모드 3과 5 각 0/30 실패, 구분하지 못함**(`docs/HEADROOM_BL004.md` 9.3절). bridge **F**: 벤치 7/8, 128 브릿지 모드 5에서 언더런 1(`wake`), 모드 3은 0. multi **F**: 2~4명 전부 P(4명 600 s 전달 100 %, 성장 0.002 ms, 장애·교체 포함), 6명 1/3(한 명 `deadline`)과 `churn_n6` F(BL-107) |
| 2026-12-26 | Linux | 51940951895 | `717d836`(코드 `de0d5be`) | sanitizers, bridge, multi, bench 30 s 256·128 direct·bridge, `occ=3` 비교 | build-test **F**(518/524. `adapt-once-*` 5건, `policy-once-64`: 돌려준 여유를 다시 채운 회귀, `6789b07`에서 수정). ASan 2번 F(같은 시험 2건, 메모리 보고 0). bridge 성공(벤치 8/8 P), multi 성공(4명 120·600 s P, 성장 0.02 ms, 6명 포함). 나머지 새니타이저는 최종 코드의 실행으로 취소 |
| 2026-12-26 | Windows | 51939881172 | `c1f1054`(코드 `57fd46c`, 버린 첫 수정) | defaults_ab `occ` | **참고 자료.** 모드 3과 5가 각각 30/30 성공(2명 128, 4명 256, 4명 교체, 각 24 s 10회). 0/30은 실패율이 약 10 %일 가능성을 배제하지 못하므로 동등하다는 근거로 쓰지 않는다. msvc **F**(14/523, 넓힌 대기열과 위 회귀) |
| 2026-12-26 | Linux | 51939251114 | `76152b8`(코드 `57fd46c`) | sanitizers, bridge, multi, bench | **취소**(버린 첫 수정. 51940951895로 다시 시작) |
| 2026-12-26 | Windows | 51934035317 | `b68e064`(모드 5, 리뷰 수정 전) | bridge, multi, bench 30 s 256·128 direct·bridge, `occ=3` 비교 | msvc, bridge 성공(벤치 8/8 P). multi **F**: 4명 20 s 1/10(상대 데이터 17 ms 공백, 58.7 ms 끊김 뒤 재개), `gap100_n4`(한 명 `deadline`), `churn_n4_r2`, 6명 2/3과 6명 장애·진단. 4명 120·600 s는 앞의 실패로 실행되지 않음. 4명 CPU 85–94 %의 느린 실행기. 모드 5의 영향인지는 51939881172로 비교 |
| 2026-12-26 | Linux | 51928383963 | `1977d75`(코드 `d75c983`) | sanitizers, bridge, bench 30 s 256·128 direct·bridge | bridge **F**(128 브릿지 언더런 2, `wake`, BL-002). build-test, ASan/UBSan 3/3, TSan 3/3 성공. BL-034·035 |
| 2026-12-26 | Windows | 51928385984 | 같음 | bridge, 같은 bench | **전체 성공**(벤치 4/4 P) |
| 2026-12-26 | Windows | 51920098480 | `a903243`(코드 `2a0e437`) | bridge, bench 30 s 256·128 direct·bridge | **전체 성공**(결정적 506, JUCE 3, 실시간 14. 벤치 4/4 P). BL-034 |
| 2026-12-26 | Linux | 51918635055 | `7596811`(코드 `b640865`) | sanitizers, bridge, multi, bench 30 s 256·128 direct·bridge, `sinc=1` 끔·켬 | **전체 성공**(build-test, bridge 8/8 P, multi, ASan/UBSan 3/3, TSan 3/3). BL-015·032·016 확인 |
| 2026-12-26 | Windows | 51919235173 | `16aaa93` | bridge, bench 30 s 256·128 direct·bridge | **취소**(BL-034의 첫 수정을 버리고 51920098480으로 다시 시작). bridge는 끝나 성공(4/4 P) |
| 2026-12-26 | Windows | 51908517847 | `b1ad83f`(코드 `b640865`) | bridge, multi, bench 30 s 256·128 direct·bridge, `sinc=1` 끔·켬 | **전체 성공**(결정적 504, JUCE 3, 실시간 14. 벤치 8/8 P. multi: 4명 600 s P(전달 100 %, 성장 0.79 ms), 6명 3/3, 장애·교체 전부 P. 4명 CPU 67–70 %) |
| 2026-12-26 | Linux | 51906060190 | `db74b7a`(코드 `abd2d76`) | sanitizers, bridge, multi, bench 30 s 256·128 direct·bridge, `stereo=1` 끔·켬 | bridge(8/8 P), multi, ASan/UBSan 3/3, TSan 3/3 성공. **build-test 취소**(30분 제한, 466/482까지 통과). 51918635055가 다시 확인 |
| 2026-12-26 | Windows | 51903132892 | `2ea0fc1`(코드 `abd2d76`) | bridge, bench 30 s 256·128 direct·bridge, `stereo=1` 끔·켬 | msvc 성공(결정적 481, JUCE 3, 실시간 14). bridge **F**: 브릿지 4/4 F(언더런 1·1·6·5, 원인 `daw_interval`·`wake`, 모노·스테레오 모두, BL-002), direct 4/4 P |
| 2026-12-26 | Linux | 51896466585 | `f7a5b36`(코드 `68b40a2`) | sanitizers, bridge, bench 30 s 256·128 direct·bridge | **전체 성공**(build-test, bridge, ASan/UBSan 3/3, TSan 3/3) |
| 2026-12-26 | Windows | 51901452048 | `759400d`(코드 `d7857e9`) | bridge, bench 30 s 256·128 direct·bridge, `stereo=1` 끔·켬 | msvc **F**(시험의 변수 이름 `small`이 Windows 매크로와 충돌해 컴파일 실패, `f13f048`에서 수정). bridge 성공, 벤치 8/8 P(언더런 0, 원본 100 %) |
| 2026-12-26 | Windows | 51896496426 | `f7a5b36`(코드 `68b40a2`) | bridge, bench 30 s 256·128 direct·bridge | **전체 성공**(msvc, bridge). BL-025 확인 |
| 2026-12-26 | Windows | 51891586259 | `67093d4`(코드 `23af92f`) | bridge, bench 30 s 256·128 direct·bridge | **전체 성공**(msvc 결정적 453, JUCE 3, 실시간 14. pluginval 포함 bridge 성공. 벤치 4/4 P, 언더런 0). 브릿지 수정 3건 확인 |
| 2026-12-26 | Linux | 51886582746(최종) | `ef18bcb` | sanitizers, bridge, multi, bench | 실행 전체는 **F**(벤치의 128 브릿지 `skip=1` 1건, BL-002). 나머지는 모두 성공: build-test, multi(6명 포함), ASan/UBSan 3/3, TSan 3/3(경합 보고 0) |
| 2026-12-26 | Windows | 51886584908 | `ef18bcb` | bridge, multi, bench 30 s 256·128 direct·bridge·`skip=1` | msvc 성공, bridge 성공(벤치 6/6 P, 언더런 0). multi **F**: 2~4명 20 s와 4명 120 s는 P. **4명 600 s F**(p0이 311 s에 `deadline`으로 잠겨 끝까지 무음. p0의 콜백 처리 최대 6,976 µs로 마감 5,333 µs 초과, 나머지 1,829–2,770. 데이터 부족 0. BL-028), `gap3s_n4`·`churn_n4_r2` F(`deadline`), 6명 3/3·`gap100_n6` F(BL-107). CPU 4명 85–100 %의 느린 실행기 |
| 2026-12-26 | Linux | 51886582746(일부) | `ef18bcb` | sanitizers, bridge, multi, bench | build-test, multi(6명 포함), ASan/UBSan 2/3 성공. 벤치 5/6 P, 128 브릿지 `skip=1` **F**(언더런 1, 원인 `wake` 3.5 ms, 2.7 ms 무음 1개, 출력 유지, BL-002). ASan 1번과 TSan 진행 중 |
| 2026-12-26 | Windows | 51879865474 | `dde78ec`(코드 `ab3f78d`) | bridge, bench 30 s 256·128 direct·bridge·`skip=1` | **전체 성공**(msvc 결정적 439, JUCE 3, 실시간 14. 벤치 6/6 P, 언더런 0) |
| 2026-12-26 | Linux | 51872422636 | `0c4268f`(코드 `fd0dca0`) | sanitizers, bridge, multi, bench 30 s | multi(6명 포함) 성공, TSan 3/3 성공, ASan/UBSan 2/3. build-test와 ASan 2번 **F**: `life-closed-64`(닫힌 동안 쌓인 패킷 결함, `65f2f77`에서 수정). 벤치 3/4 P, 128 브릿지 **F**(언더런 1, 원인 `daw_interval`, BL-002) |
| 2026-12-26 | Windows | 51869799128 | `fd0dca0` | bridge, multi, bench 30 s | msvc 성공(결정적 412, JUCE 3, 실시간 14), bridge 성공. multi **F**: 2~4명 정상·장애·교체 전부 P(4명 CPU 55–60 %), 6명 20 s 1회차(한 방향 전달 99.3 %, 데이터 부족 37 ms, 자동 재개)와 `churn_n6`(한 명 `deadline` 잠금) F. 6명은 확장 목표이며 이전에도 실패(BL-107) |
| 2026-12-26 | Linux | 51863990251 | `bf33641`(코드 `04cd87b`) | sanitizers(3분할), bridge, bench 30 s | bridge, ASan/UBSan, TSan 성공(보고 0, 시간 초과 해소). build-test **F**: 결정적 400/400, 실시간 11/12(`engine_pair_reopen`, 상태 줄과 결함이 같은 순간에 겹친 시험의 시점 경합, `fd0dca0`에서 수정) |
| 2026-12-26 | Windows | 51864127573 | `618af38`(코드 `04cd87b`) | bridge, asio, bench 30 s 256·128 direct·bridge | **전체 성공**(msvc 결정적 399·JUCE 3·실시간 12, ASIO 빌드·시험 약 25분, bridge). Windows 포트 수정 확인 |
| 2026-12-25 | Windows | 51863988084 | `bf33641` | bridge, asio, bench 30 s | **취소**(시작 약 2분 뒤. ASIO 작업의 시간 초과 원인을 고쳐 51864127573으로 다시 시작) |
| 2026-12-25 | Windows | 51856754570 | `680d73a`(엔진 `433d291`) | bridge, asio, bench 30 s | bridge 성공. msvc **F**: `engine_remote_ports` 1/383(쓰는 중인 포트를 여는 결함, 수정). asio **취소**(빌드 성공, 시험이 60분 제한 초과) |
| 2026-12-25 | Linux | 51848063191 | `1ff4094` | sanitizers, bridge, bench 30 s | build-test, bridge, ASan/UBSan 성공. TSan **F**: 시간 초과 4건(각 900초), 경합 보고 0 |
| 2026-12-25 | Windows | 51848060948 | `1ff4094` | bridge, bench 30 s 256·128 direct·bridge, `occ=5` 끔·켬 | **전체 성공**(msvc, bridge. 벤치 8/8 P, 언더런 0). BL-004 |
| 2026-12-25 | Linux | 51836039787 | `230f313`(엔진 `456e2ab`) | sanitizers, bridge, bench 30 s 256·128 direct·bridge, `adapt=stability` 끔·켬 | **전체 성공**(build-test, 벤치 8/8 P, 언더런 0, ASan/UBSan, TSan) |
| 2026-12-25 | Windows | 51832211877 | `fa05def`(엔진 `456e2ab`) | bridge, bench 30 s 256·128 direct·bridge, `adapt=stability` 끔·켬 | **전체 성공**(msvc, bridge. 벤치 8/8 P, 언더런 0). multi는 돌리지 않음(기본 경로 출력이 같음) |
| 2026-12-25 | Linux | 51823160064 | `2bfb6b0`(엔진 `ba0c978`) | sanitizers, bridge, multi, bench 30 s | **전체 성공**(build-test, ASan/UBSan, TSan, multi 6명 포함, 벤치 8/8 P) |
| 2026-12-25 | Windows | 51823162364 | `2bfb6b0`(엔진 `ba0c978`) | bridge, multi, bench 30 s | msvc, bridge 성공(8/8 P). multi **F**: 2~3명, 4명 120·600 s P. **`churn_n4_r1` F**(실제 데이터 부족 22.8 ms → 58.7 ms 끊김, 자동 재개, 잠금 0), 6명 F(`deadline` 잠금, BL-107), `gap100_n6`·`churn_n6` F |
| 2026-12-25 | Linux | 51813131613 | `eccde5b`(엔진 `1b20a70`) | sanitizers(절반씩), bridge, multi, bench 30 s 256·128 direct·bridge, `occ=4` 끔·켬 | build-test, multi(6명 포함), ASan/UBSan, TSan 성공(보고 0, TSan 최대 62분). 벤치 7/8 P, 128 브릿지(기본 옵션) **F**(언더런 1, 원인 `wake` 2.67 ms, 출력 유지, BL-002) |
| 2026-12-25 | Windows | 51810381835 | `e863902`(엔진 `1b20a70`) | bridge, bench 30 s 256·128 direct·bridge, `occ=4` 끔·켬 | **전체 성공**(msvc, bridge. 벤치 8/8 P, 언더런 0). BL-011 |
| 2026-12-25 | Windows | 51807460457 | `9a89cab`(엔진 `92bc9a0`) | bridge, bench 30 s 256·128 direct·bridge, `occ=4` 끔·켬 | msvc 성공. 벤치 7/8 P, 128 브릿지 `occ=4` **F**(언더런 1, 원인 `daw_interval`, 모의 DAW 호출 1회 지각, BL-002) |
| 2026-12-25 | Windows | 51797267042 | `997a38a`(엔진 `1c9f1ab`) | bridge, multi, bench 30 s | msvc, bridge 성공(8/8 P). multi **F**: 2~4명과 4명 600 s(성장 0.79 ms)·4명 장애 전부 P, `gap100_n6` P, **6명 20 s 1/3 F**(한 명 `deadline` 잠금, 손실 0), `churn_n6` F(두 명 `deadline` 잠금). CPU 6명 112–149 %. 6명 진단 8/8 P |
| 2026-12-25 | Linux | 51797264536 | 같음 | sanitizers, bridge, multi, bench 30 s | build-test, bridge(8/8 P), multi, ASan/UBSan 성공. **TSan 취소**(120분 제한, 330/336까지 통과, 경합 보고 0). 작업을 절반씩 나눔 |
| 2026-12-25 | Windows | 51785533201 | `cce3b8a`(엔진 `96f627e`) | bridge, multi, bench 30 s | msvc 성공(결정적 330, JUCE 3, 실시간 7), bridge 성공(벤치 8/8 P). multi **F**: 2~4명과 4명 600 s, **6명 3/3 P**(4명 CPU 57–70 %의 빠른 실행기). 실패는 `churn_n6`(전달 부족, 약 22 ms 데이터 부족, 1명은 출력 잠김 `no_ready_sources`)과 6명 진단 3/8. 앞 실행의 6명 0/3은 느린 실행기와 맞고 BL-030의 회귀 근거는 없다 |
| 2026-12-25 | Linux | 51779808188 | `3ec9297` | sanitizers, bridge, multi, bench 30 s | **전체 성공**(build-test, bridge 벤치 8/8 P, multi, ASan/UBSan, TSan). TSan은 100분 걸림 |
| 2026-12-25 | Windows | 51779810352 | `3ec9297` | bridge, multi, bench 30 s | msvc 성공. 벤치 7/8 P, **128 브릿지(기본 옵션) F**(언더런 3, 원인 모두 `daw_interval`, 출력 잠금·무음 0, BL-002). multi **F**: 2~4명은 600 s까지 전부 P, **6명 0/3, `gap100_n6`·`churn_n6` F**(상대 송신이 최대 약 22 ms 늦은 데이터 부족과 `deadline` 잠금 2건). 같은 날 4명 CPU 90–94 %로, 6명이 실패했던 51609953428(90–100 %)과 같고 통과한 51732373299(68–74 %)보다 높다. 느린 실행기로 추정하나 **미확정** |
| 2026-12-25 | Linux | 51754029024 | `6e31c9c` | sanitizers, bridge, multi, bench 30 s 256·128 direct·bridge, `conceal`+`hold` 끔·켬 | ASan/UBSan, TSan, multi 성공. **build-test 취소**(시험을 하나씩 돌려 30분 제한 초과, 275/286까지 통과. 4개씩 돌리게 고침). 벤치 7 P, 128 `conceal`+`hold` 브릿지 **F**(언더런 1, 원인 `daw_interval`, BL-002) |
| 2026-12-25 | Windows | 51754031492 | 같음 | bridge, 같은 bench | bridge 성공(벤치 8개 P). **msvc 컴파일 실패**(시험의 변수 이름이 Windows 매크로 `near`와 충돌, 고침) |
| 2026-12-25 | Windows | 51738274763 | `59ad7c2`(엔진 `ae79009`) | bridge, bench 30 s 256·128 direct·bridge, `conceal` 끔·켬 | **전체 성공**(msvc, bridge). 벤치 8개 P. BL-014 첫 단계 |
| 2026-12-25 | Windows | 51732373299 | `77c9262`(엔진 `8bc3099`) | bridge, multi, bench 120 s 256·128 direct·bridge | **전체 성공**(msvc, bridge, multi). 벤치 4개 모두 P(언더런 0, 0으로 채운 블록 0). 4명 600 s P(전달 100 %, 성장 0.80 ms). APR-005 |
| 2026-12-25 | Linux | 51732443939 | 같음 | 같음 + sanitizers | build-test, multi 성공(4명 600 s P, 성장 0.79 ms). 벤치 256 P/P, 128 direct P, 128 bridge **F**(언더런 1, 본체 기상 2.72 ms, 2.7 ms 무음 1개, 출력 유지. BL-002). 새니타이저 2종 성공 |
| 2026-12-25 | Linux | 51725406067 | `4fdf0e4`(엔진 `aac5cb0`) | sanitizers, bridge, bench 30 s 256·128 direct·bridge | **전체 성공**(build-test, bridge, ASan/UBSan, TSan). BL-013 C1 |
| 2026-12-25 | Windows | 51724022175 | `1dfde4c`(엔진 `4a8f908`) | bridge, 같은 bench | **전체 성공**(msvc, bridge). BL-013 C1(오버플로 수정 직전 커밋) |
| 2026-12-25 | Linux | 51714307096 | `973cdb0`(엔진 `35f7563`) | sanitizers, bridge, bench 30 s 256·128 direct·bridge·`resend=-2` | **전체 성공**(build-test, bridge, ASan/UBSan, TSan). BL-029 완료 |
| 2026-12-25 | Windows | 51710716306 | `8b0a809`(엔진 `35f7563`) | bridge, bench 30 s 256·128 direct·bridge·`resend=-2` | **전체 성공**(msvc, bridge). 벤치 6개 P. 손실이 없어 `resend=-2`의 효과는 여기서 확인되지 않음 |
| 2026-12-25 | Windows | 51702315851 | `dbc2909`(엔진 `4cb0ec4`) | bridge, multi, bench 120 s 256·128 direct·bridge | **전체 성공**(결정적 199, JUCE 3, 실시간 7). 벤치 4개 모두 P(언더런 0, 잠금 0). multi 성공, **4명 600 s P**(전달 100 %, 성장 0.79 ms). BL-028 재시험 2/2 통과, 원인은 미확정 |
| 2026-12-25 | Linux | 51702313367 | 같음 | 같음 + sanitizers | build-test(200, 실시간 7), multi(4명 600 s 포함), ASan/UBSan, TSan(200) 성공. 벤치 256 P/P, 128 direct P, 128 bridge **F**(언더런 1, 본체 기상 3.55 ms, 2.7 ms 무음 1개, BL-002) |
| 2026-12-25 | Linux | 51695012338 | `5188f9c` | sanitizers, bridge, bench 30 s 256 direct·bridge | **전체 성공**(결정적 188, 실시간 7, ASan/UBSan·TSan. 지난 TSan 시간 초과 해소), 벤치 P/P |
| 2026-12-25 | Windows | 51695015488 | 같음 | bridge, multi, 같은 bench | **전체 성공**(결정적 187, JUCE 3, 실시간 7), 벤치 P/P. multi: 2~4명과 6명 3/3, **4명 600 s P**(전달 100 %, 성장 0.80 ms). BL-028의 재시험 1/2회. 지난 실패는 재현되지 않아 원인은 미확정 |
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
| APR-005 | **조건부 승인됨**(2026-12-25, 조건은 `DECISIONS.md` 2절) | `aooResendLimit=-2`를 개발 브랜치 기본값으로 | `docs/RESEND_BL029.md` 6절, D-046·D-047 | 되돌리기: `aooResendLimit=-1`, 도구 `resend=-1`, `legacy=1` | 실제 인터넷 검증 전까지 최종 제품 기본값으로 확정하지 않음 |
| APR-006 | **조건부 승인됨**(2026-12-25, 조건은 `DECISIONS.md` 2절) | 2명일 때 상대 스트림이 중단되는 순간, 지금은 0으로 뚝 끊기는 소리를 최대 10 ms 동안 보완 소리로 줄이며 끝내기. 계약 S7의 "0을 내며 기다린다"를 "유지 시작 뒤 최대 10 ms는 줄어드는 보완 소리, 그 뒤 0"으로 바꿔야 한다. `conceal`과 `supplyHoldMs`를 둘 다 켰을 때만 적용 | `docs/CONCEAL_BL014.md` 5절. 3명 이상에서는 같은 처리로 단차가 없어짐(`conceal-resync-*`: 가장 큰 꺾임 0.17–0.24 → 0.007–0.011). 2명은 끊김마다 틱이 남는다 | 승인 권장(기본 꺼짐 옵션으로만). 대안: 현행 유지(짧은 끊김마다 틱). 위험: 상대가 없는 최대 10 ms 동안 0이 아닌 소리가 나간다(직전 크기 이하). Stop·결함·마감 초과·권한 상실과 500 ms 예산은 변경 없음 | 잃은 블록의 보완(스트림이 이어지는 경우)은 2명에서도 이미 동작한다. BL-013 C2, BL-010 R2 |
| APR-007 | **대체됨**(2026-12-26, APR-008. 모드 5가 모드 4를 포함하므로 따로 적용하지 않음) | 점유 보정 기본값을 모드 3에서 **모드 4**로 전환(개발 브랜치) | `docs/OCCUPANCY_BL011.md`. 지금 기본값은 내 장치가 짧게 두 번 멈추면 약 1분 뒤 새 장애 없이 소리가 끊길 수 있다(가상: 256에서 재현, 128은 6조건 중 3조건). 모드 4는 같은 조건에서 끊김 0. 음질 기준 통과 | 승인 권장. 대안: 현행 유지(결함이 남음). 위험: 실제 ASIO·DAW·인터넷 미검증, 빼는 중에 끊기면 여유가 최대 2.6 ms 더 줄 수 있음. 되돌리기: `occupancy.mode=3`, 도구 `occ=3` | BL-013 C4, BL-004, 모드 4의 추가 검증 |
| APR-008 | **조건부 승인됨**(2026-12-26, 조건은 `DECISIONS.md` 2절. 적용과 검증 결과는 `docs/HEADROOM_BL004.md` 9절) | 점유 보정 기본값을 모드 3에서 **모드 5**로 전환(개발 브랜치). 승인하면 APR-007은 필요 없다(모드 5가 모드 4를 포함) | **추가 근거(run-20261225-2257):** 3명 256에서 기본값은 장애가 없는 참가자의 지연도 약 0.3 ms 줄인다. 모드 5는 0(`docs/MIXED_BL024.md` 6절). **추가 근거(2026-12-25):** 시계를 60 ppm 다르게 한 두 프로세스를 실제 시간으로 430초 돌리니 기본값은 3회 잠기고 모드 5는 0회(1회 비교). `docs/HEADROOM_BL004.md`. 지금 기본값은 두 컴퓨터의 시계가 50–60 ppm만 달라도 128에서 약 4분 뒤 장애 없이 끊기고 Recover까지 잠긴다(가상). 모드 4도 이것을 막지 못하고, 과잉이 없는데 빼는 경우가 있다(같은 문서 5절) | 승인 권장(APR-007 대신). 대안: ① 실제 두 컴퓨터에서 먼저 확인 ② APR-007만 승인(시계 차이 결함이 남음). 위험: 실제 ASIO·DAW·인터넷 미검증, 회선이 영구히 느려지면 그만큼 지연 증가, 작업자가 다섯 틱에 한 번 더 깨어남. 되돌리기: `occupancy.mode=3`, 도구 `occ=3` | BL-024, BL-017 |
| APR-009 | **보류**(2026-12-26 사용자. 비교 결과 `docs/LIFECYCLE_BL022.md` 10절: 두 기능은 한 정책의 단계로 합칠 수 있고 새 코드는 필요 없다. 실제 ASIO 비교(BL-201) 뒤 `skipStall`과 묶은 하나의 요청으로 다시 올린다) | 드라이버가 500 ms 넘게 콜백을 멈추면 장치 결함으로 처리하기(`deviceStallMs=500`)를 개발 브랜치 기본값으로 | `docs/LIFECYCLE_BL022.md` 6절. 지금은 드라이버가 몇 초 멈췄다 돌아오면 멈추기 직전의 옛 소리가 최대 75 ms 나온 뒤 잠기고, 멈춘 시간만큼 Recover를 눌러도 들리지 않는다(가상). 켜면 옛 소리 0, 장치를 다시 열고 Recover하면 바로 들린다. DAW 브릿지에는 같은 한도가 이미 있다 | 승인 권장. 대안: 현행 유지(도구가 안내만 함). 위험: 실제 드라이버에서 500 ms 넘는 정상 멈춤이 있으면 장치를 다시 열어야 함(실제 ASIO 미검증). 안전 계약은 완화되지 않고 잠기는 경우가 하나 늘어남. 되돌리기: `deviceStallMs=0`, 도구 `stall_ms=0` | 짧은 멈춤 뒤의 옛 소리는 `skipStall`로 구현됨(기본 꺼짐, run-20261226-0057). 이 옵션은 500 ms 넘는 멈춤에서도 잠그고 옛 소리를 내지 않으며 장치를 다시 열 필요가 없다(가상). APR-009의 대안이 될 수 있으나 실제 드라이버 확인 전에는 요청하지 않는다 |
| APR-010 | **조건부 승인됨**(2026-12-27, 조건은 `DECISIONS.md` 2절. 완료, Linux 52102542316·Windows 52102539931 성공) | 장치를 열 때 필요한 만큼 리드를 자동으로 늘리기(`max(설정한 리드, leadFor(...))`)를 개발 브랜치 기본 동작으로 | `docs/CALLBACK_BL041.md`. 지금 기본값(256·리드 2)은 장치가 1024프레임씩 가져가면 소리의 절반, 768이면 1/3, 480이면 1.7 %가 매번 빠지고 끊김으로도 잡히지 않는다(가상). 필요한 리드(4 / 3 / 3)에서는 0 % | **추가 근거(run-20261227-0757):** 128·콜백 480에서 필요한 리드(3 → 5)로 흔들리는 회선의 끊김도 77 → 14(가상, `docs/HEADROOM_BL004.md` 11절). 승인 권장. 대안: ① 현행 유지(앱과 도구가 안내만 함) ② 앱이 `leadFor()`로 직접 정함. 비용: 늘린 1블록마다 지연 1블록(256에서 5.3 ms). 이미 충분한 설정(콜백 64–256, 512)은 지연도 소리도 그대로. 위험: 콜백 크기가 연 뒤에 커지는 장치는 다시 열어야 함. 실제 장치 미확인 | 안내는 이미 동작한다. BL-038, BL-013 C4 |
| APR-011 | **대기**(2026-12-27 요청) | 끊긴 뒤 지연이 영구히 남는 결함의 수정을 유지(`supplyHoldMs`)가 꺼진 **기본값에도** 적용하기. 지금은 유지를 켰을 때만 적용된다 | `docs/BAND_BL046.md` 3절(가상). 기본값 256에서 지연을 빼는 중에 상대가 한 번 끊기면 최대 약 16 ms가 다시 연결할 때까지 남는다(내 시계가 60 ppm 빠를 때 10번 중 10번, 3명). 적용하면 1–4 ms | **따로 적용하지 말고 유지를 기본으로 켤 때 함께 적용하기를 권장**(BL-023 후보). 유지 없이 적용하면 끊긴 뒤에도 15초마다 20 ms씩 멈추는 회선에서 2명의 잠김이 3 → 20회로 는다(8개 시점의 합). 대안: ① 현행 유지 ② 3명 이상에서만 적용(검토하지 않음) | 유지를 켠 구성에는 이미 적용됨. BL-047 |

## 실행 이력 (최근 것을 위에 추가)

| 실행 ID | 시작 → 끝 커밋 | 잠금 | 항목 | 결과 요약 |
|---|---|---|---|---|
| run-20261228-0557 | `78fa090` → `1c31ca6` + 문서 | 정상 획득·해제 | BL-051 | BL-050 완료(CI, bridge 1건 F는 BL-002). 사본을 손실이 있고 도움이 될 때만 참가자마다 보내는 옵션 `repeatAuto`(기본 꺼짐)를 추가(가상): 손실이 없으면 사본 0, 128에서 1 % 손실 114 → 9, 모자란 회선에서는 1초 안에 그만둠. 대신 그 시도마다 짧은 끊김 5–9번. 독립 리뷰 1명이 멈춤 한 번에 해로운 사본이 계속 켜지는 결함(끊김 1 → 68) 등을 찾아 고침(다시 리뷰하지 않음). 로컬: `8c2ee1e`에서 결정적 689개 중 688 통과, 실패 1개는 `1c31ca6`에서 고쳐 `repeat` 관련 38개 전부 통과(전체는 다시 돌리지 않음), 실시간 21/21, 새니타이저 2종 각 15개 보고 0. CI: 128 브릿지 벤치가 두 플랫폼에서 F(BL-002), 나머지 진행 중 |
| run-20261228-0357 | `4ad53af` → `7126e30` + 문서 | 정상 획득·해제 | BL-050 | BL-049 완료(CI 2개 전체 성공). 재전송이 닿지 않는 회선에서 잃은 소리를 되살리는 옵션 `repeatAfter`(기본 꺼짐)를 추가: 블록마다 사본을 한 번 더 보낸다. 128에서 1 % 손실의 잃은 블록 42 → 0, 5 %는 181 → 11, 지연 그대로, 보내는 양 2배(가상). 독립 리뷰 1명이 끊긴 뒤 지연이 최대 21 ms 남는 결함 등을 찾아 고침(다시 리뷰하지 않음). 새 시험이 MSVC에서 한 번 컴파일 실패(고침). Linux bridge 벤치 1건 F(BL-002). CI 2개 진행 중 |
| run-20261228-0257 | `70337f2` → `1a21fb4` + 문서 | 정상 획득·해제 | BL-049 | BL-048 완료(CI 3개 전체 성공). 여러 명의 합이 출력 천장을 넘으면 파형이 잘려 찌그러지는데 어떤 지표에도 나타나지 않던 빈틈을 찾음(가상: 피크 0.45인 3명이면 7 dB 초과). 앱과 도구에 알리고, 지연 없이 크기를 줄이는 옵션 `limiter`(기본 꺼짐)를 추가. 합주 신호의 찌그러짐 −21 → −31~−33 dB. 독립 리뷰 1명이 영구히 조금 줄어 있는 결함 등을 찾아 고침(다시 리뷰하지 않음). 로컬 결정적 645/645, 실시간 21/21. CI 2개 진행 중 |
| run-20261228-0158 | `ed0b417` → `6c66e9a` + 문서 | 정상 획득·해제 | BL-048 마무리 | 리뷰되지 않았던 마지막 한도 고침을 검토하고 결정적 재현 시험을 붙임(결함 없음). "상대 블록이 더 크면 결함이 남는다"는 의심을 확인해 기각: 되풀이되는 끊김이 없어 엔진 코드를 바꾸지 않음(가상). 3–4명과 스테레오의 200–300초 합주도 한 번씩 봄(장애가 이어지는 구간만, 잠김 0, 가짜 끊김 0). 로컬 결정적 641/641. 단일 에이전트. CI 2개 진행 중 |
| run-20261227-2157 | `c0e831f` → `891f9d0` + 문서 | 정상 획득·해제 | BL-048 | BL-047 완료(CI 2개 전체 성공). 드물게 흔들리는 20분 합주를 처음 시험(`session-*`): 후보 구성에서 잠김 0, 지연은 쌓이지 않고 장애 뒤 돌아옴(가상). 그 과정에서 상대 장치의 25–35 ms 멈춤 뒤 리드를 다 쓴 채 이어져 짧은 끊김이 되풀이되는 결함을 찾아 고침(`adapt`를 켠 구성만, 5분 비교 128: 63 → 49회, 64: 86 → 57회). 네 번 고쳐 만든 결과다: 회귀가 2건, 독립 리뷰 1명(세 번)이 3건을 찾음. 가장 나쁜 것은 천천히 따라오는 회선에서 영구 지연 3–10 ms. 마지막 한도 고침은 리뷰하지 않음. CI 2개 진행 중 |
| run-20261227-1957 | `f897f85` → `fb7c4e5` + 문서 | 정상 획득·해제 | BL-047 | BL-046의 CI 2개 전체 성공 반영(완료). 끊기지 않고 넘긴 멈춤 한 번이 256에서 약 27 ms를 영구히 남기던 것을 재현하고, `adapt`와 유지를 함께 켠 구성에서 160초 뒤 돌려주게 함(48.9 → 25.5 ms, 가상). 유지만 켠 구성에도 넣어 봤으나 무음이 늘어 제외(D-098). 독립 리뷰 1명이 쓰이는 여유를 돌려주는 결함(끊김 0 → 3)을 찾아 고침(다시 리뷰하지 않음). 대가: 3–5분마다 멈추는 회선에서 짧은 끊김이 조금 늚. CI 2개 진행 중: Windows bridge 성공 |
| run-20261227-1757 | `1b45138` → `73680d0` + 문서 | 정상 획득·해제 | BL-046 | BL-044·BL-045 완료(CI). 4명에게 여러 장애를 동시에 넣는 시험 추가: 후보 조합은 잠김 0, 한 명의 장애가 번지지 않음, 기본값은 대부분 잠김(가상). 지연을 빼는 중에 상대가 끊기면 최대 약 16 ms가 영구히 남는 결함을 찾아 유지를 켠 구성에서 고침. 처음에는 기본값에도 적용했으나 독립 리뷰 1명이 잠김이 느는 조건(3 → 20)을 찾아 기본값은 그대로 두고 APR-011로 요청. 바꾼 뒤에는 다시 리뷰하지 않음(대신 기본값 12개 조건의 표본이 전과 같음을 확인). BL-047 추가. CI 2개 진행 중 |
| run-20261227-1657 | `e37e201` → `f1f3cbc` + 문서 | 정상 획득·해제 | BL-045 | BL-044의 Windows 전체 성공 반영. 정밀 대기·1 ms 타이머·MMCSS가 시험 도구에만 있고 앱 안내에 없던 빈틈을 `EngineHost`로 메움. 엔진 코드와 소리는 그대로. 로컬 결정적 623/623, 실시간 21/21. Windows 값은 아직 없음(msvc 진행 중). bridge 벤치 2건 F(BL-002). 단일 에이전트(Level 2, 독립 리뷰 없음) |
| run-20261227-1557 | `7fbc723` → `a66e9a7` + 문서 | 정상 획득·해제 | BL-044 | BL-043 완료(Windows 성공. Linux는 build-test가 60분 제한에 걸려, 둘로 나눈 새 실행에서 성공). 지연을 빼는 동안 여유 보고가 최대 21 ms 낮게, 권장 버퍼가 최대 4블록 크게 나오던 측정 결함을 고침(가상). 소리는 그대로(시험 77개 출력 동일). 로컬 결정적 623/623, 실시간 19/19. 단일 에이전트(Level 2, 독립 리뷰 없음). CI 2개 진행 중 |
| run-20261227-1257 | `68d05e5` → `b3768f3` + 문서 | 정상 획득·해제 | BL-043 | APR-010의 CI 2개 전체 성공 반영. 상대가 다시 시작할 때 형식이 유실되면 줄어든 여유를 새 목표로 삼던 결함을 고침(가상: 128에서 1분 뒤 4.0 → 9.3 ms, 유실 없는 재시작은 그대로). 독립 리뷰 1명의 지적 5건 처리. 나타나는 조건이 좁고 Stability는 약 110초 걸림. 새 시험이 MSVC에서 컴파일되지 않아 1회 실패, 고쳐 다시 시작. 측정 결함 BL-044 발견 |
| run-20261227-1044(대화형) | `646d9be` → `b15db62` + 문서 | 정상 획득·해제 | APR-010 | 사용자의 조건부 승인을 기록하고 구현. 장치를 열 때 필요한 만큼만 리드를 늘림(가상: 빠진 소리 50 / 33 / 1.7 % → 0). 64·128·256 버퍼는 모든 표본이 전과 같음(예외: 블록 64·버퍼 256·96 kHz +0.67 ms). 독립 리뷰 1명이 DAW가 최대 블록만 크게 알릴 때의 불필요한 지연과 거부 등 6건을 찾아 고침(다시 리뷰하지 않음). 전체 회귀가 1건을 더 찾음. BL-042 CI 2개 전체 성공 반영. CI 2개 진행 중 |
| run-20261227-0857 | `f513900` → `1dd7985` + 문서 | 정상 획득·해제 | BL-042 | 앞 작업의 CI 2개 전체 성공 반영. BL-013 C4의 의심 2건을 재현: 상대가 곧바로 다시 시작하면 여유와 권장 버퍼가 틀리던 결함(128: 권장 9 → 3블록, 가상)과 재생 통계가 비던 결함을 기본 경로에서 수정. 독립 리뷰 1명: 소리 결함 없음, 통계 수정의 누락과 시험의 약점을 찾아 고침(다시 리뷰하지 않음). 최종 코드 로컬 결정적 589/589, 실시간 18/18. 새니타이저는 리뷰 전 코드로 15개, 보고 0. 여유가 실제로 줄어든 채 남는 조건은 미해결(BL-043, 다음 작업). CI 2개 진행 중: 양쪽 bridge 성공 |
| run-20261227-0757 | `f7ef9f1` → `0ae0df5` + 문서 | 정상 획득·해제 | BL-038 재분류 | 앞 작업의 CI 반영: BL-041 Windows 전체 성공, BL-038 Linux는 새니타이저 10개까지 성공하고 128 브릿지 벤치 1건 F(BL-002). 남은 끊김이 상대의 큰 콜백이 아니라 듣는 쪽의 리드 부족 때문임을 나눠 재서 확인(가상): 필요한 리드에서 77 → 14, `adapt`와 유지로 0. 새 제어 규칙은 만들지 않음. 엔진 변경 없음, 시험 2개 추가. 단일 에이전트(Level 2, 독립 리뷰 없음) |
| run-20261227-0657 | `93c8954` → `6901430` + 문서 | 정상 획득·해제 | BL-041(자율 부분) | 앞 작업의 CI 반영: Windows 전체 성공, Linux는 128 브릿지 언더런 1건 F(BL-002). 내 장치의 콜백이 리드보다 길면 소리가 빠지는 조건을 식 하나로 설명하고(가상), 상태 요약과 시험 도구가 필요한 리드를 알리게 함. 10 ms 장치(480·441)도 기본값에서 0.3–1.7 % 빠지는 것을 새로 확인. 소리 경로는 그대로. 시험 4개 추가. 단일 에이전트(Level 2, 독립 리뷰 없음). APR-010 요청. Windows CI 진행 중, 새 코드의 Linux CI는 앞 실행이 끝나지 않아 시작하지 않음 |
| run-20261227-0457 | `0c8c6d3` → `274ff87` + 문서 | 정상 획득·해제 | BL-038 일부 | 앞 작업의 CI 2개 전체 성공 반영(BL-040·BL-023 자율 부분 완료). 상대의 큰 콜백(10 ms)과 44.1 kHz에서 시계 차이만으로 몇 분 안에 잠기던 기본 경로의 결함 수정(가상, 12개 조건 잠김 5 → 0). 독립 리뷰 1명이 첫 수정이 필요 없는 지연 4–17 ms를 영구히 남기는 것을 찾아, 더 작은 수정으로 바꿈(다시 리뷰하지 않음). 그 대신 흔들리는 회선의 끊김은 조금만 줄었다. 시험 도구가 시계가 빠른 참가자를 늦게 깨우던 오류 수정. 시험 3개 추가. BL-041(P0) 발견. CI 2개 진행 중 |
| run-20261227-0257 | `5dab071` → `f69a06c`, `91a381c` + 문서 | 정상 획득·해제 | BL-040 | 수신 대기열이 넘치면 이미 온 소리 10–12블록을 모두 버리던 결함 수정(기본 경로). 가상 시험에서 기본값은 한 번 넘치면 잠겼고 이제 끊김 0. 흔들리는 회선 12개 실행의 끊김 11 → 4(남은 것은 실제 데이터 부족). 독립 리뷰 1명이 회귀 1건을 찾아 고침(다시 리뷰하지 않음). 시험 7개 추가, 1개의 비교 기준을 바로잡음. 대가: 심하게 나쁜 회선에서 지연 약 7 ms 증가. 앞 CI: Linux 전체 성공, Windows는 시간 제한으로 취소 |
| run-20261227-0157 | `2b3d5ec` → `8e13a87` + 문서 | 정상 획득·해제 | BL-023 상태 요약 | 앞 작업의 CI 2개 전체 성공 반영(Linux 52034825923, Windows 52038811114). BL-032·BL-007 완료. 앱이 한 번에 읽는 상태와 할 일(`summary()`), 드라이버 멈춤을 결함과 구분하는 `notResponding`, 엔진 사용 순서 문서. 소리는 표본 단위로 같음(시험 6종 비교). 시험 9개 추가. 새 시험의 첫 판 실패 원인: 엔진 1건(결함 뒤 이유가 `none`으로 나옴, 고침), 시험 설정 3건. 단일 에이전트(Level 2, 독립 리뷰 없음) |
| run-20261227-0057 | `2181f3e` → `912150a` + 문서 | 정상 획득·해제 | BL-039, BL-023 제안 | 앞 작업의 CI 2개 전체 성공 반영(Linux 52024532475, Windows 52031499251). 손실 보완 소리가 직전에 들은 소리보다 커질 수 있던 결함(64 블록 최대 1.026배, 합성음)을 옵션 `conceal`에서 수정. 옵션 전체를 분류하고 제품 후보를 제안(`docs/OPTIONS_BL023.md`, 기본값은 그대로). 장애와 장치 정지를 함께 넣은 가상 시험에서 지금 기본값은 12/12 잠김, 후보 0/12. 새 시험의 첫 판은 측정 방법의 잘못 2건으로 실패해 고침. 시험 4개 추가. 단일 에이전트(Level 2, 독립 리뷰 없음). Windows CI 진행 중, Linux는 앞 실행이 끝난 뒤 시작 |
| run-20261226-2357 | `726ff9c` → `e8a87e7` + 문서 | 정상 획득·해제 | BL-032 형식, BL-007 | 앞 작업의 Windows CI 전체 성공 반영. 접속할 때 패킷 하나가 유실되면 상대가 끝까지 들리지 않던 결함(가상: 3초 넘게 무음 → 104 ms에 들림), 같은 형식이 다시 오면 끊기던 결함을 기본 경로에서 수정. 새 스트림의 시작 횟수에 한도. 독립 리뷰 1명: 엔진에 심각한 결함 없음, 새 시험의 결함 2건을 찾아 고침. CI 벤치 기본 묶음 단축 |
| run-20261226-2257 | `dd31df7` → `bddeba1` + 문서 | 정상 획득·해제 | BL-032 나머지, BL-006 | 앞 작업의 CI 2개 전체 성공 반영(BL-017·018). 상대가 보낸 비정상 메시지로 프로세스가 죽거나, 모든 수신이 멈추거나, 송신이 165배로 늘던 결함 등 6건을 기본 경로에서 수정. 독립 리뷰 1명이 가장 심각한 1건을 찾고, 첫 재전송 한도가 옛 설정의 정상 요청을 막는 것도 찾아 128개로 고침. 시험 4개 추가. 문서의 시험 개수·상태 정리. CI 2개 진행 중 |
| run-20261226-2157 | `e189d71` → `15a7d6b` + 문서 | 정상 획득·해제 | BL-018 | 앞 작업의 Windows CI 전체 성공 반영. SYNCROOM과 JamRoom을 같은 외부 녹음으로 비교하는 절차와 분석 도구. 가상 장치에서 엔진 자체의 왕복 측정과 0.02 ms 안에서 일치. 시험 1개 추가, 1개 확장. 단일 에이전트(Level 2, 독립 리뷰 없음). 실제 장치·SYNCROOM으로는 하지 않음 |
| run-20261226-2057 | `53fd4ab` → `ac0a27c` + 문서 | 정상 획득·해제 | BL-017 | 앞 작업의 Windows CI 전체 성공 반영. 실제 DAW 시험의 결과를 로그 한 파일로 모음: 단계별 집계, DAW가 플러그인을 부른 크기와 간격, Ctrl+C로 끝내도 남는 요약. 화면이 멈춰도 본체가 멈추지 않게 함. 실제 DAW에서는 실행하지 않음 |
| run-20261226-1957 | `d024bac` → `97c4072` + 문서 | 정상 획득·해제 | BL-017 | BL-033의 Windows CI 전체 성공 반영. 앞 Linux CI의 TSan이 120분 제한에 걸려(523/544, 경합 0) 5분할로 바꿈. 두 컴퓨터 사이의 전체 지연을 실제 출력에서 재는 도구와 케이블 측정 방법(가상 시간에서 0.001 ms까지 맞음, 실제 장치 미검증). 도중에 시험이 실패한 상태로 한 번 커밋했다가(`533c454`) 바로 고침(`60f72b4`). 단일 에이전트(Level 2, 독립 리뷰 없음). 시험 3개 추가. CI 2개 진행 중 |
| run-20261226-1857 | `c51709a` → `f9f75a4` + 문서 | 정상 획득·해제 | BL-033 | BL-037의 Windows CI 전체 성공 반영, Linux는 TSan만 남음. 상대가 보낸 작은 블록이 보완의 검색을 늘려 장치 콜백을 붙잡을 수 있던 문제를 옵션 `conceal`에서 해결(상대 한 명 618 → 51 µs, 64 콜백, 로컬). 독립 리뷰 1명: 치명적 결함 없음, 이음 시간 1건 수정과 시험 보강, BL-039 등록. 시험 1개 추가. Windows CI 진행 중, Linux CI는 다음 실행에서 시작 |
| run-20261226-1657 | `3c05276` → `b68034d` + 문서 | 정상 획득·해제 | BL-037 | 앞 실행의 CI 2개 반영(시험·새니타이저 전부 성공, 128 브릿지 벤치 각 1건 F). 네트워크 블록 길이가 다른 상대를 개수로 세던 기본 경로의 결함 수정: 64 블록을 큰 콜백으로 보내는 상대가 256·128 쪽에서 들리지 않던 문제, 256을 쓰는 상대를 64로 들을 때의 끊김(8 → 0, 가상), 재전송 시점. 독립 리뷰 1명이 시작 때의 흔들림이 지연 2.7 ms로 남는 것을 찾아 수정. 시험 10개 추가. 로컬 실시간 14/14, 새니타이저(관련 7개씩) 보고 0. CI 2개 진행 중 |
| run-20261226-1557 | `5c7265f` → `68a655d` + 문서 | 정상 획득·해제 | BL-036 | `17e6719`의 CI 시작과 반영(Windows 전부 성공, Linux는 BL-002 벤치 F). BL-034·035 완료 처리. 88.2 kHz 이상 상대의 들리지 않는 고음이 다른 소리로 들리던 문제를 `sinc=1`에서 해결(0 → −65 dB, 가상). 기본값에는 남아 있음(BL-104). 독립 리뷰 1명의 낮은 등급 지적 4건 반영. 시험 6개 추가. CI 2개 진행 중 |
| run-20261226-0955(대화형) | `e4ae97f` → `17e6719` + 문서 | 정상 획득·해제 | APR-008, APR-009 검토, BL-038 | 모드 5를 기본값으로. 모든 옵션과의 상호작용 시험 추가. 독립 리뷰 1명이 불규칙한 회선에서 더 끊기는 결함 등을 찾아 수정(첫 수정은 지연을 늘려 폐기, 두 번째가 만든 회귀 6건도 수정). 정지 정책 비교. 최종 코드 비교는 구분하지 못함. BL-038은 설계 2명·검토 1명, 기본 경로에서는 줄이지 않기로 결정하고 실측으로 이관. 검토 중 기본 경로 결함 1건 수정. CI 디스패치는 사용자 지시에 따른 검증으로 워크플로마다 한도(2회)를 1회 넘음 |
| run-20261226-0857 | `55fdbd1` → `d75c983` + 문서 | 정상 획득·해제 | BL-035 | 앞 실행의 CI 2개 전부 성공 반영, `b640865` 기준선 승격. 48 kHz 쪽이 88.2·96·192 kHz 상대를 전혀 듣지 못하던 기본 경로의 결함 수정(가상). 48 kHz끼리의 출력은 표본까지 같음. 독립 리뷰 1명이 짧은 블록의 상대가 여전히 들리지 않는 경우를 찾아 수정. 시험 2개 추가, 건너뛰던 단위 시험을 실패로 바꿈. CI 2개 진행 중 |
| run-20261226-0757 | `a147969` → `5840b44` + 문서 | 정상 획득·해제 | BL-034 | 앞 실행의 Windows CI 전부 성공 반영. 44.1 kHz 상대의 소리에 나던 틱을 기본 경로에서 수정(꺾임 155 → 1.3배, 가상). 독립 리뷰 1명이 첫 수정이 고음에서 더 나쁜 것을 찾아 다시 설계. 시험 2개 추가. 하트비트 도구가 스테이징된 파일까지 커밋하던 문제 수정. CI 2개 진행 중 |
| run-20261226-0557 | `0dc5b12` → `b640865` + CI·문서 | 정상 획득·해제 | BL-016 | 시계가 다른 두 장치 사이에서 줄던 고음을 보존하는 리샘플러(기본 꺼짐, 고음 편차 3.37 → 0.36 dB, 지연 +0.15 ms, 가상). 큐의 결정은 끈 것과 같음. 독립 리뷰 1명의 결함 2건 수정. 시험 23개 추가. 44.1 kHz 상대의 틱을 기본 경로에서 발견(BL-034). CI 2개 진행 중 |
| run-20261226-0457 | `2c9bf02` → `abd2d76` + 문서 | 정상 획득·해제 | BL-015, BL-032 | 끝에서 끝까지 스테레오(보내는 사람이 고름, 기본 모노). 모노 경로는 표본 단위로 같고, 스테레오는 모든 장애에서 모노와 같은 시점에 움직인다. 독립 리뷰 1명이 이전부터의 결함(상대의 형식 메시지 하나로 프로세스가 죽음)을 재현해 수정. 시험 22개 추가. Windows 벤치 1회차 8/8, 2회차 4/8(BL-002 분류). Linux CI는 앞 실행이 끝난 뒤 시작 |
| run-20261226-0357 | `f00964f` → `68b40a2` + 문서 | 정상 획득·해제 | BL-025 | 앞 실행의 CI 반영(Windows 전부 성공, Linux는 새니타이저까지 성공하고 BL-002 벤치 1건만 F). 합주 품질 평가 B를 벤치와 두 컴퓨터 도구의 같은 출력으로 만듦(보고 전용, 엔진·판정 변경 없음). 기본값에서 잃은 블록마다 시작과 끝에 틱이 나는 것을 수치로 확인(`conceal`은 0). 시험 6개 추가. CI 2개 진행 중 |
| run-20261226-0257 | `f77a0f6` → `23af92f` + 문서 | 정상 획득·해제 | BL-022 | DAW·플러그인·본체·엔진을 함께 돌리는 가상 시간 시험을 만들고 기본 경로의 브릿지 결함 3건을 고침(새 세션에 예전 블록 크기가 남음, 밀려난 플러그인이 닫히면 새 플러그인이 계속 무음, 동시에 켜면 주인이 둘). 뒤의 둘은 독립 리뷰가 발견. 앞 실행의 CI에서 Windows 4명 600 s F(BL-028 분류). Windows CI 진행 중 |
| run-20261226-0057 | `3ab5488` → `ef18bcb` + 문서 | 정상 획득·해제 | BL-022 | 앞 실행의 CI 반영(Windows 6명만 F, Linux F). Linux 실패에서 실제 결함(닫힌 동안 쌓인 패킷이 새 스트림을 끊고 잠금)을 찾아 기본 경로에서 수정. 내 장치가 30–300 ms 멈춘 뒤 옛 소리·잠김이 생기는 문제를 `skipStall`(기본 꺼짐)로 해결. 독립 리뷰 3명. 첫 리뷰가 앞의 두 설계를 재현으로 깨서 세 번째 설계로 확정했다. 시험 30개 추가. CI 2개 진행 중 |
| run-20261225-2357 | `c6a578d` → `fd0dca0` + 문서 | 정상 획득·해제 | BL-022 | 앞 실행의 CI 반영(Windows 전부 성공, Linux 실시간 1건은 시험의 시점 경합이라 수정). 버퍼를 줄여 다시 열면 예전 마감을 쓰던 기본 경로 결함 수정. 독립 리뷰 1명이 드라이버 멈춤 뒤 옛 소리가 나오는 이전부터의 결함을 발견, 기본 꺼짐 옵션으로 막고 APR-009 등록. 시험 15개 추가 |
| run-20261225-2257 | `765a7bf` → `04cd87b` + CI·문서 | 정상 획득·해제 | BL-024 | 앞 실행의 CI 실패 분류(Windows 포트 결함 수정, TSan·ASIO 시간 초과). 여러 장애를 동시에 넣는 시험 16개. 로그 출력이 막히면 수신이 영원히 멈추는 결함을 찾아 고침. 독립 리뷰 1명이 순서 바뀜이 일어나지 않던 시험을 찾아 수정. CI 2개 진행 중 |
| run-20261225-2157 | `3e6fbbb` → `433d291` + 문서 | 정상 획득·해제 | BL-017 | 두 컴퓨터가 UDP로 합주하고 각자 로그를 남기는 도구(`p2win pair`)와 안내. BL-024보다 먼저 한 이유: APR-007·008과 BL-013·029의 판단에 실제 두 컴퓨터의 근거가 필요한데 도구가 없었다. 독립 리뷰 1명의 지적 19건 수정. 시계 차이를 흉내 낸 실시간 비교에서 기본값의 잠김 3회, 모드 5는 0회. 실제 두 컴퓨터 시험은 하지 않음. CI 진행 중 |
| run-20261225-1957 | `4dfab6b` → `1ff4094` + 문서 | 정상 획득·해제 | BL-004 | 앞 후보의 Linux CI 성공 반영. 두 컴퓨터의 시계 차이만으로 기본값이 몇 분 뒤 끊기고 잠기는 결함을 재현하고, 여유를 재서 채우는 모드 5(기본 꺼짐)로 해결(가상). 독립 리뷰 1명의 결함 2건을 재현 뒤 수정. 시험 8개 추가. APR-008 등록. Linux 새니타이저 진행 중 |
| run-20261225-1757 | `619d192` → `456e2ab` + 문서 | 정상 획득·해제 | BL-013 C4 재전송 대기 | Stability의 여유를 잃은 블록의 재전송에도 씀(기본 꺼짐). 왕복 10 ms에서 손실 256 97 → 6블록(가상). 독립 리뷰 1명이 작업자 정지 때 출력이 잠기는 결함을 찾아 재현 뒤 수정. 시험 9개 추가. 앞 후보의 CI 반영(Windows multi F, 승격 안 함) |
| run-20261225-1657 | `00ba786` → `ba0c978` + 문서 | 정상 획득·해제 | BL-013 C4 | 앞 후보의 Linux CI 반영(128 브릿지만 F, BL-002), `1b20a70` 기준선 승격. 지연 예산만 다른 정책 모드 3종과 실행 중 전환(기본 꺼짐). 독립 리뷰 1명이 `low`의 끝없는 되풀이(10초 중 최대 1.3초 끊김)를 찾아 재현 뒤 수정. 시험 15개 추가. CI 2개 진행 중 |
| run-20261225-1457 | `d4f1d9a` → `1b20a70` + CI·문서 | 정상 획득·해제 | BL-011 | 앞 후보의 CI 반영(Windows 6명만 F, Linux TSan 시간 초과). 기본 점유 보정이 새 장애 없이 끊는 결함을 재현하고, 필터 지연을 상쇄하는 목표 기반 보정(`occ=4`, 기본 꺼짐)으로 해결. 독립 리뷰 1명의 결함 2건 수정, 음질 기준 불합격을 변화율로 해결. 시험 10개 추가. APR-007 등록. Linux CI 진행 중 |
| run-20261225-1257 | `9f23c6f` → `1c9f1ab` + 문서 | 정상 획득·해제 | BL-031 | 앞 후보의 CI 2개 반영(Linux 전부 성공, Windows 6명 3/3 회복), `3ec9297` 기준선 승격. 들어오다 회선이 멈춘 참가자의 지연이 몇 분 남던 결함을 기본 경로에서 수정(256에서 최대 62.7 → 25.3 ms, 가상). 독립 리뷰 1명이 첫 규칙의 결함(끊김 0 → 278회)을 찾아 재설계, 2차 검토에서 관찰 시간 상한 추가. 시험 5개 추가. CI 2개 진행 중 |
| run-20261225-1157 | `9593f44` → `96f627e` + 문서 | 정상 획득·해제 | BL-014 드럼·심벌 | 실제에 가까운 드럼 신호로 재니 보완이 0보다 나쁜 경우가 많았다(72개 판정 중 34개 실패). 되풀이되는 부분만 이어 해결(기본 꺼짐). 독립 리뷰 1명이 크기 상한 위반을 찾아 재현 뒤 수정. 하이햇·라이드 오차와 청취는 남음. Windows CI 진행 중, Linux는 앞 CI가 끝난 뒤 시작 |
| run-20261225-0627(대화형) | `036f65e` → `3ec9297` + 문서 | 정상 획득·해제 | APR-006, BL-013 C2, BL-010 R2, BL-030 | 조건부 승인 기록. 2인 끊김의 시작을 최대 10 ms 보완 소리로 이음. 늦은 만큼만 늘리는 여유와 통합 복구(기본 꺼짐). 큰 콜백의 상대가 들리지 않던 결함을 기본 경로에서 수정. 독립 리뷰 2건(3명, 2명)의 결함을 재현 뒤 수정. `8bc3099` 기준선 승격. BL-031 등록. 앞 후보의 CI 실패 2건(시간 제한, 시험 컴파일) 수정. CI 2개 진행 중 |
| run-20261225-0535 | `a4a3196` → `ae79009` + 문서 | 정상 획득·해제 | BL-014 첫 단계 | APR-005의 Windows CI 전부 성공, Linux는 128 브릿지 F(BL-002) 반영. 잃은 블록과 끊김을 메우는 보완 단계(기본 꺼짐). 독립 리뷰 1명이 결함 4건(NaN 번짐으로 출력 잠김, 재동기 끝의 빈 구간 누락, 블록 크기 혼합, 끊김 기록 누락)을 찾아 재현 뒤 수정. 시험 26개 추가. APR-006 등록. CI 진행 중 |
| run-20261225-0451(대화형) | `4f67e7a` → `8bc3099` + 문서 | 정상 획득·해제 | APR-005 | 승인 기록과 기본값 전환. 헛된 재전송을 재서(왕복이 여유보다 길면 전부 헛수고) 도움이 될 때만 요청하게 함. 0으로 채운 블록을 원본 재생과 구분하고 도구 판정에 반영. 독립 리뷰 1명이 학습값 고착 등 결함을 찾아 재현 뒤 수정. 시험 13개 추가. BL-013 C1 CI 양 OS 성공. CI 2개 진행 중 |
| run-20261225-0357 | `9f81d31` → `aac5cb0` + 문서 | 정상 획득·해제 | BL-028, BL-013 C1 | BL-029 양 OS CI 전부 성공 반영(완료). BL-028은 콜백 마감 초과로 분류(잠긴 두 명만 처리 시간이 마감을 넘음, 결정적 재현, `steadyRefill`과 무관)하고 `4cb0ec4`를 기준선으로 승격. C1 여유 계측과 권장 버퍼(동작 불변): 실제 끊김과 165/166 일치, 권장 버퍼에서 끊김 0. 시험 12개 추가. CI 진행 중 |
| run-20261225-0157 | `68cee36` → `a3c44a7` + 문서 | 정상 획득·해제 | BL-029 | 앞 후보의 Windows CI 전부 성공, Linux는 128 브릿지 F(BL-002) 1건 반영, BL-010 R1 완료. BL-028 재시험 2/2 통과(원인 미확정). 손실마다 끊기던 원인(재생 시점이 지나도 재전송을 기다림)을 `aooResendLimit=-2`로 해결(기본 꺼짐), 시험 13개, 독립 리뷰 1명(기능 결함 없음, 주석·시험 지적 반영). APR-005 등록. CI 2개 진행 중 |
| run-20261225-0057 | `c527cec` → `4cb0ec4` + 문서·CI 필터 | 정상 획득·해제 | BL-010 R1 | 앞 후보 CI 2개 전부 성공 반영(Windows 4명 600 s 통과, BL-028은 1회 실패·1회 통과로 미확정). 끊김 기록, 장애 주입 시험 12개, 유지를 켰을 때 밀린 데이터의 이른 폐기, 종료 이유 수정. 독립 리뷰 1명이 심각한 결함 1건(큰 송신 콜백에서 복귀 불가)을 찾아 수정. BL-029 등록. CI 2개 진행 중, Linux 128 브릿지 F(BL-002) |
| run-20261225-0043(대화형) | `b7489c4` → 문서 커밋 | 정상 획득·해제 | 전략 V3 우선순위 조정 | 예방과 복구의 책임 분리와 기존 옵션 정리(목표 구조 3.2–3.3), BL-010을 P0로 상향(R1·R2), BL-028 등록, 짧은 끊김과 지속 무음의 기록 구분, 결정적 시험 우선 규칙. 엔진·기본값·안전 계약·합격 기준 변경 없음. CI는 시작하지 않음(51695012338·51695015488 보호) |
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
