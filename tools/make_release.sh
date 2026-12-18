#!/bin/bash
# Makes the release package dist/spiviewer64_<version>.zip from a built tree (run ./build.sh first).
#   dist/spiviewer64/            the folder inside the zip
#     spiviewer64.exe spihost32.exe
#     README.txt LICENSE.txt NOTICE.txt SECURITY.txt   (UTF-8 with BOM, CRLF: readable in Notepad)
#     lang/*.txt                 localization files
#     licenses/LICENSE-*.txt     third-party license texts
#     src/                       the source tree (the files git tracks; without git: the tree minus
#                                build/, dist/ and the test data)
# The version is taken from APP_VERSION in viewer/app.h.
set -e
cd "$(dirname "$0")/.."
VER=$(sed -n 's/^#define APP_VERSION L"\(.*\)"/\1/p' viewer/app.h)
[ -n "$VER" ] || { echo "APP_VERSION not found"; exit 1; }
for f in build/spiviewer64.exe build/spihost32.exe; do [ -f "$f" ] || { echo "$f missing: run ./build.sh"; exit 1; }; done
OUT=dist/spiviewer64
rm -rf "$OUT" "dist/spiviewer64_$VER.zip"
mkdir -p "$OUT/lang" "$OUT/licenses" "$OUT/src"
cp build/spiviewer64.exe build/spihost32.exe "$OUT/"
for f in README.txt LICENSE.txt NOTICE.txt SECURITY.txt; do
  python3 -c 'import sys; t=open(sys.argv[1],encoding="utf-8-sig").read().replace("\r\n","\n").replace("\n","\r\n"); open(sys.argv[2],"w",encoding="utf-8-sig",newline="").write(t)' "$f" "$OUT/$f"
done
cp lang/*.txt "$OUT/lang/"
cp thirdparty/miniz/LICENSE "$OUT/licenses/LICENSE-miniz.txt"
cp thirdparty/unrar/license.txt "$OUT/licenses/LICENSE-unrar.txt"
{ cat thirdparty/libwebp/COPYING; printf '\n\n----------------------------------------------------------------------\nPATENTS\n\n'; cat thirdparty/libwebp/PATENTS; } > "$OUT/licenses/LICENSE-libwebp.txt"
if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
  git ls-files -z | tar --null -T - -cf - | tar -xf - -C "$OUT/src"
else
  tar cf - --exclude=./build --exclude=./dist --exclude=./test/data --exclude='./test/*.exe' \
    --exclude='./test/*.pdb' --exclude='./test/*.ini' --exclude=./test/lang --exclude=./test/sec_test --exclude=./.git . | tar xf - -C "$OUT/src"
fi
(cd dist && zip -qr "spiviewer64_$VER.zip" spiviewer64)
echo "dist/spiviewer64_$VER.zip"
