# 시험

## 1. 실행

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release        # 고정 SonoBus를 받고 체크섬 검사
cmake --build build --parallel
ctest --test-dir build -LE realtime --output-on-failure  # 장치 없음, 결정적
ctest --test-dir build -L realtime -V                  # 실시간 루프백(18 s, 벽시계)
```

새니타이저(GCC/Clang): `-DJAE_SANITIZE=address,undefined` 또는 `-DJAE_SANITIZE=thread`. UBSan 보고는 종료 코드에 반영되지 않으므로 `UBSAN_OPTIONS=halt_on_error=1`을 주고 출력에서 `runtime error`를 확인한다.

## 2. 시험 목록

| 묶음 | CTest 이름 | 개수 | 장치 | 내용 |
|---|---|---|---|---|
| Audio Core | `control_*`, `core_*` | 17 | 없음 | 제어 상태(시간, 용량, generation, 경합, 손실, 인계, 할당), 클라이언트 수명, v1 와이어 계약, PCM 믹스·정지·형식·경계·무할당 |
| 가상 장치 | `virtual_*` | 7 | 없음 | 128/256/가변 콜백, 타임라인, 수명, 시간, 안전(출력 천장) |
| DeviceSession | `session_*`, `session_feed_*` | 23 | 없음 | 장치 선택·협상·잠금 시작·결함·인계·최종 gate, 상태, 시험용 PcmFeed를 통한 소스 gate |
| 타임라인 | `timeline_*` | 8 | 없음 | 레이트, 버스트, generation, 스레드, 경계, 재시작 하한, 계단 |
| P2 결정적 | `engine_vdev` | 1(검사 37) | 없음 | 가상 시간. 고정·가변 콜백, 공칭 태그, 합성 입력, ±100 ppm, 늦은 콜백, 밀림, 재시작, 정지, 결함, 출력 천장. 실제 AOO가 127.0.0.1 UDP로 오간다 |
| P2 실시간 | `engine_loopback_realtime` | 1 | 없음 | 스레드 가상 장치 2개, 실제 AOO 루프백, 합성 PCM, 명시 Recover, 18 s |
| JUCE 어댑터(Windows) | `juce_glue`, `juce_wasapi_list`, `juce_asio` | 3 | 없음(이름 열거만) | 스크립트 백엔드로 JuceBackend 연결 확인, WASAPI 이름 열거, ASIO 미포함 확인 |

실제 장치가 필요한 시험(WASAPI·ASIO 열기, 물리 출력, 실제 장치 시계, 음향 지연)은 CI 대상이 아니다. 절차는 `docs/PC_TEST_GUIDE.md`에 있다.

## 3. 현재 결과(Linux, 2026-12-20, 4코어 클라우드 VM, GCC 13.3, CMake 3.28)

| 항목 | 결과 |
|---|---|
| 클린 구성·빌드 | 성공. 고정 SonoBus를 git으로 받음, AOO 49개 파일 체크섬 일치, 경고 0 |
| 결정적·장치 없는 시험 | 56/56 통과 |
| `engine_vdev` | 37/37 PASS. 출력이 분리 전 원본 결과와 바이트 단위로 동일(시나리오별 해시 포함) |
| 실시간 루프백(기본, 18 s × 5) | 5/5 통과, 잠금 0, 식별 100 %. p50 A→B 24.25–24.48 ms, B→A 23.77 또는 28.87–29.05 ms(장치 위상에 따라 두 값) |
| 실시간 가변 콜백(lead 3, AOO 20 ms, × 2) | 2/2 통과. p50 A→B 40.4 ms, B→A 45.0–50.3 ms |
| ASan+UBSan | 장치 없는 시험 56/56, 실시간 기본·가변 각 1회: 보고 0 |
| TSan | 같은 범위: 보고 0. 단, GCC가 `InputPath`의 `atomic_thread_fence`를 TSan에서 지원하지 않는다는 경고 6건(그 지점의 분석은 제한됨) |
| JUCE manifest | 658개 파일 체크섬 일치(Linux에서 검사만) |
| mingw-w64 교차 컴파일 | `core_pcm`을 뺀 8개 실행 파일 링크 성공. `core_pcm`은 mingw에 `std::aligned_alloc`이 없어 실패(MSVC 분기는 별도로 있음). `p2win`, `juce_test`는 구문 검사만 통과 |

**Windows MSVC 빌드와 모든 Windows 시험은 NOT TESTED다.**

## 4. 알려진 간헐 동작

- 실시간 시험은 벽시계에 의존한다. 클라우드 VM에서 스레드가 수십 ms 늦게 깨어나면 TX·RX 지각이나 가상 장치 재고정이 생겨 엄격 판정이 실패할 수 있다(원 프로젝트 기록: 18 s × 10회 중 7회 엄격 통과, 잠금 0회). 실패를 재실행으로 덮지 말고 로그를 보존한다.
- 실시간 시험의 `cpu_pct`는 가상 장치의 yield 대기를 포함한다(약 77 %). 엔진 자체 부하가 아니다. Windows의 `std::clock`은 CPU 시간이 아니라 경과 시간이므로 Windows에서는 의미가 없다.
- 결정적 시험 중 AOO가 stderr에 `decode failed`를 약 850줄 출력한다. 결과에는 영향이 없으며, 시작·재시작 경계의 이전 세션 패킷으로 추정한다(미확정).
