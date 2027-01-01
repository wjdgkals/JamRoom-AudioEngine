# 다른 프로젝트에서 사용하기

이 저장소를 엔진의 유일한 개발 원본으로 둔다. 사용하는 쪽은 소스를 복사하지 않고 특정 커밋을 참조한다.

## 권장: git submodule(고정 커밋)

```bash
git submodule add https://github.com/<owner>/JamRoom-AudioEngine external/JamRoom-AudioEngine
git -C external/JamRoom-AudioEngine checkout <검증된 커밋>
git add .gitmodules external/JamRoom-AudioEngine && git commit
```

```cmake
set(JAE_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
add_subdirectory(external/JamRoom-AudioEngine jae EXCLUDE_FROM_ALL)
target_link_libraries(my_target PRIVATE jae_engine)   # 또는 jamroom_audio_core / jae_device
```

- **빌드 설정(2026-12-31).** 엔진 헤더에 필요한 C++17과 `NOMINMAX`(Windows)는 타깃을 연결하면 따라온다. MSVC 런타임(`CMAKE_MSVC_RUNTIME_LIBRARY`, `/MT`·`/MD`)은 앱이 정한 것을 엔진도 쓴다. `add_subdirectory` **앞에서** 정한다. 이 저장소를 단독으로 빌드할 때만 정적 런타임(`/MT`)이다.
- **Release로 빌드한다.** `CMAKE_BUILD_TYPE`을 정하지 않으면(Linux 등) 엔진도 최적화 없이 만들어진다.
- Windows에서 `JAE_WINDOWS_DEVICE`는 기본으로 켜져 있다. 실제 장치를 쓰려면 `jae_juce_device` 타깃도 연결한다(아래 "실제 장치"). 앱이 JUCE를 이미 추가했다면(`juce::juce_audio_devices` 타깃이 있으면) 그것을 쓰고, 없으면 고정된 JUCE 7.0.8을 추가한다. 앱의 JUCE는 `add_subdirectory` **앞에서** 추가한다. 7.0.8이 아닌 버전은 시험하지 않았다.
- 위 방법 그대로 만든 외부 프로젝트가 `tests/consumer`에 있고 시험 `consumer_build`가 매번 빌드하고 실행한다(가상 장치, 소리 없음. Windows에서는 `jae_juce_device`도 연결하고 장치 이름만 읽는다).
- 엔진 변경은 이 저장소에서만 한다. 사용하는 쪽은 submodule 커밋만 올리고, 올린 커밋의 CI 결과를 함께 기록한다.
- 사용하는 쪽에서 엔진 파일을 고치지 않는다. 필요한 변경은 이 저장소에 먼저 반영한다.
- 공개 범위: 공개 저장소의 커밋을 비공개 저장소가 참조할 수 있다. 반대 방향(공개 저장소가 비공개 코드를 참조)은 하지 않는다.

## 앱에서 엔진을 다루는 순서(BL-023)

`src/engine/P2Engine.hpp`의 `P2Engine` 하나가 장치, 송수신, 참가자를 모두 맡는다. 아래 함수는 특별히 적지 않으면 **모두 한 스레드**(앱의 소유자 스레드)에서 부른다. 장치 콜백에서 부르지 않는다.

