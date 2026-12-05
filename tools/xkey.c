/* xkey.c: press a key or click on an X display through XTest (development: drive the port's in-game
 * menu or the launcher in a headless Xvfb run, where there is no keyboard or mouse to use).
 *   xkey F10            one press of F10 on $DISPLAY
 *   xkey Insert         any X keysym name (XStringToKeysym)
 *   xkey click X Y      left click at pixel (X, Y) of the display
 * Build: cc -O2 -o xkey tools/xkey.c $(pkg-config --cflags --libs x11 xtst) */
#include <X11/Xlib.h>
#include <X11/extensions/XTest.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <keysym> [more keysyms]\n", argv[0]);
        return 2;
    }
    Display* display = XOpenDisplay(nullptr);
    if (!display) {
        fprintf(stderr, "xkey: cannot open %s\n", XDisplayName(nullptr));
        return 1;
    }
    if (argc >= 4 && !strcmp(argv[1], "click")) {
        const int x = atoi(argv[2]), y = atoi(argv[3]);
        XTestFakeMotionEvent(display, -1, x, y, 0);
        XTestFakeButtonEvent(display, 1, True, 0);
        XTestFakeButtonEvent(display, 1, False, 0);
        XFlush(display);
        XCloseDisplay(display);
        printf("xkey: clicked %d,%d\n", x, y);
        return 0;
    }
    int status = 0;
    for (int i = 1; i < argc; ++i) {
        const KeySym symbol = XStringToKeysym(argv[i]);
        const KeyCode code = symbol == NoSymbol ? 0 : XKeysymToKeycode(display, symbol);
        if (!code) {
            fprintf(stderr, "xkey: no keycode for %s\n", argv[i]);
            status = 3;
            continue;
        }
        XTestFakeKeyEvent(display, code, True, 0);
        XTestFakeKeyEvent(display, code, False, 0);
        XFlush(display);
        printf("xkey: pressed %s\n", argv[i]);
    }
    XCloseDisplay(display);
    return status;
}
