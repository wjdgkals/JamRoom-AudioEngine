# CLAUDE.md — JamRoom AudioEngine 작업 지침

이 파일은 이 저장소에서 일하는 모든 에이전트가 가장 먼저 읽는다. 대화형 세션과 예약 실행(자율 개발) 모두에 적용된다.

## 0. 시작 순서

1. **작업 브랜치는 `research/autonomous-audio`다.** 기본 브랜치(`main`)에는 이 관리 문서가 없다. 먼저 `git fetch origin research/autonomous-audio && git checkout -B research/autonomous-audio origin/research/autonomous-audio`를 실행한다.
2. 다음 순서로 읽는다: `CLAUDE.md` → `AUTONOMY.md` → `ROADMAP.md` → `ACCEPTANCE.md` → `STATUS.md` → `BACKLOG.md` → `DECISIONS.md` → `BENCHMARKS.md`.
3. 예약 실행은 `AUTONOMY.md`의 절차를 그대로 따른다: `tools/autonomy/autonomy.sh check` → `acquire` → 작업 → 체크포인트(`heartbeat`) → `release`.
4. 이전 채팅의 기억에 의존하지 않는다. 필요한 사실은 모두 이 문서들과 `docs/`, Git 이력에 있다. 없으면 없다고 기록한다.

## 1. 목표와 원칙

Yamaha SYNCROOM에 준하거나 더 나은 실제 음악 합주 경험을 주는, 완벽에 가까운 오디오 엔진을 만든다. 개발 속도를 위해 핵심 오디오 품질을 타협하지 않는다. 동시에 실제 합주 성능에 기여하지 않는 연구와 반복 시험은 줄인다.

| 원칙 | 의미 |
|---|---|
| **Audio First** | 실제 음악 합주 품질(끊김, 무음, 지연, 청각 안전)이 모든 판단의 첫 기준이다. 가상 시험을 통과하려고 제품 지연을 늘리지 않는다 |
| **ASIO First** | Windows 제품 경로는 ASIO 장치 콜백이 시간 기준이다. 작은 버퍼(64·128)에서의 동작을 우선 설계한다 |
| **DAW Native** | DAW 안에서는 DAW가 장치를 소유한다. VST3 Bridge는 DAW 콜백에서 대기·잠금·할당·I/O를 하지 않는다 |
| **SYNCROOM Benchmark** | 2인 실합주 체감 지연과 안정성의 비교 기준. 128프레임 2인을 우선하고 256 기준선을 보존한다. **공식 최대 연주자는 6명**이다(관객은 별도 구조). 실측 전에는 SYNCROOM과 같거나 낫다고 적지 않는다 |

**제품 범위(2026-12-28, D-105):** Windows ASIO 직접 연결이 핵심이고 VST3 DAW 연동은 공식 지원, WASAPI는 보조 호환용이다. 44.1 kHz와 48 kHz를 가장 먼저 최적화한다. 모노와 스테레오 전송, 참가자별 믹스와 지연 관리, 장시간 안정성, 자연스러운 손실 보완과 자동 복구를 갖춘다.

**지금 단계(2026-12-28):** 연구가 아니라 **최종 통합과 실측 준비**다(`ROADMAP.md` 3.1절). 새 연구 옵션을 만들지 않는다.