0. **프로그램 준비(BL-045).** `EngineHost`(`platform/windows/EngineHost.hpp`) 하나를 첫 엔진보다 먼저 만들고 모든 엔진이 끝날 때까지 둔다. `ok()`가 거짓이면 네트워크를 쓸 수 없다. 아래 "작업 스레드 준비"를 본다.
1. **만들기.** `P2Config`를 채워 `P2Engine(장치, 설정, {nullptr, steadyUs}, EngineHost::sleeper())`을 만들고 `portsOpen()`을 확인한다. 이어서 `setThreadInit(EngineHost::threadInit)`을 부른다.
2. **장치 열기.** `open(DeviceRequest)`이 `OpenError::none`이면 `start()`로 작업 스레드를 시작한다. 출력은 잠긴 채 시작한다. 장치가 한 번에 가져가는 양에 비해 `lead`가 모자라면 엔진이 필요한 만큼만 늘려 쓴다(APR-010, `lead()`로 확인). 맞는 리드가 없으면 `OpenError::callback`이며 장치는 시작되지 않는다(DAW는 열리지만 실제 블록이 너무 길면 Recover가 `outputUnavailable`로 거부된다). 장치 버퍼를 줄이거나 `block`을 키우도록 안내한다. 미리 알고 싶으면 `P2Engine::leadFor(block, 버퍼, 버퍼, 레이트)`를 부른다(0: 없음).
3. **참가자.** `addRemote(받는 주소, 보내는 주소, 번호)`가 슬롯을 돌려준다. 나갈 때는 `removePeer(슬롯)`이고, 자리는 `reap()`이 비운다. 장치를 연 뒤에도 넣고 뺄 수 있다.
4. **주기적으로(100 ms보다 자주).** `heartbeat()`, `service()`, `reap()`, `poll()`(명령 결과), `takeOutage()`(끊김 기록), `summary()`(화면에 보일 상태)를 부른다. `heartbeat()`가 0.25초 늦으면 송신이 꺼지고, 1초 늦으면 출력이 잠기며 장치를 다시 열어야 한다. 화면이 멈출 수 있는 스레드에서 부르지 않는다.
5. **Recover.** 사용자가 누르면 `submitRecover(증가하는 번호)`를 부른다. `poll()`에서 같은 번호가 `applied`로 돌아온 뒤 `enableSend()`를 부른다. 그때부터 들리고 보낸다. 결과를 읽기 전에 정지, `revoke()`, 다시 열기가 끼어들면 `poll()`은 그 Recover를 `rejected`로 돌려준다(BL-057).
6. **정지.** 사용자가 누르면 `emergencyStop()`을 부른다. 출력과 송신이 함께 멈춘다. 그 뒤에는 사용자가 다시 Recover해서 `applied`를 읽을 때까지 `enableSend()`가 `false`이고 아무것도 보내지 않는다. 장치를 다시 열어도 같다. 단, 이 잠금은 엔진 객체에 있다. 블록 크기나 포트를 바꾸려고 `P2Engine`을 새로 만들면 잠금도 새로 시작하므로, 정지한 뒤 새로 만든 엔진에서는 앱이 사용자의 Recover를 기다려야 한다. 상대가 잃은 소리를 다시 달라고 해도 정지 전의 소리는 보내지 않는다. 정지하는 순간 이미 보내던 블록은 되돌릴 수 없다. 정지와 Recover가 함께 쌓여 있으면 정지만 처리한다.
7. **끝.** `close()`를 부른다. 장치 설정을 바꿀 때도 `close()` 뒤 새 요청으로 `open()`, `start()`를 부른다. 같은 설정으로 다시 열 때는 `restart()`를 부른다. 정지, 철회, 소유권 상실 없이 다시 열기만 했으면 엔진은 Recover 전의 `enableSend()`도 받아들인다. 출력은 어느 경우에나 Recover 전까지 잠겨 있다. 장치가 고장으로 닫힌 뒤나 `close()` 뒤에는 지킬 소유권이 없으므로 `heartbeat()`가 없어도 상실이 아니다. 이미 열린 장치에 `open()`을 부르면 `busy`이고 아무것도 바뀌지 않는다. 열기, 닫기, 정지, 철회, Recover, 송신 켜기는 엔진의 함수로만 할 수 있다. `session()`은 읽기 전용이고 `input()`에는 송신을 켜는 함수가 없다(BL-059).

**앱이 스스로 Recover하지 않는다.** 출력을 여는 것은 사용자의 명시적인 동작뿐이다(`ACCEPTANCE.md` S1·S2). 아래의 `action`은 화면에 보일 안내이며 자동으로 실행할 명령이 아니다.

### 실제 장치: `JuceBackend` (Windows, 2026-12-31)

`P2Engine`의 첫 인자인 "장치"는 ASIO·WASAPI에서 `JuceBackend`이고, DAW에서는 `HostBackend`다. 엔진보다 먼저 만들고 나중에 없앤다.

```cmake
target_link_libraries(my_target PRIVATE jae_engine jae_juce_device)
```

```cpp
#include "JuceWasapi.hpp"
using namespace jamroom::audio::windows_lab;

// 모두 소유자 스레드에서
juce::ScopedJuceInitialiser_GUI juceInit;      // 이 스레드가 JUCE의 메시지 스레드가 된다
JuceBackend device(makeAsio());                // 보조: makeWasapi(WasapiMode::exclusive)
if (!device.available()) return;               // ASIO 없이 만든 프로그램
// ... EngineHost, P2Engine(device, ...), open(), start()
for (;;) {                                     // 100 ms보다 자주
    engine.heartbeat();
    pumpMessages();                            // 빠뜨리면 장치가 바뀐 것을 모른다
    engine.service();
    // reap(), poll(), summary() ...
}
```

