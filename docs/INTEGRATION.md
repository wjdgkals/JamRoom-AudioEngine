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

- 엔진 변경은 이 저장소에서만 한다. 사용하는 쪽은 submodule 커밋만 올리고, 올린 커밋의 CI 결과를 함께 기록한다.
- 사용하는 쪽에서 엔진 파일을 고치지 않는다. 필요한 변경은 이 저장소에 먼저 반영한다.
- 공개 범위: 공개 저장소의 커밋을 비공개 저장소가 참조할 수 있다. 반대 방향(공개 저장소가 비공개 코드를 참조)은 하지 않는다.

## 라이선스 영향

엔진은 GPL-3.0-or-later(제안)다. 엔진을 링크한 실행 파일을 배포하면 그 실행 파일 전체가 GPLv3 조건을 따른다. 엔진을 별도 프로세스로 두고 IPC로 연결하는 구조라도, 배포 형태에 따라 결합 여부를 따로 검토해야 한다. 배포 전에 `docs/LICENSING.md`를 확인한다.
