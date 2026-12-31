# CI 운영 원칙

| 항목 | 설정 |
|---|---|
| 실행기 | GitHub 표준 호스팅 실행기만 사용한다(`ubuntu-24.04`, `windows-2022`). 공개 저장소에서는 무료다 |
| 트리거 | 처음에는 `workflow_dispatch`(수동)만 둔다. 안정되면 `push: main`을 추가한다. `pull_request_target`은 쓰지 않는다 |
| 토큰 권한 | `permissions: contents: read`. 체크아웃 자격 증명은 남기지 않는다(`persist-credentials: false`) |
| 비밀값 | 필요 없다. 어떤 비밀값도 참조하지 않는다 |
| 외부 Action | 커밋 SHA로 고정한다: `actions/checkout` v4.2.2 `11bd71901bbe5b1630ceea73d27597364c9af683`, `actions/upload-artifact` v4.6.2 `ea165f8d65b6e75b540449e92b4886f43607fa02` |
| 시간 제한 | Linux 30분(새니타이저 120분, 4개 병렬, 시험을 여덟으로 나눈 작업), Windows 120분(결정적 시험만 53분 걸린 실행이 있었다). 시험마다 CTest 제한 시간도 있다 |
| 동시 실행 | 같은 브랜치의 이전 실행은 취소한다 |
| Artifact | 텍스트 로그만(빌드 로그, CTest 로그), 14일 보존. **실행 파일은 올리지 않는다** |
| ASIO | CI에서 받거나 빌드하지 않는다(`JAE_ASIO=OFF`) |

## 외부 기여자 승인 정책(저장소 설정)

공개 전환 직후 저장소 설정에서 다음을 지정한다. 워크플로 파일로는 강제할 수 없다.

- Settings → Actions → General → "Fork pull request workflows from outside collaborators": **Require approval for all outside collaborators**
- "Workflow permissions": **Read repository contents and packages permissions**
- "Allow GitHub Actions to create and approve pull requests": 끔

## 실행 범위

| 워크플로 | 장치 없이 실행 | 실행하지 않음 |
|---|---|---|
| Linux | 구성(체크섬), 빌드, 결정적 시험 93개, 실시간 루프백 2개(1:1, 4명), 선택적 ASan/UBSan·TSan, 선택적 다중 참가자 연속 실행(`multi`) | 실제 오디오 장치 |
| Windows | MSVC x64 구성(AOO·JUCE 체크섬), 코어·AOO·P2·도구·WASAPI 어댑터·p2win 빌드, 결정적 시험 93개, JUCE 어댑터 시험 3개(이름 열거만), 실시간 루프백 2개(1:1, 4명), 선택적 다중 참가자 연속 실행(`multi`) | WASAPI·ASIO 장치 열기, 물리 출력, ASIO 빌드 |

최초 결과는 `docs/TESTING.md` 3a절에 있다. 실시간 루프백은 벽시계에 의존하므로 실행기 부하에 따라 간헐적으로 실패할 수 있다(`docs/TESTING.md` 4절). 실패하면 재실행으로 덮지 말고 로그를 보존한다.

다중 참가자 연속 실행(`multi.yml`, Stage 4.5.5d): 4명 10회, 2·3·6명 각 3회(20 s), 4명 짧은 실행 10회가 모두 통과하면 4명 120 s 1회. Windows에서는 작업자가 MMCSS "Pro Audio"에 들어간다(`p2win`과 같은 구성, `mmcss=0`으로 끔). 기본 브랜치에 없는 워크플로는 API로 직접 실행할 수 없어서, 연구 브랜치에서는 `linux.yml`·`windows.yml`의 입력 `multi`로 재사용 워크플로를 호출한다. 모든 실행을 기록하고 세며, 실패를 재실행으로 덮지 않는다.

