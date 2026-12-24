# ROADMAP.md — 단계 이력과 앞으로의 단계

목표: 2인 실합주에서 SYNCROOM급 이상의 체감 지연과 끊김 없는 안정성을 갖는 엔진. 그다음 6인 이상으로 확장한다. 원칙은 `CLAUDE.md` 1절에 있다.

## 1. 완료 단계

| 단계 | 내용 | 브랜치 / 기록 | 상태 |
|---|---|---|---|
| 4.5.3–4.5.4 | Audio Core(개인 믹스, 천장, Recover/Stop), DeviceSession, 입력 경로, 송신 경로, 양방향, 결함 수정, 측정 체계 | `main`(초기 반입 `c3e4a33`), `docs/ARCHITECTURE.md` | 승인 |
| 4.5.5b–c | TX/RX 작업자 분리, 장치 타임라인, P2 엔진 코어, JUCE WASAPI 어댑터 | `main` | 승인 |
| 엔진 분리 | 공개 저장소, GPL-3.0-or-later, 의존성 고정(SonoBus `35f1062`) | `main`, `docs/LICENSING.md` | 승인 |
| 4.5.5d | 다중 참가자(최대 8 슬롯), 개인 믹스 | `research/stage455d-multipeer`, `docs/MULTIPEER.md` | 승인 |
| 4.5.5e | 참가자별 스트림 복구, 재동기, 선택적 은닉 | `research/stage455e-recovery`, `docs/RECOVERY_455E.md` | 승인 |
| 4.5.5f / f.1 / f.2 | 클록 모델, 점유 가드, 송신 일정(`txQuantum`), 재고정 진단 | `research/stage455f*`, `docs/CLOCK_455F.md`, `STABILIZATION_455F1.md`, `DIAGNOSIS_455F2.md` | 승인 |
| 4.5.5h | 공식 AOO 비교: 제품은 기존 AOO 유지 | `research/stage455h-aoo`, `docs/AOO_COMPARE_455H.md` | 승인 |
| 4.5.5i | ASIO First: ASIO 활성 빌드 CI, 64/128/256 지연 분해, 권장 조합 | `research/stage455i-asio`, `docs/ASIO_FIRST_455I.md` | 승인(실제 ASIO 미검증 유지) |
| 4.5.5j | DAW Native: 공유 메모리 PCM 브릿지, VST3 플러그인, pluginval | `research/stage455j-daw` `7f920ee`, `docs/VST3_BRIDGE_IO.md` | 승인(저지연 안정화·실제 DAW·ASIO 미검증 유지) |
| 4.5.5j.1 | 브릿지 안정화: DAW 시각 축 옵션, 마감 초과 판정, Recover 시각 계측, 기상 방식 비교(poll/event/hybrid), 30 s/120 s 벤치, 스테레오 설계 | `research/stage455j1-bridge` `76248c2` | 종료 보고 완료, 승인 대기(`STATUS.md` APR-001) |
| 자율 체계 | 이 관리 문서 | `research/autonomous-audio` | 준비 완료 |

## 2. 앞으로의 단계

### Phase A — 안정화 (자율 가능 범위 중심)
실합주를 막는 문제부터 다룬다. 동작 변경은 "일반 버그 수정" 조건(`AUTONOMY.md` 5절)을 충족할 때만 자율로 한다.

- A1. **120 s 단방향 무음 원인 확정**(128·64, direct와 bridge 공통). 진단·계측·결정적 재현 → 원인이 버그면 수정. 백로그 `BL-001`.
- A2. 64 프레임 브릿지 언더런 분석(본체 깨어남 분포, Windows). `BL-002`.
- A3. 실시간 측정 신뢰도: 벤치 판정에 무음 구간 길이, 첫 무음 시각, 원인 분류를 추가한다. `BL-003`.
- A4. 128 장시간 지연 성장(600 s 6.8 ms)과 a→b 지연 감소 현상의 원인. `BL-004`.
- A5. Recover 3.2 s 지연 재현 시도(계측 유지, 재현 시 원인 분리). `BL-005`.

완료 기준: 2인 128 120 s가 Linux·Windows CI에서 연속 통과, 64 브릿지 언더런 원인 분류, 256 기준선 회귀 없음.

### Phase B — 사용자 장비 검증 (사용자 수행, 자율 준비만)
- B1. 실제 ASIO 드라이버 시험(`docs/ASIO_TEST_GUIDE_KO.md` A1–A6).
- B2. 실제 DAW에서 VST3 Bridge(`docs/DAW_TEST_GUIDE_KO.md`). 이벤트 기상 신호 비용, 가변 블록, 정지·재개.
- B3. 실제 네트워크 2인.
사용자가 PC 없이 클라우드로만 일하는 동안은 막혀 있다. 자율 실행은 가이드와 도구 정비만 한다.

### Phase C — 엔진 개선 (승인 필요)
- C1. 리드의 시간 단위 지정과 AOO 버퍼 프레임 단위 지정(4.5.5i 2절 A/C).
- C2. 128 기본값 전환 여부(Phase A·B 결과 필요).
- C3. 이벤트 기상의 기본값 채택 여부(B2 결과 필요).
- C4. 적응형 버퍼(이중 버퍼링 해소 포함).
- C5. 스테레오 네트워크 S1–S5(`docs/STEREO_NETWORK_PLAN.md`).
- C6. 리샘플러 교체(큐빅 이상), 44.1 kHz 지원.
- C7. 공식 AOO 전환 재검토(4.5.5h 근거 갱신 시).

### Phase D — 확장 (승인 필요)
- D1. 6인 이상 장시간 안정성(Windows 4명 장시간 미통과 해소 포함).
- D2. 관측 기반 송신 양자화(가변 콜백, `DIAGNOSIS_455F2.md`).
- D3. 제품 통합 경계 정리(엔진 API 안정화, 버전 정책). 비공개 앱 쪽 작업은 이 저장소 범위가 아니다.
