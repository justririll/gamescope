#define _POSIX_C_SOURCE 200809L
#include <X11/Xlib.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <string.h>

static void tick(struct timespec *t, uint64_t ns)
{
    t->tv_nsec += (long)ns;
    if (t->tv_nsec >= 1000000000L) {
        ++t->tv_sec;
        t->tv_nsec -= 1000000000L;
    }
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, t, NULL);
}

int main(int argc, char **argv)
{
    Display *d = XOpenDisplay(NULL);
    if (!d) return 2;
    const int screen = DefaultScreen(d);
    const int large = argc==2 && !strcmp(argv[1],"1080");
    const int w = large ? 1920 : 640, h = large ? 1080 : 360;
    Window win = XCreateSimpleWindow(d, RootWindow(d, screen), 0, 0, w, h, 0, 0, 0x182338);
    XStoreName(d, win, "Gamescope paced synthetic source");
    XMapWindow(d, win);
    GC gc = XCreateGC(d, win, 0, NULL);
    Pixmap b = XCreatePixmap(d, win, w, h, (unsigned)DefaultDepth(d, screen));
    struct timespec due;
    clock_gettime(CLOCK_MONOTONIC, &due);
    for (unsigned i = 0; i < 240; ++i) {
        XSetForeground(d, gc, 0x182338);
        XFillRectangle(d, b, gc, 0, 0, w, h);
        XSetForeground(d, gc, 0xefbd54);
        XDrawLine(d, b, gc, (int)((i * 3u) % 320u), 14, (int)((i * 3u) % 320u) + 145, 345);
        XSetForeground(d, gc, 0x78dedc);
        XFillRectangle(d, b, gc, (int)((i * 4u) % 600u), 125, 38, 29);
        XCopyArea(d, b, win, gc, 0, 0, w, h, 0, 0);
        XSync(d, False);
        tick(&due, (i % 3 == 2) ? 16666666 : 16666667);
    }
    /* Let the last known source consume its pending display slot. */
    tick(&due, 100000000);
    XFreePixmap(d, b);
    XFreeGC(d, gc);
    XDestroyWindow(d, win);
    XCloseDisplay(d);
    puts("FG_TEST_SOURCE: sent 240 X11 draws; this is not physical present evidence");
    return 0;
}