- **`pumpMessages()`를 빠뜨리지 않는다.** 드라이버가 버퍼나 샘플레이트를 바꿨다는 알림(ASIO), 장치가 없어졌다는 알림(WASAPI)은 이 스레드의 Windows 메시지로 온다. 처리하지 않으면 엔진은 결함을 모르고 출력을 열어 둔다. 앱이 이 스레드에서 JUCE나 Windows의 메시지 루프를 이미 돌리면 부를 필요가 없다. 우리 시험 도구 `p2win`에 이 결함이 있었다(D-114).
- **장치 이름은 UTF-8이다**(`DeviceRequest::output`·`input`, `outputs()`·`inputs()`). 시스템 코드 페이지의 문자열을 넣으면 한글 이름의 장치를 찾지 못한다(D-117).
- 알림을 받으면 출력이 잠기고 `summary()`가 `fault`와 `reopen`을 말한다. 자동으로 다시 열리지 않는다.
- **소유자 스레드는 JUCE 메시지 스레드와 같아야 한다.** 화면을 그리는 스레드와 나누려면(아래 "화면이 느려져도") 소유자 스레드에서 JUCE를 초기화한다. **앱의 화면도 JUCE이면 메시지 스레드가 하나라 나눌 수 없다.** 그때는 화면이 0.25초 멈추면 송신이 꺼지고 1초 멈추면 출력이 잠긴다. 화면 작업을 짧게 하거나 엔진을 별도 프로세스에 둔다.
- ASIO를 넣으려면 `JAE_ASIO=ON`, `JAE_ASIO_SDK`, 그리고 `tools/asio/asio_compat.py`로 고친 SonoBus 사본(`JAE_SONOBUS_SOURCE`)이 필요하다. 순서는 `tools/windows/build.ps1`에 있다. 앱의 JUCE로 ASIO를 만드는 조합은 시험하지 않았다.

### 작업 스레드 준비: `EngineHost` (Windows에서 필수)

엔진의 송신·수신 작업 스레드는 짧은 간격으로 깨어야 한다(수신은 256에서 5.3 ms, 128에서 2.7 ms마다). Windows의 기본 대기는 타이머 틱(약 15.6 ms) 단위라 그대로 쓰면 제때 깨지 못하고 소리가 끊길 수 있다. `P2Engine`의 기본 대기는 이것을 고치지 않는다.

```cpp
#include "EngineHost.hpp"
using namespace jamroom::audio::p2;

EngineHost host;                              // 첫 엔진보다 먼저, 마지막 엔진보다 나중까지
if (!host.ok()) return;                       // 네트워크를 쓸 수 없음
P2Engine engine(device, config, {nullptr, steadyUs}, EngineHost::sleeper());
engine.setThreadInit(EngineHost::threadInit); // start() 전에
```

| 하는 일 | Windows | 그 밖 |
|---|---|---|
| 네트워크(Winsock)와 AOO 초기화 | 함 | AOO만 |
| 정밀 대기 `sleeper()` | 고해상도 타이머 | 기본 대기 그대로 |
| 작업 스레드를 오디오용으로 등록 `threadInit()` | MMCSS "Pro Audio" | 하지 않음 |
| 1 ms 프로세스 타이머 | 함 | 해당 없음 |
| 창이 가려졌을 때 속도와 타이머를 낮추지 말라는 요청 | 함. 받아들였는지는 `unthrottled()` | 해당 없음 |

- 확인: `start()`를 부를 때마다 `threadInitOk()`가 2씩 늘어야 한다(Windows). 늘지 않으면 등록에 실패한 것이고, 소리는 나지만 다른 프로그램에 밀리기 쉽다.
- DAW 브릿지로 열 때는 `DeviceRequest::rate`를 **0**으로 둔다(BL-055). 레이트는 DAW 프로젝트가 정하고(48 또는 44.1 kHz) 엔진의 `rate()`로 읽는다. 48000을 지정하면 44.1 kHz 프로젝트에서 거부된다.
- DAW 브릿지의 `HostBackend`도 자기 스레드가 있다. 그쪽 옵션의 `threadInit`에서도 `EngineHost::threadInit()`을 부른다.
- 마지막 줄은 연주 중에 DAW가 앞에 있고 이 앱의 창이 가려지는 경우를 위한 것이다. Windows가 요청을 받는지만 알 수 있고, 실제로 효과가 있는지는 확인하지 않았다(BL-202).

