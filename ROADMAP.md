# ROADMAP.md — 단계 이력과 앞으로의 단계

목표: 2인 실합주에서 Yamaha SYNCROOM에 준하거나 더 나은 체감 지연과 끊김 없는 안정성을 갖는 엔진. 그다음 6인 이상으로 확장한다. 원칙은 `CLAUDE.md` 1절에 있다. 순서는 기술적 의존성과 실제 시험 결과에 따라 자율로 조정할 수 있다(`AUTONOMY.md` 1.3). 각 항목의 상세와 상태는 `BACKLOG.md`에 있다.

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
| 4.5.5j.1 | 브릿지 안정화: DAW 시각 축 옵션, 마감 초과 판정, Recover 시각 계측, 기상 방식 비교(poll/event/hybrid), 30 s/120 s 벤치, 스테레오 설계 | `research/stage455j1-bridge` `76248c2` | 승인(64·128 장시간 안정성, 실제 ASIO·DAW 검증 미완료 유지) |
| 자율 체계 | 이 관리 문서 | `research/autonomous-audio` | 준비 완료 |

## 2. 앞으로의 단계

"승인"은 사용자가 지정한 후속 개발 대상이라 자율로 구현할 수 있다는 뜻이다. 다만 새 기능은 기본 꺼짐 옵션으로 넣고, 기본값 변경·안전 계약·대규모 아키텍처 변경은 따로 승인받는다(`AUTONOMY.md` 5절).

| 순서 | 단계 | 내용 | 백로그 | 선행 |
|---|---|---|---|---|
| 1 | **지속적 단방향 무음 해결** | 128 2인 120 s 우선. 수신 처리, 점유 보정, 스트림 재동기, 복구 상태기계의 상호작용 조사. 64는 원인 분리와 확장 검증용 | BL-001, BL-003 | — |
| 2 | 안전한 자동 복구 | 열린 출력 안의 참가자별 복구 개선(전역 잠금 자동 해제 제외) | BL-010 | 1 |
| 3 | 클록 보정 | 장시간 지연 성장, 지연 감소 현상, 점유 보정 재설계 후보 | BL-004, BL-011 | 1 |
| 4 | 중복 버퍼링 최적화 | AOO 수신 버퍼와 FrameQueue 리드의 이중 버퍼링, 리드 시간 단위 | BL-012 | 1, 3 |
| 5 | 적응형 수신 버퍼 | 지터에 따른 버퍼 조정(옵션) | BL-013 | 4 |
| 6 | 패킷 손실 보완 | 은닉 개선(PLC), 손실 시험 | BL-014 | 2 |
| 7 | 네트워크 모노·스테레오 | `docs/STEREO_NETWORK_PLAN.md` S1–S5 | BL-015 | 1 |
| 8 | 고품질 리샘플러 | 선형 대체 후보(옵션), 44.1 kHz | BL-016 | — |
| 9 | 브릿지 저지연 | 64 언더런 분류. 기상 방식의 극단적 최적화는 1번 해결 전까지 하지 않는다 | BL-002 | 1 |
| 10 | 실제 ASIO·DAW·인터넷 시험 준비 | 가이드, 진단 도구, 결과 수집 형식. 시험은 사용자가 수행 | BL-017, BL-201–203 | — |
| 11 | SYNCROOM 비교와 최종 최적화 | 비교 방법과 지표 정의, 실측 뒤 최적화 | BL-018 | 10 |

완료 신호:
- 1번: 2인 128 120 s가 direct·bridge에서 Linux·Windows CI 통과, 256 기준선 회귀 없음.
- 10번: 사용자가 실제 장치로 결과를 보고한 뒤에만 실제 호환성을 주장한다.

승인 대상으로 남는 큰 결정: 128 기본값 전환, 이벤트 기상 기본 채택, 공식 AOO 전환 재검토, 6인 이상 장시간 확장 목표 설정, 엔진 API 안정화(제품 통합).
