# 실제 시험, 여기서 시작 (빌드 → 내 장치 → 두 대)

BL-017·BL-018. 이 문서 하나를 위에서 아래로 따라 하면 두 사람의 첫 합주 시험까지 간다. 더 자세한 설명은 단계마다 적은 문서에 있다. **실제 장치와 두 컴퓨터에서는 아직 한 번도 하지 않았다(NOT TESTED).** 막히는 곳이 있으면 그것도 결과다.

| 단계 | 하는 일 | 걸리는 시간 | 누가 |
|---|---|---|---|
| 1 | 프로그램 만들기 | 설치를 빼고 10–30분(추정) | 각자 |
| 2 | 내 장치에서 소리 확인 | 10분 | 각자 |
| 3 | 두 컴퓨터 연결, 256 | 15분 | 함께 |
| 4 | 두 컴퓨터, 128 | 25분 | 함께 |
| 5 | 판정하고 로그 모으기 | 5분 | 함께 |

## 0. 소리와 보안, 먼저 읽기

- **헤드폰을 귀에서 떼고 볼륨을 최소로** 두고 시작한다. 시험 소리는 작은 잡음(−30 dBFS)이다.
- 출력은 항상 잠긴 채 시작한다. `r` + Enter를 눌러야 소리가 난다. **`s` + Enter는 즉시 정지다.**
- `r`을 누르기 전이나 `s`를 누른 뒤에 소리가 나면 **시험을 멈추고** 그 사실을 적는다. 안전 결함이다.
- 4단계까지는 마이크와 악기를 연결하지 않는다.
- 소리는 암호화되지 않는다. 아는 사람과, 시험하는 동안만 연결한다.
- 만든 프로그램은 자기 PC에서만 쓴다. 다른 사람에게 보내지 않는다(`docs/LICENSING.md` 3절). 상대도 1단계를 직접 한다.

## 1. 프로그램 만들기

**설치할 것(한 번만)**

| 프로그램 | 메모 |
|---|---|
| Visual Studio 2022(Community 또는 Build Tools) | 설치 화면에서 "C++를 사용한 데스크톱 개발"을 고른다. CMake도 함께 들어온다 |
| Git for Windows | 기본값 그대로 |
| Python 3 | ASIO를 쓸 때만. 설치 첫 화면에서 "Add to PATH"를 켠다 |
| 장치의 ASIO 드라이버 | 제조사 사이트에서 |
| ASIO SDK(ZIP) | https://www.steinberg.net/asiosdk 에서 각자 받는다. 풀지 않는다 |

**만들기.** 시작 메뉴에서 "명령 프롬프트"(cmd)를 열고 한 줄씩 입력한다. 경로가 길면 실패할 수 있으니 `C:\JamRoom`처럼 짧은 곳을 쓴다.

```bat
git clone -b research/autonomous-audio https://github.com/wjdgkals/JamRoom-AudioEngine.git C:\JamRoom
cd /d C:\JamRoom
tools\windows\build.cmd -AsioSdkZip "C:\받은 위치\asiosdk.zip"
```

ASIO 없이 만들려면 `tools\windows\build.cmd`만 쓴다. 이때는 아래의 `type=asio`를 `type=wasapi-exclusive`로 바꾼다.

- 마지막에 `READY`가 나오면 끝이다. 프로그램은 `C:\JamRoom\out\JamRoomTest`에 있다.
- 만든 뒤 스스로 확인도 한다(약 1분, 소리 없음). `CHECK FAILED`가 나오면 화면의 안내를 따른다.
- `BUILD FAILED`가 나오면 그 아래 `->` 줄이 할 일이다. 같은 명령을 다시 실행하면 이어서 한다.

**두 사람은 같은 커밋이어야 한다.** 이 브랜치는 하루에도 여러 번 바뀐다. 한 사람이 `READY` 아래의 `Commit` 값을 상대에게 알리고, 상대는 그 값으로 맞춘 뒤 다시 만든다.

```bat
cd /d C:\JamRoom
git fetch
git checkout <상대가 알려 준 Commit 값>
tools\windows\build.cmd -AsioSdkZip "C:\받은 위치\asiosdk.zip"
```

## 2. 내 장치 확인 (각자)

DAW, 브라우저, 다른 오디오 프로그램을 닫는다. 앞으로의 명령은 모두 이 폴더에서 한다.

```bat
cd /d C:\JamRoom\out\JamRoomTest
p2win list
```

`type=asio output="..."` 줄에서 장치 이름을 **따옴표 안 그대로** 복사한다.

```bat
p2win probe type=asio device="<장치 이름>" buffer=256
```

`probe`는 소리를 내지 않는다. 첫 줄에서 `rate=48000 buffer=256`인지 본다(그 앞의 `requested_`가 붙은 값은 요청한 값이다). 다르면 제조사 제어판에서 48 kHz, 256으로 바꾸고 다시 한다.

이제 이 컴퓨터 안의 가상 상대와 연결한다. 아래 첫 줄은 작은 창을 하나 띄운다. 그것이 상대이고, 약 2분 반 뒤에 스스로 끝난다. 이어서 둘째 줄을 입력한다.

