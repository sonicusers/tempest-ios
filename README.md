# Tempest iOS (실험 단계)

창세기전 템페스트(Windows판)를 iPhone에서 실행하기 위한 프로젝트입니다. 원본 `dllmain.dll`(32비트 x86 엔진)을
인터프리터로 그대로 실행하고, Win32/DirectDraw/DirectShow/DirectSound 호출만 앱이 대신 처리합니다.
Wine이나 JIT가 필요 없어서 일반 iOS 기기(사이드로딩)에서 동작하도록 설계했습니다.

> 상태: PC(리눅스 x86)에서는 인트로 → 타이틀 → 게임 시작 → 대사 장면까지 실행 확인.
> **iOS 앱(`ios/`)은 아직 한 번도 컴파일/실행해 보지 못했습니다.** 첫 빌드에서 오류가 날 수 있습니다.

## 구성
- `core/` 플랫폼 독립 코어 (x86 인터프리터, PE 로더, Win32/DirectX HLE, 네이티브 최적화). `host.h`가 플랫폼 인터페이스
- `ios/` iOS 셸 (UIKit 화면, 터치 입력, AVFoundation 음악/효과음/동영상), `build.sh`, `Info.plist`
- `tools/convert_videos.py` 동영상 변환 (Indeo 5 AVI → H.264)
- `.github/workflows/ios.yml` GitHub Actions에서 서명 없는 IPA 빌드

## 빌드
GitHub에 올린 뒤 Actions의 "Build unsigned IPA"를 실행하면 `Tempest-unsigned-ipa` 아티팩트로 IPA가 나옵니다.
로컬(macOS): `./ios/build.sh` → `ios/build/Tempest.ipa`. 서명은 AltStore / Sideloadly 등으로 하세요.

## 게임 데이터 준비
1. 원본 게임 압축을 풉니다 (`dllmain.dll`, `CD1`~`CD4` 폴더가 보이는 폴더).
2. 동영상: GitHub Actions 빌드에는 FFmpeg(AVI + Indeo 5 디코더만)가 함께 빌드되어, `.zmp` 원본을 변환 없이 직접 재생합니다
   (`ios/build_ffmpeg.sh`, `ios/video_ffmpeg.c`). 로컬 빌드는 `./ios/build_ffmpeg.sh`를 먼저 실행하세요. 변환한 `.mp4`가 있으면 그쪽을 우선 사용합니다.
   (아래 PC 변환은 선택 사항입니다) 동영상 변환(PC에서): `python3 tools/convert_videos.py <게임 폴더>` (ffmpeg 필요, 59개 파일, 수 분 이내).
   변환하지 않으면 동영상은 건너뛰고 게임은 진행됩니다.
3. iPhone의 Files 앱 → 이 iPhone → Tempest 폴더에 게임 폴더를 복사합니다. 폴더 안에 `dllmain.dll`이 있으면 됩니다
   (`Tempest/dllmain.dll` 또는 `Tempest/Tempest/dllmain.dll` 모두 인식). 전체 약 2.4GB + 변환된 mp4.
   앱을 실행하면 시작 화면이 뜨고, `템페스트 시작하기 ▶`로 게임을 시작합니다. 다른 위치의 폴더를 쓰려면 `게임 폴더 선택...`으로 고르면 됩니다(선택한 폴더는 기억됩니다).
4. 앱을 실행합니다. 세이브는 게임 폴더의 `save/`에 만들어집니다.

## 조작
- 터치 = 마우스 (화면을 누르면 클릭, 드래그하면 커서 이동)
- 우상단 `ESC`: 동영상/컷신 건너뛰기에 사용
- 우상단 `CD1~4`: 삽입된 CD 변경. 게임이 "N막 CD를 넣어주십시오"를 띄우면 해당 번호로 맞춰 주세요

## 문제 진단
- 화면 좌상단 작은 글씨(HUD): `frame`(그려진 프레임 수), `Minstr/s`(초당 실행 명령 수), `eip`(엔진이 실행 중인 주소), `vm: running/STOPPED`
  - 화면이 멈췄을 때 `frame`이 계속 늘면 엔진은 돌고 있는 것(느림/입력 대기), 안 늘고 `STOPPED`면 엔진이 멈춘 것
