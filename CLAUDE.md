# CLAUDE.md — JamRoom AudioEngine 작업 지침

이 파일은 이 저장소에서 일하는 모든 에이전트가 가장 먼저 읽는다. 대화형 세션과 예약 실행(자율 개발) 모두에 적용된다.

## 0. 시작 순서

1. **작업 브랜치는 `research/autonomous-audio`다.** 기본 브랜치(`main`)에는 이 관리 문서가 없다. 먼저 `git fetch origin research/autonomous-audio && git checkout research/autonomous-audio`를 실행한다.
2. 다음 순서로 읽는다: `CLAUDE.md` → `AUTONOMY.md` → `ROADMAP.md` → `ACCEPTANCE.md` → `STATUS.md` → `BACKLOG.md` → `DECISIONS.md` → `BENCHMARKS.md`.
3. 예약 실행은 `AUTONOMY.md`의 절차를 그대로 따른다: 잠금 확인 → 잠금 획득 → 작업 → 체크포인트 → 잠금 해제.

## 1. 목표와 원칙

완벽에 가까운 저지연 합주용 오디오 엔진을 만든다. 품질과 안정성이 개발 속도보다 우선한다.

| 원칙 | 의미 |
|---|---|
| **Audio First** | 실제 음악 합주 품질(끊김, 무음, 지연, 청각 안전)이 모든 판단의 첫 기준이다. 가상 시험을 통과하려고 제품 지연을 늘리지 않는다 |
| **ASIO First** | Windows 제품 경로는 ASIO 장치 콜백이 시간 기준이다. 작은 버퍼(64·128)에서의 동작을 우선 설계한다 |
| **DAW Native** | DAW 안에서는 DAW가 장치를 소유한다. VST3 Bridge는 DAW 콜백에서 대기·잠금·할당·I/O를 하지 않는다 |
| **SYNCROOM Benchmark** | 2인 실합주 체감 지연과 안정성의 비교 기준. 6인 이상은 확장 목표다 |

## 2. 절대 규칙 (승인 없이 바꾸지 않는다)

- `main` 병합·푸시 금지. 기존 PR 변경 금지. PR 생성은 사용자가 요청할 때만 한다.
- 기존 연구 브랜치(`research/stage455*`) 변경 금지. 기존 Git 이력 재작성, 강제 푸시 금지.
- 유료 CI 금지. GitHub 표준 호스팅 실행기(공개 저장소 무료)만 쓴다. 추가 과금 외부 서비스 금지.
- **전역 안전 계약**(`ACCEPTANCE.md` 1절) 변경·완화 금지. 출력은 잠긴 채 시작하고 명시적 Recover로만 열린다. 자동 출력 재개는 금지다.
- 핵심 엔진 교체 금지: 공식 AOO 전환, 리샘플러 교체, 엔진 경로 재작성은 승인 대상이다.
- 실시간 오디오 스레드(장치 콜백, DAW `process()`)에서 할당·잠금·블로킹 대기·파일/콘솔 I/O·소켓 금지. 로그에는 이름, 식별자, 개인 경로를 남기지 않는다.
- 비공개 JamRoom 저장소는 읽거나 바꾸지 않는다. 그 내부 정보(제품 구조, 엔진 외 기술 스택)를 이 공개 저장소에 쓰지 않는다.
- 실행 파일·플러그인을 공개 Artifact로 올리지 않는다(텍스트 로그만).
- 실제 마이크·악기, 외부 네트워크 시험, 물리 장치 검증을 했다고 주장하지 않는다. 가상 장치 결과로 실제 ASIO·DAW 호환성을 판단하지 않는다.
- 같은 시험을 통과할 때까지 반복 실행하지 않는다. 실패한 실행도 모두 기록한다(`ACCEPTANCE.md` 4절).
- 라이선스(GPL-3.0-or-later) 임의 변경 금지. 새 의존성은 승인 대상이다.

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
| `AUTONOMY.md` | 예약 실행 절차, 잠금, 승인 대기, 자율 범위, 예산 |
| `STATUS.md` | 현재 상태, 실행 잠금, 체크포인트, 승인 대기열, 실행 이력 |
| `BACKLOG.md` | 작업 후보와 분류(자율 가능/승인 필요) |
| `ACCEPTANCE.md` | 안전 계약, 안정 기준선, 변경 유형별 검증 기준 |
| `ROADMAP.md` | 단계 이력과 앞으로의 단계 |
| `DECISIONS.md` | 설계 결정과 사용자 승인 기록 |
| `BENCHMARKS.md` | 기준 측정값과 CI 실행 ID |
| `docs/` | 구조, 시험, CI, 단계별 연구 기록(기존) |