Stage 4.5.5i:
- `windows.yml`의 입력 `ab`가 `ab.yml`을 호출한다(BL-024, APR-013). 기준선 `b640865`와 현재 커밋의 `p2multi`를 한 실행기에서 빌드해 6명 20초 8쌍, 4명 교체 24초 8쌍을 번갈아(먼저 도는 쪽도 번갈아) 돌린다. `ABSUM` 줄이 실패 수, `cost` 줄이 평균 처리 시간이다. 시험 실패로 작업이 F가 되지 않으므로 표를 읽어야 한다. 도구(`p2multi`)도 각 커밋의 것이다.
- `windows.yml`의 입력 `asio`가 `asio.yml`을 호출한다. 공식 SDK를 받아(해시·GPLv3 고지 확인) 사용자가 쓰는 명령 `tools/windows/build.cmd`로 빌드하고(BL-017), 이어서 나머지 시험까지 빌드해 장치 없는 시험(ctest), `windows-juce` 시험, `p2win list`(ASIO 형식 등록 확인)를 실행한다. 텍스트 로그만 올린다. 드라이버 실행은 판정하지 않는다.
- `linux.yml`의 입력 `blocks`가 `blocks.yml`을 호출한다. Linux·Windows에서 장치 콜백/네트워크 블록 후보(`dev:block:lead:aoo_ms`)를 `p2multi`로 실행한다: 후보마다 2명 3회, 3회 모두 통과하면 4명 3회, 지정 후보는 4명 짧은 실행이 모두 통과할 때만 120 s, 그다음 600 s. 실패 실행도 모두 세고 실패 분류(슬롯 카운터 합, 가상 장치 콜백 진입 지연 최대)를 작업 로그에 남긴다. 입력 `blocks_candidates`, `blocks_long`, `blocks_extra`로 목록과 추가 키를 바꾼다.

Stage 4.5.5j:
- `windows.yml`과 `linux.yml`의 입력 `bridge`가 `bridge.yml`을 호출한다. `-DJAE_BRIDGE_PLUGIN=ON`으로 JamRoom Bridge VST3 플러그인, 시험 호스트(`bridgehost`), `p2bridge`, `bridge_test`(Windows는 `p2win`도)를 빌드한다.
- 실행 내용:
  - 브릿지 결정적 시험과 실시간 시험 64/128/256.
  - pluginval 1.0.4(Tracktion, GPLv3). 실행기 임시 폴더에만 받고 SHA-256을 기록한다. 엄격도 10이며, Linux는 가상 디스플레이에서 편집기 시험을 포함하고 Windows는 편집기 시험을 제외한다.
  - `tools/bridge_ci.sh`: 본체(`p2bridge mode=body`)와 시험 호스트 2 프로세스 단계, 본체가 동작 중일 때의 pluginval.
  - `p2bridge` 벤치. 입력 `bridge_bench`로 `초|블록들|구성들` 묶음을 `;`로 이어 지정한다. 구성은 `direct`, `bridge`, `bridge:wake=event`처럼 쓴다. 기본은 `30|256 128|direct bridge`(4개, 각 1회)다. 64와 `axis=daw`, `wake=hybrid`, `wake=event`는 그 동작을 바꿀 때만 입력으로 더한다(BL-007).
  - Windows: 플러그인이 활성인 동안 `p2win probe`가 거부되는지 확인.
- 텍스트 로그만 올린다. 플러그인과 실행 파일은 올리지 않는다. DAW 호환성은 판정하지 않는다.

Stage 4.5.5h: `linux.yml`의 입력 `aoo`가 `aoo-compare.yml`을 호출한다. Linux와 Windows(MSVC)에서 `-DJAE_AOO_OFFICIAL=ON`으로 두 벤치를 빌드하고, 벤치 시험과 `tools/aoobench/compare.py`의 모든 비교 계열(결정적, 표 형식 텍스트)을 실행한다. 두 벤치는 ASan+UBSan으로도 9개 조건을 실행한다. 공식 AOO의 알려진 vptr 하향 변환 1건(`events.hpp:77`, `docs/AOO_COMPARE_455H.md` 6절)만 허용하며, 다른 보고가 있으면 실패한다.

Stage 4.5.5e: 정상 연속 실행 뒤 같은 작업에서 장애·참가자 교체 묶음(입력 `faults`, 기본 켬)을 따로 판정한다. 4명 gap 100 ms(은닉 끔/켬), gap 500 ms 2명 동시, gap 3 s, backlog 500 ms, 5 % 손실 2 s(은닉 끔/켬), 6명 gap 100 ms, 참가자 교체 3·4(2회)·6명. 2명 장애 실행은 넣지 않는다(유일한 송신자의 공백은 전역 잠금이 계약이며, 결정적 시험 `engine_recovery_allout`이 확인한다). 장애 묶음의 실패도 모두 기록하며, 정상 묶음의 판정과 섞지 않는다.