```bat
start "peer" /min p2pair --allow-network-and-recover peer=127.0.0.1 port=47810 peer_port=47800 block=256 seconds=150 auto=100 quiet=1
p2win pair --allow-network-and-recover peer=127.0.0.1 port=47800 peer_port=47810 type=asio device="<장치 이름>" block=256 seconds=120 log=A1.log
```

`peer answers`가 나온 뒤 5초쯤 기다렸다가 `r` + Enter. 작은 잡음이 끊기지 않고 들리면 된다. 끝날 때까지 둔다.

**통과:** `r` 전에는 조용했고, 그 뒤로 끊김 없이 들렸고, 로그 끝의 `PAIR summary` 줄이 5절의 표를 통과한다. 다음 단계와 같은 프로그램, 같은 로그라서 여기서 읽는 법을 익혀 두면 된다. 통과하지 못하면 6절의 "장치"를 본다. 버퍼별 시험은 `docs/ASIO_TEST_GUIDE_KO.md`에 있고, 첫 합주 뒤에 해도 된다.

## 3. 두 대 연결, 256

**주소.** 같은 공유기면 `ipconfig`의 IPv4 주소를 쓴다. 인터넷이면 두 사람이 같은 VPN에 들어가 VPN이 준 IPv4 주소를 쓴다(권장). 다른 방법은 `docs/PAIR_TEST_GUIDE_KO.md` 2절이다. 유선으로 연결한다. **첫 시험은 같은 공유기에서 하는 것이 가장 좋다.** 회선 문제와 엔진 문제를 가를 수 있다.

두 사람이 같은 명령을 쓰고, `peer=`에는 **상대의** 주소를 적는다. 로그 이름은 한 사람이 `A`, 다른 사람이 `B`로 한다.

```bat
p2win pair --allow-network-and-recover peer=<상대 IPv4> type=asio device="<장치 이름>" block=256 seconds=600 log=P1-A.log
```

1. Windows 방화벽이 물으면 "개인 네트워크"만 허용한다.
2. 첫 줄 `PAIR build commit=`이 두 사람 모두 같은지 확인한다. 다르면 1단계로 돌아간다.
3. `peer answers`가 나오면 **두 사람 모두** `r` + Enter. `recover applied (output open)`이 나와야 한다. `nothing to play from the peer yet`이면 몇 초 뒤 다시 누른다.
4. 상대의 작은 잡음이 들리면 그대로 10분 둔다.
5. 도중에 소리가 없어지면 시각을 적고, 화면의 `app ... action=` 안내대로 한다(6절). **`r`을 몇 번 눌렀는지도 결과다.**

- 먼저 끝내려면 `q` + Enter. Ctrl+C나 창 닫기도 같은 뜻으로 받아 요약을 쓰고 끝나지만, `q`가 가장 확실하다.
- 시험 창을 클릭해 글자가 선택되면 화면이 멈춘 것처럼 보인다. 소리와 로그 파일은 계속된다. Enter를 누르면 화면도 이어진다.
- 시험하는 동안 PC가 절전으로 들어가지 않도록 프로그램이 요청한다(로그의 `keep_awake=1`). `0`이면 Windows 설정에서 절전을 끈다. 노트북은 덮개를 닫지 않고 전원을 연결한다.

## 4. 두 대, 128

3절을 통과하지 못했어도 로그를 보관하고 한 번은 해 본다. 버퍼를 128로 바꾸는 것 말고는 아무것도 바꾸지 않는다.

```bat
p2win pair --allow-network-and-recover peer=<상대 IPv4> type=asio device="<장치 이름>" block=128 seconds=1200 log=P3-A.log
```

`device_open` 줄의 `buffer=`가 128인지 본다. 다르면 제조사 제어판에서 바꾼다. 20분을 하는 이유는 두 컴퓨터의 시계 차이 때문에 몇 분 뒤에야 나타나는 문제를 보기 위해서다.

## 5. 판정

로그의 끝에 있는 `PAIR summary` 줄을 **두 사람 것 모두** 본다. 이 기준은 `ACCEPTANCE.md` 4절을 이 로그에서 읽는 방법이며, 새 기준이 아니다.

| 줄 | 통과 | 아니면 |
|---|---|---|
| `summary time` | `output_open_s`가 시험 시간과 비슷하다(시작할 때 기다린 몇 초만 적다) | 출력이 잠겨 있던 시간이 있다. 다음 줄을 본다 |
| `summary locks` | `no_ready_sources`, `deadline`, `fault`, `stopped`, `other` 모두 0 | `r`을 누를 때까지 무음이었다. **가장 큰 문제** |
| `summary quality` | `original_pct=100.000`, `interruptions=0` | 끊기거나 잃은 소리가 있다. `longest_clean_s`와 함께 적는다 |
| `summary sending` | `silent_while_open_s=0.0` | 내 소리가 상대에게 무음으로 갔다 |
| `summary quality_output` | `over_ceiling_ms=0.0` | 합친 소리가 너무 컸다 |
| 귀로 | 끊김, 클릭, 잡음이 없다 | 시각을 적는다. **로그가 통과여도 들렸으면 통과가 아니다** |

