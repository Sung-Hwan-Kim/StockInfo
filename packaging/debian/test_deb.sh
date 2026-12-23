#!/usr/bin/env bash
# .deb를 설치 → 실행 → 삭제해 보는 점검 (빈 데비안/우분투 컨테이너에서 root로 실행)
#   사용법: packaging/debian/test_deb.sh <패키지.deb> <화면을 저장할 폴더>
set -euo pipefail

deb=$(realpath "$1")
shots=$(realpath -m "$2")
mkdir -p "$shots"
export DEBIAN_FRONTEND=noninteractive LC_ALL=C.UTF-8 TZ=Asia/Seoul
# /usr/bin/stockinfo 링크로 실행하면 프로세스 이름도 stockinfo가 된다
running() { pgrep -u tester -i -x stockinfo > /dev/null; }
fail() { echo "::error::$(. /etc/os-release && echo "$PRETTY_NAME"): $*"; exit 1; }

# 설치 (사용자가 하는 방법 그대로). 점검 도구보다 먼저 설치해야 빠진 의존성이 드러난다
apt-get update -q
apt-get install -y -q "$deb" > "$shots/install.log" 2>&1 || { tail -30 "$shots/install.log"; fail "설치하지 못했습니다"; }
dpkg -s stockinfo | grep -E '^(Status|Version)'
dpkg -V stockinfo || fail "설치된 파일이 패키지와 다릅니다"

libs=$(ldd /opt/stockinfo/bin/StockInfo $(find /opt/stockinfo/plugins -name '*.so'))
grep 'not found' <<< "$libs" && fail "라이브러리가 빠졌습니다"
grep 'libQt6' <<< "$libs" | grep -v ' /opt/stockinfo/' && fail "패키지 밖의 Qt를 씁니다"

# 실행 (일반 사용자, 가상 화면)
apt-get install -y -q --no-install-recommends xvfb xdotool imagemagick procps > /dev/null 2>&1
useradd -m tester
Xvfb :99 -screen 0 1600x1000x24 > /dev/null 2>&1 &
export DISPLAY=:99
sleep 2
runuser -u tester -- env HOME=/home/tester XDG_RUNTIME_DIR= stockinfo > "$shots/app.log" 2>&1 &

# 창 제목에 지수가 나오면 HTTPS 시세 조회까지 된 것이다 ("코스피 5,176.39 ▼2.15% · ...")
title=""
for _ in $(seq 1 40); do
    for w in $(xdotool search --onlyvisible --name '주식 정보' 2>/dev/null || true); do
        title=$(xdotool getwindowname "$w" 2>/dev/null || true)
    done
    grep -qE '코스피 [0-9]' <<< "$title" && break
    sleep 1
done
sleep 3
import -window root "$shots/main.png"
cat "$shots/app.log"
running || fail "프로그램이 종료되었습니다"
grep -qE '코스피 [0-9]' <<< "$title" || fail "시세를 받지 못했습니다 (창 제목: '$title')"
echo "창 제목: $title"

# 첫 종목을 더블클릭해 상세 창 열기
xdotool mousemove 500 360 click --repeat 2 --delay 100 1
sleep 8
import -window root "$shots/detail.png"
xdotool search --name '종목 상세' > /dev/null || fail "상세 창이 열리지 않았습니다"
xdotool key Escape
sleep 1

# Ctrl+Q로 끝내면 설정이 사용자 폴더에 저장된다
xdotool mousemove 800 600 click 1
xdotool key ctrl+q
for _ in $(seq 1 10); do running || break; sleep 1; done
running && fail "Ctrl+Q로 종료되지 않습니다"
[ -f /home/tester/.config/StockInfo/StockInfo/StockInfo.ini ] || fail "설정 파일이 저장되지 않았습니다"

# 삭제하면 설정만 남고 프로그램은 모두 지워진다
apt-get remove -y -q stockinfo > /dev/null 2>&1
for p in /opt/stockinfo /usr/bin/stockinfo /usr/share/applications/stockinfo.desktop; do
    if [ -e "$p" ] || [ -L "$p" ]; then fail "삭제한 뒤에 남은 파일: $p"; fi
done
echo "점검 통과: $(. /etc/os-release && echo "$PRETTY_NAME")"