### 합주 중 절전 막기: `KeepAwake` (Windows, 2026-12-31)

Windows는 키보드와 마우스를 쓰지 않으면 몇 분 뒤 컴퓨터를 재울 수 있다. 악기를 연주하는 동안이 바로 그런 상태다. 컴퓨터가 잠들면 합주가 끊기고, 깨어난 뒤에도 Recover가 필요하다.

```cpp
const KeepAwake awake;   // 세션에 들어갈 때 만들고, 나갈 때 없앤다. awake.ok(): Windows가 요청을 받음
```

- 합주하지 않을 때는 들고 있지 않는다. 노트북이 잠들지 못한다.
- 화면은 꺼질 수 있다. 전원 버튼, 덮개 닫기, 배터리 부족은 막지 않는다.
- 엔진은 이것을 스스로 하지 않는다. 언제 합주 중인지는 앱이 안다.
- 실제 PC에서 효과를 확인하지 않았다(BL-201). `powercfg /requests`(관리자)로 요청이 보이는지 확인할 수 있다.

### 소리 패킷의 우선순위: `P2Config::net.priority` (선택, 기본 꺼짐)

켜면 운영체제에 소리 패킷을 먼저 보내 달라고 요청한다. 앱이 더 할 일은 없다. 결과는 `P2Engine::priority()`로 본다. 거부되어도 소리에는 영향이 없다. Windows에서는 엔진 객체를 없앨 때 하던 요청이 끝나기를 기다리므로 오래 걸릴 수 있다(`docs/PRIORITY_BL052.md`).

### 내 입력: `input()`

- `setGain(0..4)`: 보내는 크기. 연주 중에 바꿔도 된다(10 ms 동안 이어진다).
- `setMute(true/false)`: 음소거는 바로 끊고, 풀 때는 10 ms 동안 커진다. 틱 없이 음소거하려면 `setGain(0)` 뒤 20 ms쯤 지나 음소거한다.
- `setMonitor(켬, 0..1)`: 내 소리를 내 출력에 섞는다. 기본 꺼짐.
- 송신을 켜고 끄는 것은 여기에 없다. `enableSend()`, `emergencyStop()`, `revoke()`로만 한다(BL-059).

### 상태 요약: `summary()`

값 하나에 지금 상태와 사용자가 할 일이 들어 있다. 읽기만 하며 소리에 영향을 주지 않는다. 여러 값을 차례로 읽으므로 콜백 한 번 정도는 서로 어긋날 수 있다. 화면에는 잠깐(예: 0.25초) 유지된 상태만 보이는 것이 좋다.

| `output` | 뜻 | `action` |
|---|---|---|
| `closed` | 열린 장치가 없음 | `reopen` |
| `fault` | 장치가 끝남. 이유는 `fault` | `reopen` |
| `notResponding` | 장치는 열려 있는데 드라이버가 0.25초 넘게 부르지 않음(`quietUs`). 결함은 아니며 돌아올 수 있음 | 1초까지 `wait`, 그 뒤 `reopen` |
| `locked` | Recover를 누를 때까지 무음. 이유는 `why` | 들을 소리가 있으면 `recover`, 없으면 `wait`, 다시 열어야만 되면 `reopen` |
| `waiting` | 열려 있지만 잠깐 아무 소리도 오지 않음(`supplyHoldMs`를 켰을 때만) | `none` |
| `open` | 정상 | `none` |