- 지연은 `summary latency`의 `mean_of_both_ms`다(컴퓨터와 회선의 몫, 장치의 변환 시간 제외). 통과·실패를 정하지 않고 값만 적는다. SYNCROOM의 화면에 나오는 값과 비교하지 않는다. 비교하는 방법은 `docs/SYNCROOM_COMPARE_KO.md`뿐이다.
- **실패도 정상적인 결과다.** 통과할 때까지 되풀이하지 않는다. 같은 조건은 두 번까지만 하고 두 로그를 모두 남긴다.

**다음으로 가도 되는가**

| 결과 | 다음 |
|---|---|
| 3절과 4절 모두 통과 | 실제 악기(`docs/PAIR_TEST_GUIDE_KO.md` 4절 P6), 그다음 인터넷(P4) |
| 256만 통과 | 악기와 인터넷은 256으로 한다. 128의 로그는 분석한다 |
| 256도 실패, 무음이 저절로 돌아왔거나 `r`로 돌아왔다 | 로그를 모으고 `docs/PAIR_TEST_GUIDE_KO.md` 4절의 P5 구성(`adapt=1 hold_ms=500 conceal=1`, 양쪽 모두)으로 한 번 비교한다 |
| 소리가 돌아오지 않거나 0절의 안전 결함 | 멈춘다. 로그를 모은다 |

**모을 것:** 두 사람의 로그 파일 모두(`A1.log`, `P1-*.log`, `P3-*.log`), 유선·무선과 연결 방법, 장치 모델과 드라이버 버전, 들은 소리와 시각. 로그에는 주소, 장치 이름, 사용자 이름이 없다. 이름, 주소, 위치는 적지 않는다. **`jamroom-build.log`에는 내 PC의 경로가 있으므로 공개된 곳에 올리지 않는다.**

## 6. 문제가 생기면, 이 순서로

한 번에 한 가지만 하고, 해결되면 멈춘다. 무엇으로 해결됐는지 적는다.

| 순서 | 할 일 | 언제 |
|---|---|---|
| 1 | `s` | 소리가 크거나 이상할 때. 항상 먼저 |
| 2 | 화면의 `app output=... action=...`을 본다. `wait`는 기다린다. `recover`는 `r`. `reopen`은 `t`, 그다음 `r` | 소리가 없을 때 |
| 3 | 두 사람 모두 `q`로 끝내고 다시 시작한다. `log=`의 이름을 바꾼다 | 2가 두 번 듣지 않을 때 |
| 4 | 다른 프로그램을 닫고, 장치를 뽑았다 꽂고, 256으로 돌아간다 | 3이 듣지 않을 때 |
| 5 | 컴퓨터를 다시 켜고 2단계(내 장치)부터 다시 한다 | 4가 듣지 않을 때 |
| 6 | 멈추고 로그를 모은다 | 5가 듣지 않을 때 |

| 화면 | 뜻과 할 일 |
|---|---|
| **연결** `hint no answer from the peer` | 상대가 켰는지, 주소가 맞는지, 상대의 방화벽이 UDP를 허용하는지 |
| `hint packets come from another address or port` | 공유기가 주소를 바꾼다. VPN을 쓴다 |
| `recover refused` | 상대가 아직 답하지 않았다. `peer answers`를 기다린다 |
| **장치** `error=device open` | 다른 프로그램이 장치를 쓰고 있다. 닫는다. 이름의 철자와 48 kHz 설정도 확인한다 |
| `device_fault`, `device open but silent` | 드라이버가 멈췄거나, 시험 중에 버퍼·샘플레이트가 바뀌었거나, 장치가 빠졌다. `t`, 그다음 `r`. 시험 중에는 제조사 제어판을 바꾸지 않는다. 바꾸지 않았는데 연 직후마다 나오면 그것도 적는다 |
| `error=daw_bridge_active` | DAW에서 JamRoom Bridge를 끈다 |
| **파일** `log file exists already` | 앞 결과를 지우지 않으려고 멈춘 것이다. `log=`의 이름을 바꾼다 |

## 7. 그다음

| 하고 싶은 것 | 문서 |
|---|---|
| 악기, 인터넷, 스테레오, 케이블로 지연 재기 | `docs/PAIR_TEST_GUIDE_KO.md` 4절, 7a절 |
| 세 대에서 여섯 대 | 같은 문서 4a절 |
| ASIO 버퍼 64·128·256 | `docs/ASIO_TEST_GUIDE_KO.md` |
| DAW에서 플러그인으로 | `docs/DAW_TEST_GUIDE_KO.md`. 플러그인은 `out\JamRoomTest\JamRoom Bridge.vst3` |
| SYNCROOM과 비교 | `docs/SYNCROOM_COMPARE_KO.md` |

**확인한 것:** 두 프로그램의 연결과 로그는 한 컴퓨터의 가상 장치에서만 확인했다. 만드는 명령은 Windows 실행기(CI)에서 끝까지 성공했다(52387257727, 52404411938, ASIO 포함). 실제 PC에 설치하는 과정, 실제 드라이버, 두 컴퓨터의 방화벽은 확인하지 못했다.
