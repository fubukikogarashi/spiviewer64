#!/bin/sh
# Cross-build with zig (pip install ziglang). Produces build/spiviewer64.exe (x64) and build/spihost32.exe (x86).
set -e
cd "$(dirname "$0")"
ZIG="python3 -m ziglang"
mkdir -p build build/obj
# Third-party code (built once): miniz (ZIP) and UnRAR (RAR) for the 64-bit viewer
TP="-Ithirdparty/shim -Ithirdparty/miniz -Ithirdparty/unrar"
for f in miniz miniz_tdef miniz_tinfl miniz_zip; do
  [ -f build/obj/$f.o ] || $ZIG cc -target x86_64-windows-gnu -O2 -w -Ithirdparty/shim -DMINIZ_NO_ARCHIVE_WRITING_APIS -c thirdparty/miniz/$f.c -o build/obj/$f.o
done
[ -f build/obj/cpu_model_stub.o ] || $ZIG cc -target x86_64-windows-gnu -O2 -c thirdparty/shim/cpu_model_stub.c -o build/obj/cpu_model_stub.o
UNRAR="archive arcread blake2s cmddata consio crc crypt dll encname errhnd extinfo extract filcreat file filefn filestr find getbits global hash headers isnt largepage match motw options pathfn qopen rar rarvm rawread rdwrfn rijndael rs rs16 scantree secpassword sha1 sha256 smallfn strfn strlist system threadpool timefn ui unicode unpack volume"
for f in $UNRAR; do
  [ -f build/obj/unrar_$f.o ] || $ZIG c++ -target x86_64-windows-gnu -O2 -std=c++17 -w -Ithirdparty/shim -DRARDLL -DUNRAR -DSILENT -DRAR_SMP -D_UNICODE -DUNICODE -c thirdparty/unrar/$f.cpp -o build/obj/unrar_$f.o
done
# libwebp (WebP decoding; decoder and demux sources only). The *_sse41 files are built for SSE4.1 and
# chosen at run time by libwebp's CPU check.
WEBP="dec/alpha_dec dec/buffer_dec dec/frame_dec dec/idec_dec dec/io_dec dec/quant_dec dec/tree_dec dec/vp8_dec dec/vp8l_dec dec/webp_dec
 demux/demux demux/anim_decode
 dsp/alpha_processing dsp/cpu dsp/dec dsp/dec_clip_tables dsp/filters dsp/lossless dsp/rescaler dsp/upsampling dsp/yuv
 dsp/alpha_processing_sse2 dsp/dec_sse2 dsp/filters_sse2 dsp/lossless_sse2 dsp/rescaler_sse2 dsp/upsampling_sse2 dsp/yuv_sse2
 dsp/alpha_processing_sse41 dsp/dec_sse41 dsp/lossless_sse41 dsp/upsampling_sse41 dsp/yuv_sse41
 utils/bit_reader_utils utils/color_cache_utils utils/filters_utils utils/huffman_utils utils/palette utils/quant_levels_dec_utils
 utils/rescaler_utils utils/random_utils utils/thread_utils utils/utils"
for f in $WEBP; do
  o=build/obj/webp_$(echo $f | tr / _).o
  case $f in *_sse41) EXTRA=-msse4.1 ;; *) EXTRA= ;; esac
  [ -f $o ] || $ZIG cc -target x86_64-windows-gnu -O2 -w $EXTRA -Ithirdparty/libwebp -c thirdparty/libwebp/src/$f.c -o $o
done
TP="$TP -Ithirdparty/libwebp/src"
# the default localization file (lang/ja_jp.txt) built into the viewer
python3 tools/embed_lang.py
COMMON="-std=c++17 -O2 -municode -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers -Wl,--subsystem,windows -s"
$ZIG c++ -target x86_64-windows-gnu $COMMON \
  viewer/main.cpp viewer/util.cpp viewer/spiclient.cpp viewer/decode.cpp viewer/catalog.cpp viewer/imagewin.cpp viewer/theme.cpp viewer/thumbcache.cpp viewer/foldertree.cpp viewer/nativearc.cpp viewer/lzh.cpp viewer/foldericon.cpp viewer/lang.cpp viewer/winlist.cpp build/obj/*.o $TP res/viewer.rc \
  -o build/spiviewer64.exe -lole32 -luuid -lwindowscodecs -lshlwapi -lshell32 -lgdi32 -luser32 -lcomdlg32 -lpsapi -ladvapi32 -ldwmapi -luxtheme -loleaut32 -lcomctl32 -lpowrprof -lwbemuuid -loleaut32
$ZIG c++ -target x86-windows-gnu $COMMON host/spihost32.cpp res/host.rc \
  -o build/spihost32.exe -lole32 -lgdi32 -luser32 -lkernel32
python3 tools/postbuild.py build/spihost32.exe build/spiviewer64.exe
rm -f build/*.pdb