- `wait`: 지금 Recover를 누르면 거부된다(`streamNotReady`).
- `reopen`: 장치를 먼저 다시 열고, 그다음 Recover가 필요하다. `restart()`를 부르거나, `close()` 뒤에 `open()`을 부른다. 고장으로 끝난 장치도 `close()` 전의 `open()`은 `busy`다.
- `ownerLost`: `heartbeat()`가 1초 넘게 없었거나 `revoke()`를 불렀다. 출력과 송신이 모두 멈추고(`sendOff`는 `lease` 또는 `controlLost`) 그 뒤의 명령과 `enableSend()`는 모두 거부되므로 다시 열어야 한다. 다시 연 뒤에도 정지 때와 같이 새 Recover가 `applied`로 읽힐 때까지 `enableSend()`는 `false`다(BL-058).
- `why`가 `none`인 `locked`는 연 뒤 아직 Recover를 누르지 않았거나, 방금 잠겨 다음 콜백이 이유를 적기 전이다.
- 멈췄던 드라이버가 돌아온 뒤: `skipStall`이 꺼져 있으면 멈춘 시간만큼 소리가 없으므로(`docs/LIFECYCLE_BL022.md` 6절) 1초 넘게 멈춘 경우 그동안 `reopen`을 안내한다. 켜져 있으면 Recover만으로 된다.
- `sending`과 `sendOff`: 내 소리를 보내는지, 아니면 왜 안 보내는지. 출력이 열린 채 송신만 꺼질 수 있다(`heartbeat()`가 0.25초 늦었을 때 `lease`). 저절로 다시 켜지지 않으므로 사용자에게 알리고, 사용자가 확인하면 `enableSend()`를 부른다.

- `lead`: 설정한 리드(`set`), 쓰는 리드(`used`), 더한 지연(`addedMs`), 이유(`why`). `callback`이면 장치 버퍼 때문에, `varying`이면 지난번에 실제로 온 콜백에 맞춘 것이다. `enough`는 이번에 연 뒤 실제로 온 콜백에 필요한 값이다. DAW처럼 알린 값과 실제가 다르면 `used`와 다를 수 있다. 첫 Recover 전, 연 지 0.5초쯤 뒤에 다르면 `restart()`를 한 번 부르는 것이 좋다.
- `callbackTooLong`: 매 콜백의 끝이 비거나 빌 위험이 있다. `output`은 `open`이고 끊김으로도 세지 않으므로 따로 알려야 한다. Recover로는 낫지 않는다. 자동 보정이 켜져 있으면 콜백 크기가 섞여 온 경우다. `restart()`하면 `leadNeeded`로 열린다(출력은 다시 잠긴다). `leadNeeded`가 0이면 리드로는 안 된다. `output`이 `closed`이면 그 이유로 열지 않은 것이다(`docs/CALLBACK_BL041.md`).
- `overDb`: 참가자들의 합이 최근 1–2초에 출력 천장(0.5)을 최대 몇 dB 넘었는지. 0보다 크면 소리가 찌그러졌거나(기본) 잠깐 줄었다(`P2Config::limiter`). 끊김이 아니므로 다른 값에는 나타나지 않는다. 참가자 음량(`submitMix`의 gain)을 그만큼 낮추도록 안내한다(`docs/LOUDNESS_BL049.md`).
- `outputDb`: 장치에 넘긴 소리에서 최근 0.1–0.2초의 가장 큰 표본(dBFS). 움직이는 레벨 막대용이다. 천장(−6.0) 위로는 올라가지 않으므로 너무 큰지는 `overDb`로 본다. 내 소리 모니터(`setMonitor`)는 들어 있지 않다. 출력이 열려 있지 않으면 −120(`EngineSummary::silent`)이다.
- `inputDb`, `inputFull`, `inputOverDb`: 최근 1–2초의 내 입력 크기, 장치에서 잘렸을 가능성, 앱의 입력 크기 때문에 잘린 정도(dB). 상대에게 찌그러져 들리므로 알려야 한다. 할 일은 서로 다르다(`docs/INPUT_BL053.md` 3절).

참가자마다 `peers[슬롯]`:

| `sound` | 뜻 |
|---|---|
| `none` / `leaving` | 빈 자리 / 나가는 중 |
| `starting` | 추가하거나 장치를 연 뒤 아직 소리가 오지 않음 |
| `playing` | 소리가 옴. 출력이 잠겼거나 음소거했어도 그렇다 |
| `interrupted` | 오다가 끊김. `stream`이 네트워크 쪽의 단계(`gap`, `starved`, `resync`)를 말한다 |

