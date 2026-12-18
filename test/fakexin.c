// Fake libXinerama.so.1 for testing display layouts under Wine (no RANDR on the X server):
//   gcc -shared -fPIC -O2 -o libXinerama.so.1 fakexin.c
//   Xvfb :94 -screen 0 5200x2200x24 -extension RANDR &
//   FAKEXIN=layout.txt LD_LIBRARY_PATH=<dir> DISPLAY=:94 wine spiviewer64.exe
// layout.txt: one display per line "width height x y" in X coordinates (not negative), the first
// line is the main display. The file is read on every query: after changing it, a display change
// (ChangeDisplaySettingsExW with CDS_RESET) makes Wine read it again while programs run.
#include <stdio.h>
#include <stdlib.h>
typedef struct { int screen_number; short x_org, y_org, width, height; } XineramaScreenInfo;
typedef int Bool;
Bool XineramaQueryExtension(void* d, int* e, int* er) { *e = 0; *er = 0; return 1; }
int XineramaQueryVersion(void* d, int* ma, int* mi) { *ma = 1; *mi = 1; return 1; }
Bool XineramaIsActive(void* d) { return 1; }
XineramaScreenInfo* XineramaQueryScreens(void* d, int* n) {
    const char* f = getenv("FAKEXIN"); FILE* fp = f ? fopen(f, "r") : NULL;
    XineramaScreenInfo* s = calloc(16, sizeof *s); int c = 0, x, y, w, h;
    while (fp && c < 16 && fscanf(fp, "%d %d %d %d", &w, &h, &x, &y) == 4) { s[c].screen_number = c; s[c].x_org = x; s[c].y_org = y; s[c].width = w; s[c].height = h; c++; }
    if (fp) fclose(fp); *n = c; return s;
}