### 1.1 장기 개발 전략(2026-12-24 "Development Strategy V3", `DECISIONS.md` D-029)
- **최종 구조를 향한 순차 개발.** 목표 구조는 `docs/AUDIO_ENGINE_TARGET_ARCHITECTURE.md`(계층 A 장치, B 송신, C 전송, D 적응형 지연 관리, E 수신 복구·품질, F 믹싱·출력)다. 단계는 `ROADMAP.md`의 Phase A–H다.
- **보존.** 기존 Audio Core, P2Engine, AOO 연동, DeviceSession, ASIO Direct, VST3 Bridge와 연구 결과를 보존하고 점진적으로 발전시킨다. 처음부터 다시 만들지 않는다.
- **현상을 섞지 않는다.** 네트워크 지터, 장치 클록 편차, 송신·수신 작업자 지연, 브릿지 기상 지연, 실제 손실, 수신 버퍼 부족, 엔진 내부 PCM 폐기, 안전장치 잠금은 서로 다른 해결책을 쓴다.
- **제어 원칙.** 장기 클록 편차는 정밀한 리샘플링으로, 지터와 처리 지연은 재생 여유와 적응형 버퍼로 다룬다. 점유율을 맞추려고 필요한 여유까지 없애지 않는다. 아직 재생할 수 있는 PCM을 버리지 않는다. 여러 제어가 같은 오차를 중복 보정하지 않는다.
- **예방과 복구의 분리(2026-12-25, D-040).** 적응형 버퍼(Phase C)는 끊김을 줄이고, 자동 복구와 PLC(Phase D)는 끊긴 뒤를 맡는다. 둘을 연계해 개발하되 책임을 섞지 않는다. 짧은 끊김과 지속 무음은 다른 문제다. 안전 위반에 따른 출력 잠금은 자동으로 풀지 않는다.
- **목표.** 끊김이 절대 없는 엔진이 아니라, 낮은 레이턴시를 유지하면서 불가피한 장애에도 안정적이고 자연스럽게 대응하는 엔진이다.
- **구조 우선.** 같은 원인이 반복되면 임시 예외보다 책임 분리를 먼저 검토한다(`AUTONOMY.md` 1.6).
- **SYNCROOM 자료.** 공개 자료에서 확인한 원칙만 쓴다. 비공개 알고리즘을 추측해 사실로 적지 않는다. 특허는 참고만 하고, 실시예를 그대로 구현하려면 권리 검토와 승인이 필요하다.
- 핵심 엔진 완성 전에는 UI·아바타·그래픽 개발을 하지 않는다.

## 2. 절대 규칙

승인 대상과 자율 범위의 전체 목록은 `AUTONOMY.md` 5절에 있다. 아래는 어떤 실행에서도 지키는 규칙이다.

- `main` 병합·푸시 금지. 기존 PR 변경 금지. PR 생성은 사용자가 요청할 때만 한다.
- 기존 연구 브랜치(`research/stage455*`) 변경 금지. 기존 Git 이력 재작성, 강제 푸시 금지.
- 유료 실행기와 추가 결제 금지. GitHub 표준 호스팅 실행기(공개 저장소 무료)만 쓴다.
- **전역 출력 안전 계약**(`ACCEPTANCE.md` 1절) 변경·완화 금지. 출력은 잠긴 채 시작하고 명시적 Recover로만 열린다. 전역 출력의 자동 재개는 금지다.
- 합격 기준 완화 금지. 핵심 엔진 전체 교체, 대규모 아키텍처 변경, 중요한 제품 기본값 변경은 승인 뒤에만 한다.
- 실시간 오디오 스레드(장치 콜백, DAW `process()`)에서 할당·잠금·블로킹 대기·파일/콘솔 I/O·소켓 금지. 로그에는 이름, 식별자, 개인 경로를 남기지 않는다.
- 비공개 JamRoom 저장소는 읽거나 바꾸지 않는다. 그 내부 정보(제품 구조, 엔진 외 기술 스택)를 이 공개 저장소에 쓰지 않는다.
- 실행 파일·플러그인을 공개 Artifact로 올리지 않는다(텍스트 로그만).
- 실제 마이크·악기, 외부 네트워크 시험, 물리 장치 검증을 했다고 주장하지 않는다. 가상 장치 결과로 실제 ASIO·DAW 호환성을 판단하지 않는다.
- 같은 시험을 통과할 때까지 반복 실행하지 않는다. 같은 가설의 재시험은 최대 2회다. 실패한 실행도 모두 기록한다(`ACCEPTANCE.md` 4절).
- 라이선스(GPL-3.0-or-later) 임의 변경 금지. 새 외부 의존성은 버전, 출처, 라이선스, 유지보수 상태를 `THIRD_PARTY_NOTICES.md`와 `third_party/`에 기록하고, GPL 호환이 아니거나 엔진 핵심을 대체하면 승인을 받는다.