`levelDb`는 그 참가자의 소리가 도착한 크기다(최근 0.1–0.2초의 가장 큰 표본, dBFS). 내가 정한 음량, 팬, 음소거를 적용하기 전이라 음소거한 사람이나 Recover를 누르기 전에도 누가 치고 있는지 보인다. 소리가 없거나 `playing`이 아니면 −120이다. 0 dB보다 클 수 있으므로 막대의 끝에서 자른다. 막대가 순간의 큰 소리를 놓치지 않으려면 0.1초보다 자주 읽는다. 내 입력의 막대는 `input().takePeak(채널)`(지난번에 읽은 뒤의 최댓값, 0–1)을 쓴다. `inputDb`는 1–2초의 값이라 막대로는 느리다.

`waitingMs`는 도착했지만 아직 재생하지 않은 소리의 길이다. 패킷마다 오르내리므로 평균을 내서 보인다. **연주자에서 듣는 사람까지의 전체 지연이 아니다.** 상대 쪽 처리, 네트워크, 양쪽 장치의 지연이 빠져 있다. 전체 지연은 `tools/PathLatency.hpp`의 방법으로 잰다.

## 앱 통합 점검표(2026-12-28)

계약과 문서만 점검했다. 화면 개발은 이 저장소의 일이 아니다.

| 앱에 필요한 것 | 지금 | 빈칸 |
|---|---|---|
| 초기화와 종료 | `EngineHost`, `P2Engine`, `open`·`start`·`close` | — |
| 장치 목록과 선택 | 출력은 `session().list()`, 입력은 `session().listInputs()`(ASIO는 둘이 같은 드라이버 목록). 요청은 `DeviceRequest` | — |
| 실제 장치 객체와 장치 변경 알림 | `jae_juce_device`, `JuceBackend`, `pumpMessages()` | — |
| 장치 재연결 | `summary().action == reopen` → `restart()`, 또는 `close()` 뒤 `open()` → 사용자의 Recover | — |
| 참가자 추가·제거, 연결 상태 | `addRemote`, `removePeer`, `reap`, `peers[].sound`·`stream` | 주소 교환과 인증은 앱의 연결 방식과 함께(엔진 밖) |
| 참가자별 음량, 팬, 음소거 | `submitMix`(`gain`, `pan`, `mute`) | — |
| 입력 레벨과 클리핑 | `summary()`의 입력 크기와 잘림(BL-053, 위 상태 요약 절) | — |
| 출력 레벨과 클리핑 | `outputDb`, `overDb`, 참가자별 `peers[].levelDb` | — |
| 지연과 버퍼 상태 | `lead`, `waitingMs`, `bufferBlocks()`, `advisedBlocks()` | 전체 지연은 시험 도구(`tools/PathLatency.hpp`)에만 있음 |
| 지연 정책 변경 | `setAdaptivePolicy()`는 즉시. 블록과 버퍼는 닫고 다시 열기 | — |
| 복구와 오류 처리 | `output`, `why`, `fault`, `action`, `takeOutage()` | — |
| 화면과 소리의 독립 | 장치 콜백과 송수신 작업자는 앱의 스레드를 기다리지 않음 | 아래 규칙을 앱이 지켜야 함 |

**화면이 느려져도 소리가 끊기지 않으려면** `heartbeat()`를 부르는 소유자 스레드를 화면을 그리는 스레드와 **따로** 둔다(앱의 화면이 JUCE이면 나눌 수 없다. 위 "실제 장치"). 화면 스레드에서 부르면, 화면이 0.25초 멈출 때 송신이 꺼지고 1초 멈출 때 출력이 잠긴다. 이것은 앱이 죽었을 때를 위한 안전장치이므로 시간을 늘려 피하지 않는다. 화면 스레드는 요약의 사본을 읽고 명령을 넘기기만 한다.

입력 목록, 출력 레벨, 참가자별 레벨은 BL-023에서 채웠다(2026-12-28). 값은 콜백이 원자 변수로 남기고 앱이 읽는다. 남은 빈칸은 전체 지연(시험 도구에만 있음)과 엔진 밖의 연결 방식이다. 전체 지연을 재려면 상대와 시험 소리를 주고받아야 하므로 요약에 넣지 않는다.

## 라이선스 영향

엔진은 GPL-3.0-or-later(제안)다. 엔진을 링크한 실행 파일을 배포하면 그 실행 파일 전체가 GPLv3 조건을 따른다. 엔진을 별도 프로세스로 두고 IPC로 연결하는 구조라도, 배포 형태에 따라 결합 여부를 따로 검토해야 한다. 배포 전에 `docs/LICENSING.md`를 확인한다.
