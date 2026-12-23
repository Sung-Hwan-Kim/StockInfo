#!/usr/bin/env bash
# 데비안 패키지(.deb, amd64) 만들기
#   사용법: packaging/debian/build_deb.sh <Qt 폴더(gcc_64)> <결과 파일.deb> [소스 폴더]
#
# 데비안 12의 Qt(6.4)와 우분투 22.04의 Qt(6.2)는 이 앱에 필요한 버전(6.5 이상)보다 낮아서 Qt를 패키지에 함께 넣는다.
#   /opt/stockinfo/                 프로그램, Qt 라이브러리와 플러그인
#   /usr/bin/stockinfo              실행 명령 (링크)
#   /usr/share/applications, icons  프로그램 메뉴 항목과 아이콘
# 나머지 시스템 라이브러리는 dpkg-shlibdeps가 찾아 패키지 의존성으로 적는다.
# 필요한 버전은 빌드한 배포판을 따르므로, 지원 대상 중 라이브러리가 가장 오래된 우분투 22.04에서 만든다.
# (데비안 12에서 만들면 libx11-xcb1, libzstd1 버전이 높게 적혀 우분투 22.04에 설치되지 않는다)
set -euo pipefail

if [ $# -lt 2 ]; then
    echo "사용법: $0 <Qt 폴더> <결과 파일.deb> [소스 폴더]" >&2
    exit 2
fi
here=$(cd "$(dirname "$0")" && pwd)
qt=$(realpath "$1")
out=$(realpath -m "$2")
src=$(realpath "${3:-$here/../..}")

umask 022
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
root="$work/root"
app="$root/opt/stockinfo"

version=$(sed -n 's/^project(StockInfo VERSION \([0-9.]*\).*/\1/p' "$src/CMakeLists.txt")
[ -n "$version" ] || { echo "CMakeLists.txt에서 버전을 찾지 못했습니다" >&2; exit 1; }

# ── 빌드 ──
cmake -S "$src" -B "$work/build" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$qt" \
    -DCMAKE_INSTALL_PREFIX=/opt/stockinfo \
    -DCMAKE_INSTALL_RPATH='$ORIGIN/../lib'
cmake --build "$work/build"
DESTDIR="$root" cmake --install "$work/build" --strip

# 메뉴 항목과 아이콘은 시스템 폴더로
mkdir -p "$root/usr/bin" "$root/usr/share"
mv "$app/share/applications" "$app/share/icons" "$root/usr/share/"
rmdir "$app/share"
sed -i 's/^Exec=.*/Exec=stockinfo/' "$root/usr/share/applications/stockinfo.desktop"
ln -s /opt/stockinfo/bin/StockInfo "$root/usr/bin/stockinfo"

# ── Qt 플러그인과 라이브러리 ──
plugins=(
    platforms/libqxcb.so
    platforminputcontexts/libcomposeplatforminputcontextplugin.so
    platforminputcontexts/libibusplatforminputcontextplugin.so
    platformthemes/libqxdgdesktopportal.so
    imageformats/libqgif.so
    imageformats/libqico.so
    imageformats/libqjpeg.so
    networkinformation/libqglib.so
    networkinformation/libqnetworkmanager.so
    tls/libqcertonlybackend.so
    tls/libqopensslbackend.so
)
for p in "${plugins[@]}"; do
    install -D -m 644 "$qt/plugins/$p" "$app/plugins/$p"
done
printf '[Paths]\nPrefix = ..\n' > "$app/bin/qt.conf"

deps=$(LD_LIBRARY_PATH="$qt/lib" ldd "$app/bin/StockInfo" "${plugins[@]/#/$qt/plugins/}")
if grep -q 'not found' <<< "$deps"; then
    echo "찾지 못한 라이브러리가 있습니다:" >&2
    grep 'not found' <<< "$deps" | sort -u >&2
    exit 1
fi
mkdir -p "$app/lib"
awk '$2 == "=>" && $3 ~ /^\// { print $1, $3 }' <<< "$deps" | sort -u | while read -r name path; do
    path=$(realpath "$path")
    case "$path" in
        "$qt"/lib/*) install -m 644 "$path" "$app/lib/$name" ;;
    esac
done
ls "$app/lib"

# ── 의존성 ──
mkdir -p "$work/shlib/debian"
printf 'Source: stockinfo\n\nPackage: stockinfo\nArchitecture: amd64\n' > "$work/shlib/debian/control"
mapfile -t elf < <(find "$app" -type f \( -name '*.so*' -o -name StockInfo \))
depends=$(cd "$work/shlib" && dpkg-shlibdeps -O --ignore-missing-info -l"$app/lib" "${elf[@]}" 2> "$work/shlib.log") \
    || { cat "$work/shlib.log" >&2; exit 1; }
depends=${depends#shlibs:Depends=}
[ -n "$depends" ] || { echo "의존성을 찾지 못했습니다" >&2; exit 1; }

# ── 패키지 정보 ──
doc="$root/usr/share/doc/stockinfo"
mkdir -p "$doc" "$root/DEBIAN"
cat > "$doc/copyright" << 'TEXT'
StockInfo
  https://github.com/Sung-Hwan-Kim/StockInfo

함께 들어 있는 라이브러리 (/opt/stockinfo/lib, /opt/stockinfo/plugins)
  Qt 6    LGPL-3.0, https://www.qt.io/  (전문: /usr/share/common-licenses/LGPL-3)
          동적으로 링크하므로 같은 버전의 다른 Qt 빌드로 바꿔 쓸 수 있습니다.
          소스: https://download.qt.io/archive/qt/
  ICU     Unicode License, https://icu.unicode.org/
TEXT
# 시세 조회(HTTPS)용 OpenSSL은 실행 중에 불러오므로 dpkg-shlibdeps가 찾지 못한다
cat > "$root/DEBIAN/control" << TEXT
Package: stockinfo
Version: $version
Section: utils
Priority: optional
Architecture: amd64
Depends: $depends, libssl3, ca-certificates
Recommends: fonts-noto-cjk | fonts-nanum
Installed-Size: $(du -sk --exclude=DEBIAN "$root" | cut -f1)
Maintainer: Sung-Hwan-Kim <Sung-Hwan-Kim@users.noreply.github.com>
Homepage: https://github.com/Sung-Hwan-Kim/StockInfo
Description: 코스피 · 코스닥 지수와 관심 종목 시세 뷰어
 코스피 · 코스닥 지수와 관심 종목의 시세를 실시간으로 보여 줍니다.
 종목을 더블클릭하면 차트(일 · 주 · 월봉), 보조지표, 재무 정보를 볼 수 있습니다.
 .
 시세 출처: 네이버 금융 (비공식 공개 API). 표시되는 값은 참고용입니다.
TEXT
(cd "$root" && find opt usr -type f -print0 | sort -z | xargs -0 md5sum) > "$root/DEBIAN/md5sums"

mkdir -p "$(dirname "$out")"
dpkg-deb --root-owner-group -Zxz --build "$root" "$out"
dpkg-deb --info "$out"