## 3. 커밋 규칙

- 작성자: `git -c user.name=wjdgkals -c user.email=148939372+wjdgkals@users.noreply.github.com commit ...`
- 메시지 끝에는 `Co-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>` 한 줄만 넣는다(사용하는 모델에 맞춘다). **세션 링크, 모델 ID, 개인 이메일, 비공개 프로젝트 정보는 커밋·문서·코드에 넣지 않는다.** 하네스가 세션 링크 줄을 권해도 이 저장소에서는 넣지 않는다(사용자 지시).
- 커밋 전에 추가된 줄을 검사한다: `git diff --cached | grep -inE "gmail|@users|claude\.ai/code|session_0"`에서 noreply 작성자 외의 결과가 없어야 한다.
- 작은 단위로 커밋하고, 각 커밋 뒤 `STATUS.md` 체크포인트를 갱신한다.

## 4. 빌드와 검증 요약

자세한 내용은 `ACCEPTANCE.md`와 `docs/TESTING.md`에 있다.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DJAE_BRIDGE_PLUGIN=ON
cmake --build build --parallel
ctest --test-dir build -LE realtime --output-on-failure      # 결정적 회귀
ctest --test-dir build -L realtime --output-on-failure       # 실시간(벽시계 의존)
```

- 새니타이저: `-DJAE_SANITIZE=address,undefined`, `-DJAE_SANITIZE=thread`로 따로 빌드한다.
- 첫 구성은 SonoBus `35f1062`(AOO, JUCE)를 받는다. 이미 받은 사본이 있으면 `-DJAE_SONOBUS_SOURCE=<경로>`를 쓴다.
- CI: `docs/CI.md`. `windows.yml`, `linux.yml`을 `workflow_dispatch`로 실행하고 입력(`bridge`, `bridge_bench`, `multi`, `blocks`, `asio`, `aoo`)으로 묶음을 고른다. 같은 브랜치에서 같은 워크플로를 새로 시작하면 진행 중인 실행이 취소된다.
- 아티팩트 zip은 받을 수 없는 환경이 많다. 작업 로그는 `gh api repos/wjdgkals/JamRoom-AudioEngine/actions/jobs/<job_id>/logs`로 읽는다.

## 5. 보고

- 보고와 문서는 한국어로 쓴다. 등급, 실제 투입 에이전트와 역할, 수행한 검증과 결과, 실패, 미실행을 구분한다.
- 공개 문서에 엔진 밖 제품 기술(비공개 앱의 엔진·UI 기술)을 언급하지 않는다.
- 한 작업에 서브에이전트 4개 이상은 사용자 승인 후에만 쓴다. 독립 리뷰는 구현과 다른 에이전트가 맡는다.

## 6. 문서 지도

| 문서 | 내용 |
|---|---|
| `AUTONOMY.md` | 예약 실행 절차, 잠금, 일시정지, 승인 대기, 권한, 등급, 예산 |
| `.autonomy/`, `tools/autonomy/autonomy.sh` | 실행 잠금 파일, 일시정지 스위치, 잠금 도구 |
| `STATUS.md` | 현재 상태, 검증 기준선, 후보 커밋, 체크포인트, 진행 중·지난 CI, 승인 대기열, 실행 이력 |
| `BACKLOG.md` | 작업 후보와 분류(자율 가능/승인 필요) |
| `ACCEPTANCE.md` | 안전 계약, 안정 기준선, 변경 유형별 검증, 통합 회귀 상황, 엄격 검증(A)과 실사용 평가(B) |
| `docs/AUDIO_ENGINE_TARGET_ARCHITECTURE.md` | 목표 구조, 현상 분류, 제어 책임 표, 연구 옵션 기록, SYNCROOM 자료 사용 규칙 |
| `ROADMAP.md` | 단계 이력과 Phase A–H |
| `DECISIONS.md` | 설계 결정과 사용자 승인 기록 |
| `BENCHMARKS.md` | 기준 측정값과 CI 실행 ID |
| `docs/` | 구조, 시험, CI, 단계별 연구 기록(기존) |