- 로그의 `[status]` 줄에 `phone-vol`은 iPhone 자체 볼륨(음량 버튼, 0.20 = 20%)이고 앱에서 바꿀 수 없습니다. `game-vol`은 게임이 DirectShow로 요청한 BGM 볼륨(참고용, 재생 음량에는 적용하지 않음)입니다
- BGM 로그: `[Graph#N Run/Stop]` 줄에 호출한 게임 코드 주소(from)가 찍힙니다. `ignored`는 이미 교체된 이전 곡의 Stop을 무시했다는 뜻입니다
- 로그 파일: Files 앱 → 이 iPhone → Tempest(앱 폴더) → `tmu_log.txt`. 멈추면 이 파일을 공유해 주세요
- 우상단 `DUMP` 버튼: 엔진의 현재 상태(레지스터, 최근 호출 32개, 스레드)를 `tmu_log.txt`에 기록. 화면이 멈췄을 때 누르고 로그를 보내 주세요 (3초간 아무것도 안 그리는데 CPU만 쓰면 자동 기록)
- 엔진이 모르는 호출을 만나도 멈추지 않고 로그만 남기고 계속 진행하도록 바꿨습니다

## GDI (core/gdi.inc)
`CreateDIBSection`, 메모리 DC, `GetObjectA`, `StretchBlt`/`BitBlt`, DirectDraw 서피스 `GetDC/ReleaseDC`를 구현했습니다 (DIB는 게임 메모리에 있는 평범한 픽셀 버퍼라서 복사만 하면 됩니다).

## 네이티브 최적화 (core/native.inc)
인터프리터가 느린 핫스팟을 C로 대체합니다 (`TMU_VERIFY=1`로 원본 게임 코드 결과와 화면 메모리를 비교 검증 가능).
- 0x10012f80 스프라이트 블렌딩, 0x10037660 / 0x100376a0 / 0x10037770 타일(48x32) 복사 3종
- 검증: 오프닝~대성당 연출까지 약 8만 6천 회 호출을 비교해 불일치 0건
- 효과: 게임 시작~대성당 연출까지 CPU 시간 104초 → 45초 (x86 샌드박스 측정)

## 알려진 한계 (정직하게)
- iOS 앱 빌드와 실행은 미검증. 특히 AVFoundation 쪽(음악, 효과음, 동영상)은 코드만 작성한 상태
- iPhone에서의 속도는 미측정. PC에서는 오프닝 구간이 프레임당 약 0.3M 명령이지만 장면에 따라 약 2M까지 올라감
- 효과음은 DirectSound 버퍼를 재생할 때마다 AVAudioPlayer를 만드는 단순한 방식이라 지연이 있을 수 있음. 실제 게임에서 효과음이 호출되는 것은 아직 PC에서도 확인하지 못함
- 맵 이동, 전투 등 컷신/대사 이후 구간은 검증하지 못함
- x87 부동소수점을 `double`로 처리하므로 원본과 미세하게 다를 수 있음

## PC에서 실행 (개발용)
```
gcc -O2 -w -o tmu core/x86.c core/main.c core/host_stub.c -lm
TMU_TRACE=1 ./tmu <게임 폴더>
```
환경변수: `TMU_INPUT`(입력 스크립트), `TMU_FRAMES`/`TMU_DUMP_EVERY`(화면 덤프), `TMU_STATS`, `TMU_PROF`, `TMU_VERIFY`(네이티브 최적화 검증) 등. 동영상은 PC에서 ffmpeg를 파이프로 사용합니다.

## 변경 기록 (효과음/보이스 수정)
- 전투 효과음/보이스가 안 나던 원인: `mmioDescend`가 RIFF 청크의 `dwDataOffset`을 형식 ID 뒤(+12)로 돌려줬는데, Windows 규칙은 형식 ID 앞(+8)입니다. 엔진의 WAV 로더(0x10032050)가 `dwDataOffset + 4`로 이동한 뒤 `data` 청크를 찾는데, 4바이트 어긋나서 실패했고 그 결과 DirectSound 보조 버퍼가 한 번도 만들어지지 않았습니다.
- `core/audio.inc`: `dwDataOffset = 헤더 위치 + 8`로 수정하고, 디센드 후 파일 위치는 형식 ID 뒤로, `mmioAscend`는 `dwDataOffset + cksize`로 정리
- 검증: `tests/test_mmio.c`로 엔진의 로딩 순서를 재현해 `eff/*.pak` 안의 WAV 604개를 읽고 데이터가 바이트 단위로 일치함을 확인 (수정 전에는 첫 항목부터 청크 탐색 실패)
