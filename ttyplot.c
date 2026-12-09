//
// ttyplot: a realtime plotting utility for terminal with data input from stdin
// Copyright (c) 2018-2025 by Antoni Sawicki
// Copyright (c) 2023-2024 by Edgar Bonet
// Copyright (c) 2023-2024 by Sebastian Pipping
// Apache License 2.0
//

// This is needed on FreeBSD, OpenBSD, and macOS to get the ncurses
// widechar API, and pkg-config fails to define it. NetBSD: a strict
// _XOPEN_SOURCE would hide optreset.
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || \
    defined(__NetBSD__)
#define _XOPEN_SOURCE_EXTENDED
#else
// This is needed for musl libc
#if ! defined(_XOPEN_SOURCE) || (_XOPEN_SOURCE < 500)
#undef _XOPEN_SOURCE  // to address warnings about potential re-definition
#define _XOPEN_SOURCE 500
#endif
#endif

#include <assert.h>
#include <ctype.h>  // isspace
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <float.h>
#include <time.h>
#include <sys/time.h>
#include <locale.h>
#include <ncurses.h>
#include <signal.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>

#ifdef __OpenBSD__
#include <err.h>
#endif

// Experimental, opt-in ASCII-art rendering backend (build with -DAALIB -laa).
#ifdef AALIB
#include <aalib.h>
#define AA_OPT "A"
#else
#define AA_OPT ""
#endif

#define T_RARR '>'
#define T_UARR '^'
// Axes in UTF-8 terminals: box drawing lines and arrows.
#define U_UARR 0x2191  // U+2191 upwards arrow
#define U_RARR 0x2192  // U+2192 rightwards arrow
#ifdef NOACS
#define T_HLINE '-'
#define T_VLINE '|'
#define T_LLCR 'L'
#else
#define T_HLINE ACS_HLINE
#define T_VLINE ACS_VLINE
#define T_LLCR ACS_LLCORNER
#endif

// Window size
#define WIDTH_CLOCK 24  // strlen("Thu Jan  1 00:00:00 1970")
#define WIDTH_MIN 44
#define WIDTH_CLOCK_MIN (WIDTH_MIN + WIDTH_CLOCK)
#define WIDTH_MARGIN 4
#define HEIGHT_MIN 5
#define HEIGHT_MARGIN 4

// Define standard curses color constants for better readability
#define C_BLACK 0
#define C_RED 1
#define C_GREEN 2
#define C_YELLOW 3
#define C_BLUE 4
#define C_MAGENTA 5
#define C_CYAN 6
#define C_WHITE 7

#define PAIR_BR1 8
#define PAIR_BR2 9
#define PAIR_GRAD 10  // -g: GRAD_STEPS pairs, dimmest first
#define GRAD_STEPS 5  // the xterm 256-color cube has 5 non-zero levels a channel

// Define color element indices
enum ColorElement {
    LINE_COLOR = 0,
    AXES_COLOR,
    TEXT_COLOR,
    TITLE_COLOR,
    MAX_ERROR_COLOR,
    MIN_ERROR_COLOR,
    NUM_COLOR_ELEMENTS
};

enum Event {
    // These are made to have no set bits overlap to ease flag set testing
    EVENT_TIMEOUT = 1 << 0,
    EVENT_UNKNOWN = 1 << 1,
    EVENT_SIGNAL_READABLE = 1 << 2,
    EVENT_STDIN_READABLE = 1 << 3,
    EVENT_TTY_READABLE = 1 << 4,
};

static int signal_read_fd, signal_write_fd;
static cchar_t plotchar, max_errchar, min_errchar;
static struct timeval now;
static double td;
static double softmax = 0.0, hardmax = FLT_MAX, softmin = 0.0, hardmin = -FLT_MAX;
static char title[256] = ".: ttyplot :.", unit[64] = {0}, ls[256] = {0};
static double values1[1024] = {0}, values2[1024] = {0};
static int width = 0, height = 0, n = -1, v = 0, c = 0, rate = 0, two = 0,
           plotwidth = WIDTH_MIN - WIDTH_MARGIN, plotheight = 0;
static bool fake_clock = false;
static int braille = 1;  // default mode; -a selects classic ASCII bars
static int braille_fill = 0;
static int block = 0;
static int aa = 0;          // only settable when compiled with -DAALIB (see optstring)
static int gradient = 0;    // -g asked for
static int grad_steps = 0;  // -g in use: 256 colors and braille/block mode
static int light_bg = -1;   // -1 unknown, 0 dark, 1 light (from -C or COLORFGBG)
static char *errstr = NULL;
static bool redraw_needed = false;
// Array of colors for different elements, -1 means no color specified
static int colors[NUM_COLOR_ELEMENTS] = {-1, -1, -1, -1, -1, -1};
static int line2color = -1;
static const char *verstring = "https://github.com/tenox7/ttyplot " VERSION_STR;

static void usage(void) {
    printf(
        "Usage:\n"
        "  ttyplot [-2] [-a|-b|-B] [-f] [-g] [-r] [-c plotchar] [-s scale] [-m max]\n"
        "          [-M min] [-t title] [-u unit]\n"
        "  ttyplot -h\n"
        "  ttyplot -v\n"
        "\n"
        "  -2 read two values and draw two plots, the second one in a second color\n"
        "     (in reverse video with -a)\n"
        "  -b braille line drawing mode (default)\n"
        "  -B block elements drawing mode (quadrants), like -b\n"
        "  -a ASCII mode: classic bars, the second plot in reverse video\n"
        "  -f fill area under the line in braille/block mode (line 1)\n"
        "  -g gradient: color braille/block line 1 by height, full color at the top,\n"
        "     fading to the background below (light with -C light1/2, needs 256 "
        "colors)\n"
#ifdef AALIB
        "  -A (experimental) aalib ASCII-art line mode, two lines in color (-f fills "
        "line 1)\n"
#endif
        "  -r rate of a counter (divide value by measured sample interval)\n"
        "  -c character to use for plot line, eg @ # %% . etc (implies -a)\n"
        "  -e character to use for error line when value exceeds hardmax (default: e, "
        "implies -a)\n"
        "  -E character to use for error symbol displayed when value is less than "
        "hardmin (default: v, implies -a)\n"
        "  -s initial maximum value (can go above if data input has larger value)\n"
        "  -S initial minimum value (can go below if data input has smaller value)\n"
        "  -m maximum value, if exceeded draws error line (see -e), upper-limit of "
        "plot scale is fixed\n"
        "  -M minimum value, if entered less than this, draws error symbol (see -E), "
        "lower-limit of the plot scale is fixed\n"
        "  -t title of the plot\n"
        "  -u unit displayed beside vertical bar\n"
        "  -C color[/line2][,axes,text,title,max_err,min_err]  set colors (0-255):\n"
        "     First value: plot line color\n"
        "     Second value: axes color (optional)\n"
        "     Third value: text color (optional)\n"
        "     Fourth value: title color (optional)\n"
        "     Fifth value: max error indicator color (optional)\n"
        "     Sixth value: min error indicator color (optional)\n"
        "     Example: -C 1,2,3,4,5,6 or -C 1,2 or -C 1 or -C 208\n"
        "     0-7 are the terminal colors, 8-255 need a 256-color terminal\n"
        "     Predefined color schemes:\n"
        "       -C dark1    Red-green lines for dark terminals\n"
        "       -C dark2    Blue-yellow lines for dark terminals\n"
        "       -C light1   Green-blue-red scheme for light terminals\n"
        "       -C light2   Blue-green-yellow scheme for light terminals\n"
        "  -v print the current version and exit\n"
        "  -h print this help message and exit\n"
        "\n"
        "Hotkeys:\n"
        "   q quit\n"
        "   r toggle rate mode\n"
        "  ^L full screen refresh\n");
}

static void version(void) {
    printf("ttyplot %s\n", VERSION_STR);
}

// Set a predefined color scheme
static void set_color_scheme(const char *scheme_name) {
    if (strcmp(scheme_name, "dark1") == 0) {
        // Red-green lines for dark terminals
        light_bg = 0;
        colors[LINE_COLOR] = C_RED;         // Red for plot line
        line2color = C_GREEN;               // Green for second plot line
        colors[AXES_COLOR] = C_CYAN;        // Cyan for axes
        colors[TEXT_COLOR] = C_WHITE;       // White for text
        colors[TITLE_COLOR] = C_YELLOW;     // Yellow for title
        colors[MAX_ERROR_COLOR] = C_RED;    // Red for max error
        colors[MIN_ERROR_COLOR] = C_GREEN;  // Green for min error
    } else if (strcmp(scheme_name, "dark2") == 0) {
        // Blue-yellow lines for dark terminals
        light_bg = 0;
        colors[LINE_COLOR] = C_BLUE;          // Blue for plot line
        line2color = C_YELLOW;                // Yellow for second plot line
        colors[AXES_COLOR] = C_CYAN;          // Cyan for axes
        colors[TEXT_COLOR] = C_WHITE;         // White for text
        colors[TITLE_COLOR] = C_GREEN;        // Green for title
        colors[MAX_ERROR_COLOR] = C_RED;      // Red for max error
        colors[MIN_ERROR_COLOR] = C_MAGENTA;  // Magenta for min error
    } else if (strcmp(scheme_name, "light1") == 0) {
        // Green-blue-red scheme for light terminals
        light_bg = 1;
        colors[LINE_COLOR] = C_GREEN;         // Green for plot line
        colors[AXES_COLOR] = C_BLUE;          // Blue for axes
        colors[TEXT_COLOR] = C_BLACK;         // Black for text
        colors[TITLE_COLOR] = C_RED;          // Red for title
        colors[MAX_ERROR_COLOR] = C_RED;      // Red for max error
        colors[MIN_ERROR_COLOR] = C_MAGENTA;  // Magenta for min error
    } else if (strcmp(scheme_name, "light2") == 0) {
        // Blue-green-yellow scheme for light terminals
        light_bg = 1;
        colors[LINE_COLOR] = C_BLUE;          // Blue for plot line
        colors[AXES_COLOR] = C_GREEN;         // Green for axes
        colors[TEXT_COLOR] = C_BLACK;         // Black for text
        colors[TITLE_COLOR] = C_YELLOW;       // Yellow for title
        colors[MAX_ERROR_COLOR] = C_RED;      // Red for max error
        colors[MIN_ERROR_COLOR] = C_MAGENTA;  // Magenta for min error
    }
}

// Replace *v1 and *v2 (if non-NULL) by their time derivatives.
//  - v1, v2: addresses of input data and storage for results
//  - now: current time
// Return time since previous call.
static double derivative(double *v1, double *v2, const struct timeval *now) {
    static double previous_v1, previous_v2, previous_t = DBL_MAX;
    const double t = now->tv_sec + 1e-6 * now->tv_usec;
    const double dt = t - previous_t;
    previous_t = t;
    if (v1) {
        const double dv1 = *v1 - previous_v1;
        previous_v1 = *v1;
        if (dt <= 0)
            *v1 = 0;
        else
            *v1 = dv1 / dt;
    }
    if (v2) {
        const double dv2 = *v2 - previous_v2;
        previous_v2 = *v2;
        if (dt <= 0)
            *v2 = 0;
        else
            *v2 = dv2 / dt;
    }
    return dt;
}

static void getminmax(int pw, double *values, double *min, double *max, double *avg,
                      int v) {
    double tot = 0;
    int i = 0;

    *min = FLT_MAX;
    *max = -FLT_MAX;

    for (i = 0; i < pw && i < v; i++) {
        if (values[i] > *max)
            *max = values[i];

        if (values[i] < *min)
            *min = values[i];

        tot = tot + values[i];
    }

    *avg = tot / i;
}

// A cchar_t of one wide character in color pair pair.
static void cc_pair(cchar_t *c, wchar_t ch, short pair) {
    wchar_t w[2] = {ch, L'\0'};
    setcchar(c, w, A_NORMAL, pair, NULL);
}

static void draw_axes(int h, int ph, int pw, double max, double min, char *unit) {
    // Apply axes color if specified
    if (colors[AXES_COLOR] != -1)
        attron(COLOR_PAIR(AXES_COLOR + 1));

    // Draw axes: with Unicode in UTF-8 terminals, else ACS (or ASCII) lines.
#ifndef NOACS
    if (MB_CUR_MAX > 1 && ! aa) {
        short pair = (colors[AXES_COLOR] != -1) ? AXES_COLOR + 1 : 0;
        cchar_t hl, vl, ll, ra, ua;
        cc_pair(&hl, 0x2500, pair);  // ─
        cc_pair(&vl, 0x2502, pair);  // │
        cc_pair(&ll, 0x2514, pair);  // └
        cc_pair(&ra, U_RARR, pair);
        cc_pair(&ua, U_UARR, pair);
        mvhline_set(h - 3, 2, &hl, pw);
        mvvline_set(2, 2, &vl, ph);
        mvadd_wch(h - 3, 2 + pw, &ra);
        mvadd_wch(1, 2, &ua);
        mvadd_wch(h - 3, 2, &ll);
    } else
#endif
    {
        mvhline(h - 3, 2, T_HLINE, pw);
        mvvline(2, 2, T_VLINE, ph);
        mvaddch(h - 3, 2 + pw, T_RARR);
        mvaddch(1, 2, T_UARR);
        mvaddch(h - 3, 2, T_LLCR);
    }

    if (colors[AXES_COLOR] != -1)
        attroff(COLOR_PAIR(AXES_COLOR + 1));

    // Apply text color for scale labels if specified
    if (colors[TEXT_COLOR] != -1)
        attron(COLOR_PAIR(TEXT_COLOR + 1));

    // Print scale labels
    if (max - min >= 0.1) {
        mvprintw(1, 4, "%.1f %s", max, unit);

        double label_val;

        label_val = min / 4 + max * 3 / 4;
        if (fabs(label_val) < 0.01)
            label_val = 0.0;  // Prevent -0.0
        mvprintw((ph / 4) + 1, 4, "%.1f %s", label_val, unit);

        label_val = min / 2 + max / 2;
        if (fabs(label_val) < 0.01)
            label_val = 0.0;  // Prevent -0.0
        mvprintw((ph / 2) + 1, 4, "%.1f %s", label_val, unit);

        label_val = min * 3 / 4 + max / 4;
        if (fabs(label_val) < 0.01)
            label_val = 0.0;  // Prevent -0.0
        mvprintw((ph * 3 / 4) + 1, 4, "%.1f %s", label_val, unit);
    }

    if (colors[TEXT_COLOR] != -1)
        attroff(COLOR_PAIR(TEXT_COLOR + 1));
}

// cchar_t is opaque in X/Open curses (NetBSD has no .attr or .chars), so build
// and change it only through setcchar() and getcchar().
static void cc_init(cchar_t *c, wchar_t ch) {
    cc_pair(c, ch, 0);
}

// A copy of src with extra attributes and a color pair.
static cchar_t cc_with(const cchar_t *src, attr_t add, short pair) {
    wchar_t w[CCHARW_MAX + 1] = {0};
    attr_t attr;
    short old_pair;
    cchar_t out;
    getcchar(src, w, &attr, &old_pair, NULL);
    setcchar(&out, w, attr | add, pair, NULL);
    return out;
}

// The color pair for a plot glyph: error glyphs get their own colors.
static short glyph_pair(const cchar_t *c, const cchar_t *hce, const cchar_t *lce) {
    if (c == hce && colors[MAX_ERROR_COLOR] != -1)
        return MAX_ERROR_COLOR + 1;
    if (c == lce && colors[MIN_ERROR_COLOR] != -1)
        return MIN_ERROR_COLOR + 1;
    if (colors[LINE_COLOR] != -1)
        return LINE_COLOR + 1;
    return 0;
}

static void draw_line(int x, int ph, int l1, int l2, const cchar_t *g1,
                      const cchar_t *g2, const cchar_t *hce, const cchar_t *lce,
                      int zero_pos, double v1, double v2, int has_v2) {
    cchar_t blank;
    cc_init(&blank, L' ');
    // line 1 as is, line 2 in reverse video, space (line 2 above line 1) in reverse
    cchar_t l1c = cc_with(g1, A_NORMAL, glyph_pair(g1, hce, lce));
    cchar_t c2r = cc_with(g2, A_REVERSE, glyph_pair(g2, hce, lce));
    cchar_t space = cc_with(&blank, A_REVERSE, glyph_pair(&blank, hce, lce));
    const cchar_t *c1 = &l1c, *c2 = g2;

    // Handle drawing based on whether values are positive or negative
    if (zero_pos > 0) {  // We have negative values
        int y1_start, y1_end;
        int y2_start, y2_end;
        int zero_line = ph + 1 - zero_pos;

        // Calculate ranges for value 1
        if (v1 > 0) {
            y1_start = ph + 1 - l1;
            y1_end = zero_line;
        } else if (v1 < 0) {
            y1_start = zero_line;
            y1_end = ph + 1 - l1;
        } else {
            y1_start = zero_line;
            y1_end = zero_line;
        }

        // Calculate ranges for value 2
        if (has_v2) {
            if (v2 > 0) {
                y2_start = ph + 1 - l2;
                y2_end = zero_line;
            } else if (v2 < 0) {
                y2_start = zero_line;
                y2_end = ph + 1 - l2;
            } else {
                y2_start = zero_line;
                y2_end = zero_line;
            }
        } else {
            y2_start = y2_end = -1;
        }

        if (has_v2 && y2_start != -1) {
            int overlap_start = (y1_start > y2_start) ? y1_start : y2_start;
            int overlap_end = (y1_end < y2_end) ? y1_end : y2_end;

            if (y1_start < y2_start) {
                mvvline_set(y1_start, x, c1, y2_start - y1_start);
            } else if (y2_start < y1_start) {
                mvvline_set(y2_start, x, (c2 == hce || c2 == lce) ? &c2r : &space,
                            y1_start - y2_start);
            }

            if (overlap_start <= overlap_end) {
                mvvline_set(overlap_start, x, &c2r, overlap_end - overlap_start + 1);
            }

            if (y1_end > y2_end) {
                mvvline_set(y2_end + 1, x, c1, y1_end - y2_end);
            } else if (y2_end > y1_end) {
                mvvline_set(y1_end + 1, x, (c2 == hce || c2 == lce) ? &c2r : &space,
                            y2_end - y1_end);
            }
        } else {
            if (y1_start < y1_end) {
                mvvline_set(y1_start, x, c1, y1_end - y1_start + 1);
            } else if (y1_start > y1_end) {
                mvvline_set(y1_end, x, c1, y1_start - y1_end + 1);
            } else {
                mvvline_set(y1_start, x, c1, 1);
            }
        }
    } else {
        // Original behavior for all positive values
        if (l1 > l2) {
            mvvline_set(ph + 1 - l1, x, c1, l1 - l2);
            mvvline_set(ph + 1 - l2, x, &c2r, l2);
        } else if (l1 < l2) {
            mvvline_set(ph + 1 - l2, x, (c2 == hce || c2 == lce) ? &c2r : &space,
                        l2 - l1);
            mvvline_set(ph + 1 - l1, x, &c2r, l1);
        } else {
            mvvline_set(ph + 1 - l2, x, &c2r, l2);
        }
    }
}

static void plot_values(int ph, int pw, double *v1, double *v2, double max, double min,
                        int n, const cchar_t *pc, const cchar_t *hce,
                        const cchar_t *lce, double hardmax, double hardmin) {
    const int first_col = 3;
    int i = (n + 1) % pw;
    int x;
    int l1, l2;
    int zero_pos = 0;

    // Calculate zero position if we have negative values
    if (min < 0 && max > 0) {
        zero_pos = lrint((0 - min) / (max - min) * ph);
    } else if (max <= 0) {
        zero_pos = ph;  // All values are negative, zero is at top
    }

    if (colors[LINE_COLOR] != -1)
        attron(COLOR_PAIR(LINE_COLOR + 1));

    for (x = first_col; x < first_col + pw; x++, i = (i + 1) % pw) {
        /* suppress drawing uninitialized entries */
        if (! v1 || isnan(v1[i]))
            continue;

        if (v1[i] > hardmax)
            l1 = ph;
        else if (v1[i] < hardmin)
            l1 = 1;
        else
            l1 = lrint((v1[i] - min) / (max - min) * ph);

        if (! v2 || isnan(v2[i]))
            l2 = 0;
        else if (v2[i] > hardmax)
            l2 = ph;
        else if (v2[i] < hardmin)
            l2 = 1;
        else
            l2 = lrint((v2[i] - min) / (max - min) * ph);

        draw_line(x, ph, l1, l2,
                  (v1[i] > hardmax)   ? hce
                  : (v1[i] < hardmin) ? lce
                                      : pc,
                  (v2 && v2[i] > hardmax)   ? hce
                  : (v2 && v2[i] < hardmin) ? lce
                                            : pc,
                  hce, lce, zero_pos, v1[i], (v2 && ! isnan(v2[i])) ? v2[i] : 0,
                  (v2 && ! isnan(v2[i])));
    }

    if (colors[LINE_COLOR] != -1)
        attroff(COLOR_PAIR(LINE_COLOR + 1));
}

// braille (2x4) bits indexed [(y%4)*2 + (x&1)]; quadrant (2x2) bits indexed [(y%2)*2 +
// (x&1)]
static const unsigned char braille_bits[8] = {0x01, 0x08, 0x02, 0x10,
                                              0x04, 0x20, 0x40, 0x80};
static const unsigned char quad_bits[4] = {1, 2, 4, 8};
static const wchar_t quad_glyphs[16] = {L' ',   0x2598, 0x259D, 0x2580, 0x2596, 0x258C,
                                        0x259E, 0x259B, 0x2597, 0x259A, 0x2590, 0x259C,
                                        0x2584, 0x2599, 0x259F, 0x2588};

// Render v1/v2 onto a sub-cell pixel grid (sub vertical pixels per cell, 2 horizontal).
// glyphs==NULL selects braille (U+2800+bits); otherwise a 16-entry quadrant table.
static void plot_dots(int ph, int pw, double *v1, double *v2, double max, double min,
                      int n, int sub, const unsigned char *bits,
                      const wchar_t *glyphs) {
    const int first_col = 3;
    const int dh = ph * sub, dw = pw * 2;

    if (ph <= 0 || pw <= 0)
        return;

    double range = max - min;
    if (range <= 0)
        range = 1;

    unsigned char *canvas = calloc((size_t)ph * pw, 1);
    unsigned char *owner = calloc((size_t)ph * pw, 1);
    if (! canvas || ! owner) {
        free(canvas);
        free(owner);
        return;
    }

    for (int pass = 0; pass < 2; pass++) {
        double *vals = (pass == 0) ? v1 : v2;
        unsigned char who = (pass == 0) ? 1 : 2;
        int do_fill = (pass == 0) ? braille_fill : 0;
        if (! vals)
            continue;

        int prev_y = 0;
        bool prev_valid = false;
        for (int x = 0; x < dw; x++) {
            int a = x / 2;
            double va = vals[(n + 1 + a) % pw];
            if (isnan(va)) {
                prev_valid = false;
                continue;
            }
            double v = va;
            if ((x & 1) && a + 1 < pw) {
                double vb = vals[(n + 1 + a + 1) % pw];
                if (! isnan(vb))
                    v = (va + vb) / 2;
            }
            double frac = (v - min) / range;
            if (frac < 0)
                frac = 0;
            if (frac > 1)
                frac = 1;
            int y = (dh - 1) - (int)lrint(frac * (dh - 1));

            int lo = y, hi = y;
            if (do_fill) {
                hi = dh - 1;
            } else if (prev_valid) {
                lo = (prev_y < y) ? prev_y : y;
                hi = (prev_y < y) ? y : prev_y;
            }
            for (int yy = lo; yy <= hi; yy++) {
                int idx = (yy / sub) * pw + a;
                canvas[idx] |= bits[(yy % sub) * 2 + (x & 1)];
                owner[idx] = who;
            }
            prev_y = y;
            prev_valid = true;
        }
    }

    for (int r = 0; r < ph; r++) {
        for (int c = 0; c < pw; c++) {
            unsigned char b = canvas[r * pw + c];
            if (! b)
                continue;
            wchar_t ws[2] = {glyphs ? glyphs[b] : (wchar_t)(0x2800 + b), 0};
            cchar_t cc;
            short pair = PAIR_BR1;
            if (owner[r * pw + c] == 2)
                pair = PAIR_BR2;
            else if (grad_steps)  // -g: top row full color, bottom row dimmest
                pair = PAIR_GRAD + (ph - 1 - r) * grad_steps / ph;
            setcchar(&cc, ws, A_NORMAL, pair, NULL);
            mvadd_wch(1 + r, first_col + c, &cc);
        }
    }

    free(canvas);
    free(owner);
}

#ifdef AALIB
// aa is the "dumb terminal" tier: smooth lines in plain 7-bit ASCII. In a C/POSIX
// locale aalib natively emits its 7-bit glyph ramp, which we pass through untouched.
// In a UTF-8 locale it insists on 8-bit CP437 glyphs instead (a load-time decision we
// can't override in-process), so we fold those high bytes down to a 7-bit ASCII
// approximation by shape. For the authentic smooth ramp, run with LC_ALL=C.
static char aa_ascii(unsigned char b) {
    if (b >= 0x20 && b < 0x7f)  // includes aalib's own 7-bit ramp
        return (char)b;
    switch (b) {
        case 0xDB:  // full block
        case 0xB2:
            return '#';  // dark shade
        case 0xB1:
            return '+';  // medium shade
        case 0xB0:
            return ':';  // light shade
        case 0xDF:
            return '"';  // upper half
        case 0xDC:
            return '.';  // lower half
        case 0xDD:
            return '[';  // left half
        case 0xDE:
            return ']';  // right half
        case 0xCC:       // diagonal quadrants
        case 0xA5:
            return 'x';
    }
    return b ? '*' : ' ';
}

// Experimental: render up to two series as aalib 7-bit ASCII-art, one pass each so the
// two lines can be colored independently (like braille/block mode: line 1 PAIR_BR1,
// line 2 PAIR_BR2). Without -f each series is a connected line; with -f, line 1's area
// is filled. The aalib context is recreated every paint so it tracks resizes for free.
static void plot_aa(int ph, int pw, double *v1, double *v2, double max, double min,
                    int n) {
    const int first_col = 3;
    if (ph <= 0 || pw <= 0)
        return;

    double range = max - min;
    if (range <= 0)
        range = 1;

    struct aa_hardware_params hp = aa_defparams;
    hp.width = pw;
    hp.height = ph;
    aa_context *c = aa_init(&mem_d, &hp, NULL);
    if (! c)
        return;

    const int iw = aa_imgwidth(c), ih = aa_imgheight(c);

    for (int pass = 0; pass < 2; pass++) {
        double *vals = (pass == 0) ? v1 : v2;
        int do_fill = (pass == 0) ? braille_fill : 0;  // -f fills line 1 only
        short pair = (pass == 0) ? PAIR_BR1 : PAIR_BR2;
        if (! vals)
            continue;

        memset(aa_image(c), 0, (size_t)iw * ih);

        int prev_y = 0;
        bool prev_valid = false;
        for (int x = 0; x < iw; x++) {
            int a = x * pw / iw;  // image column -> data column
            double va = vals[(n + 1 + a) % pw];
            if (isnan(va)) {
                prev_valid = false;
                continue;
            }
            double frac = (va - min) / range;
            if (frac < 0)
                frac = 0;
            if (frac > 1)
                frac = 1;
            int y = (ih - 1) - (int)lrint(frac * (ih - 1));

            int lo = y, hi = y;
            if (do_fill) {
                hi = ih - 1;
            } else if (prev_valid) {
                lo = (prev_y < y) ? prev_y : y;
                hi = (prev_y < y) ? y : prev_y;
            }
            for (int yy = lo; yy <= hi; yy++)
                aa_putpixel(c, x, yy, 255);
            prev_y = y;
            prev_valid = true;
        }

        aa_render(c, &aa_defrenderparams, 0, 0, pw, ph);
        unsigned char *text = aa_text(c);
        for (int r = 0; r < ph; r++)
            for (int col = 0; col < pw; col++) {
                unsigned char b = text[r * pw + col];
                if (b == 0 || b == ' ')
                    continue;
                mvaddch(1 + r, first_col + col, (chtype)aa_ascii(b) | COLOR_PAIR(pair));
            }
    }

    aa_close(c);
}
#endif

static void show_all_centered(const char *message) {
    const size_t message_len = strlen(message);
    const int x = ((int)message_len > width) ? 0 : (width / 2 - (int)message_len / 2);
    const int y = height / 2;

    // Apply title color to error messages if specified
    if (colors[TITLE_COLOR] != -1)
        attron(COLOR_PAIR(TITLE_COLOR + 1));

    mvaddnstr(y, x, message, width);

    if (colors[TITLE_COLOR] != -1)
        attroff(COLOR_PAIR(TITLE_COLOR + 1));
}

static int window_big_enough_to_draw(void) {
    return (width >= WIDTH_MIN) && (height >= HEIGHT_MIN);
}

static void show_window_size_error(void) {
    show_all_centered("Window too small...");
}

static void paint_plot(void) {
    double min, max;
    double min1 = FLT_MAX, max1 = -FLT_MAX, avg1 = 0;
    double min2 = FLT_MAX, max2 = -FLT_MAX, avg2 = 0;
    struct tm *lt;
    erase();
    getmaxyx(stdscr, height, width);

    plotheight = height - HEIGHT_MARGIN;
    plotwidth = width - WIDTH_MARGIN;
    if (plotwidth >= (int)((sizeof(values1) / sizeof(double)) - 1))
        exit(0);

    getminmax(plotwidth, values1, &min1, &max1, &avg1, v);
    getminmax(plotwidth, values2, &min2, &max2, &avg2, v);

    max = max1 > max2 ? max1 : max2;
    if (max < softmax)
        max = softmax;
    if (hardmax != FLT_MAX)
        max = hardmax;

    min = min1 < min2 ? min1 : min2;
    if (min > softmin)
        min = softmin;
    if (hardmin != -FLT_MAX)
        min = hardmin;

    // Apply text color if specified
    if (colors[TEXT_COLOR] != -1)
        attron(COLOR_PAIR(TEXT_COLOR + 1));

    mvaddstr(height - 1, width - strlen(verstring) - 1, verstring);

    if (width >= WIDTH_CLOCK_MIN) {
        const char *clock_display;
        if (fake_clock) {
            clock_display = "Thu Jan  1 00:00:00 1970";
        } else {
            lt = localtime(&now.tv_sec);
            asctime_r(lt, ls);
            ls[strlen(ls) - 1] = '\0';  // drop trailing newline, see asctime_r(3)
            clock_display = ls;
        }
        mvaddstr(height - 2, width - strlen(clock_display) - 1, clock_display);
    }

    if (colors[TEXT_COLOR] != -1)
        attroff(COLOR_PAIR(TEXT_COLOR + 1));

    // Apply text color for stats
    if (colors[TEXT_COLOR] != -1)
        attron(COLOR_PAIR(TEXT_COLOR + 1));

    if (braille || block) {
        wchar_t iw[2] = {braille ? 0x28FF : 0x2588, 0};
        cchar_t ind;
        setcchar(&ind, iw, A_NORMAL, PAIR_BR1, NULL);
        mvadd_wch(height - 2, 5, &ind);
    } else if (aa) {
        mvaddch(height - 2, 5, '#' | COLOR_PAIR(PAIR_BR1));
    } else {
        mvvline_set(height - 2, 5, &plotchar, 1);
    }
    if (v > 0) {
        mvprintw(height - 2, 7, "last=%.1f min=%.1f max=%.1f avg=%.1f %s ", values1[n],
                 min1, max1, avg1, unit);
        if (rate)
            printw(" interval=%.3gs", td);
    }
    if (two) {
        if (braille || block) {
            wchar_t iw[2] = {braille ? 0x28FF : 0x2588, 0};
            cchar_t ind;
            setcchar(&ind, iw, A_NORMAL, PAIR_BR2, NULL);
            mvadd_wch(height - 1, 5, &ind);
        } else if (aa) {
            mvaddch(height - 1, 5, '#' | COLOR_PAIR(PAIR_BR2));
        } else {
            mvaddch(height - 1, 5, ' ' | A_REVERSE);
        }
        if (v > 0) {
            mvprintw(height - 1, 7, "last=%.1f min=%.1f max=%.1f avg=%.1f %s   ",
                     values2[n], min2, max2, avg2, unit);
        }
    }

    if (colors[TEXT_COLOR] != -1)
        attroff(COLOR_PAIR(TEXT_COLOR + 1));

    if (braille)
        plot_dots(plotheight, plotwidth, values1, two ? values2 : NULL, max, min, n, 4,
                  braille_bits, NULL);
    else if (block)
        plot_dots(plotheight, plotwidth, values1, two ? values2 : NULL, max, min, n, 2,
                  quad_bits, quad_glyphs);
#ifdef AALIB
    else if (aa)
        plot_aa(plotheight, plotwidth, values1, two ? values2 : NULL, max, min, n);
#endif
    else
        plot_values(plotheight, plotwidth, values1, two ? values2 : NULL, max, min, n,
                    &plotchar, &max_errchar, &min_errchar, hardmax, hardmin);

    draw_axes(height, plotheight, plotwidth, max, min, unit);

    // Apply title color if specified
    if (colors[TITLE_COLOR] != -1)
        attron(COLOR_PAIR(TITLE_COLOR + 1));

    mvaddstr(0, (width / 2) - (strlen(title) / 2), title);

    if (colors[TITLE_COLOR] != -1)
        attroff(COLOR_PAIR(TITLE_COLOR + 1));

    move(0, 0);
}

// Send signals through a pipe, in order to catch them without race conditions.
// pselect() could be an alternative, but it is unreliable on Linux.
// (Related: https://stackoverflow.com/q/62315082)
static void signal_handler(int signum) {
    const unsigned char signal_number =
        (unsigned char)signum;  // signum is either 2 (SIGINT) or 28 (SIGWINCH)
    ssize_t write_res;
    int saved_errno = errno;
    do {
        write_res = write(signal_write_fd, &signal_number, 1);
    } while ((write_res == -1) && (errno == EINTR));
    errno = saved_errno;
}

static void redraw_screen(const char *errstr) {
    if (window_big_enough_to_draw()) {
        paint_plot();

        if (errstr != NULL) {
            show_all_centered(errstr);
        } else if (v < 1) {
            show_all_centered("waiting for data from stdin");
        }
    } else {
        show_window_size_error();
    }

    refresh();
}

// Return a pointer to the last occurrence within [s, s+n) of one of the bytes in the
// string accept.
static char *find_last(char *s, size_t n, const char *accept) {
    for (int pos = n - 1; pos >= 0; pos--) {
        if (strchr(accept, s[pos]))
            return s + pos;
    }
    return NULL;  // not found
}

// Handle a single value from the input stream.
// Return whether we got a full data record.
static bool handle_value(double value) {
    static double saved_value;
    static int saved_value_valid = 0;

    // First value of a 2-value record: save it for later.
    if (two && ! saved_value_valid) {
        saved_value = value;
        saved_value_valid = 1;
        return false;
    }

    // Otherwise we have a full record.
    n = (n + 1) % plotwidth;
    if (two) {
        values1[n] = saved_value;
        values2[n] = value;
        saved_value_valid = 0;
    } else {
        values1[n] = value;
    }
    if (rate)
        td = derivative(&values1[n], two ? &values2[n] : NULL, &now);
    return true;
}

// Handle a chunk of input data: extract the numbers, store them, redraw if needed.
// Return the number of bytes consumed.
static size_t handle_input_data(char *buffer, size_t length) {
    static const char delimiters[] = " \t\r\n";  // white space

    // Find the last delimiter.
    char *end = find_last(buffer, length, delimiters);
    if (! end)
        return 0;
    *end = '\0';

    // Tokenize and parse.
    int records = 0;  // number or records found
    char *str = buffer;
    char *token;
    while ((token = strtok(str, delimiters)) != NULL) {
        str = NULL;  // tell strtok() to stay on the same string next time

        char *number_end;
        double value = strtod(token, &number_end);
        if (*number_end != '\0')  // garbage found
            continue;
        if (! isfinite(value))
            continue;
        if (handle_value(value))
            records++;
    }
    v += records;
    if (records > 0)
        redraw_needed = true;
    return end - buffer + 1;
}

// Handle an "input ready" event, where only a single read() is guaranteed to not block.
// Return whether the input stream got closed.
static bool handle_input_event(void) {
    static char buffer[4096];
    static size_t buffer_pos = 0;

    // Buffer incoming data.
    ssize_t bytes_read =
        read(STDIN_FILENO, buffer + buffer_pos, sizeof(buffer) - 1 - buffer_pos);
    if (bytes_read < 0) {                       // read error
        if (errno == EINTR || errno == EAGAIN)  // we should try again later
            return false;
        errstr = strerror(errno);  // other errors are considered fatal
        redraw_needed = true;      // redraw to display the error message
        return true;
    }
    if (bytes_read == 0) {
        errstr = "input stream closed";
        buffer[buffer_pos++] = '\n';  // attempt to extract one last value
        handle_input_data(buffer, buffer_pos);
        redraw_needed = true;  // redraw to display the error message
        return true;
    }

    // The data we read could contain null bytes, so we replace those
    // by one of the supported delimiters to not lose all input coming after.
    for (size_t i = buffer_pos; i < buffer_pos + bytes_read; i++) {
        if (buffer[i] == '\0') {
            buffer[i] = ' ';
        }
    }

    buffer_pos += bytes_read;

    // Handle this new data.
    size_t bytes_consumed = handle_input_data(buffer, buffer_pos);

    // If we have excessive garbage, discard a bunch. This is to ensure that we can
    // always ask read for >= 1K bytes, and keep good performance, especially with high
    // input pressure.
    if (buffer_pos - bytes_consumed > sizeof(buffer) / 2)
        bytes_consumed += sizeof(buffer) / 4;

    if (bytes_consumed > 0 && bytes_consumed < buffer_pos)
        memmove(buffer, buffer + bytes_consumed, buffer_pos - bytes_consumed);
    buffer_pos -= bytes_consumed;
    return false;
}

// Refresh the clock on the next full second (plus a few milliseconds).
//
// We will sleep for a duration of up to a full second here knowing that:
// - we are technically putting two redraws apart by more than one second
// - that extra is only a few milliseconds (<25 in practice, often <1)
// - a few milliseconds is on the edge of what the human eye can notice
// - we can save CPU time (and potentially battery life) through giving
//   up on these milliseconds more in clock refresh delay accuracy.
//
// We had a constant timeout of 500 milliseconds before (which translates
// to twice the frequency of the maximum desired delay: redrawing at least
// once per second, the Nyquist frequency at work) but it ran the loop twice
// as much (including calling `select` twice as often) as the new approach.
// So we decided for lower CPU usage and a timeout of up to a full second.
//
static struct timeval calculate_clock_refresh_timeout_from(suseconds_t now_tv_usec) {
    const int microseconds_per_second = 1e6;
    const int microseconds_remaining = microseconds_per_second - now_tv_usec;
    return (struct timeval){
        .tv_sec = microseconds_remaining / microseconds_per_second,
        .tv_usec = microseconds_remaining % microseconds_per_second};
}

// Block until (a) we receive a signal or (b) stdin can be read without blocking
// or (c) timeout expires, in order to reduce use of CPU and power while idle
//
// Returns one of:
//   A) EVENT_TIMEOUT
//   B) EVENT_UNKNOWN
//   C) One or more of EVENT_*_READABLE or'ed together
//
static int wait_for_events(int signal_read_fd, int tty, bool stdin_is_open,
                           struct timeval *timeout) {
    fd_set read_fds;
    FD_ZERO(&read_fds);
    FD_SET(signal_read_fd, &read_fds);
    int select_nfds = signal_read_fd + 1;
    if (stdin_is_open) {
        FD_SET(STDIN_FILENO, &read_fds);
        if (STDIN_FILENO >= select_nfds)
            select_nfds = STDIN_FILENO + 1;
    }
    if (tty != -1) {
        FD_SET(tty, &read_fds);
        if (tty >= select_nfds)
            select_nfds = tty + 1;
    }

    const int select_ret = select(select_nfds, &read_fds, NULL, NULL, timeout);

    if (select_ret == 0) {
        return EVENT_TIMEOUT;
    }

    if (select_ret > 0) {
        int ret = 0;

        if (FD_ISSET(signal_read_fd, &read_fds)) {
            ret |= EVENT_SIGNAL_READABLE;
        }

        if ((tty != -1) && FD_ISSET(tty, &read_fds)) {
            ret |= EVENT_TTY_READABLE;
        }

        if (FD_ISSET(STDIN_FILENO, &read_fds)) {
            ret |= EVENT_STDIN_READABLE;
        }

        assert(ret != 0);

        return ret;
    }

    return EVENT_UNKNOWN;
}

// A color as levels 0-5 of the xterm 256-color cube (16 + 36r + 6g + b).
// ANSI colors 0-15 have bit 0 red, bit 1 green, bit 2 blue; 232-255 are grays.
static void color_to_cube(int c, int ch[3]) {
    if (c < 16) {
        for (int i = 0; i < 3; i++)
            ch[i] = ((c & 7) >> i & 1) ? 5 : 0;
    } else if (c < 232) {
        ch[0] = (c - 16) / 36;
        ch[1] = (c - 16) / 6 % 6;
        ch[2] = (c - 16) % 6;
    } else {
        int v = 8 + 10 * (c - 232);  // nearest of the levels 0 95 135 175 215 255
        int l = (v < 48) ? 0 : (v < 115) ? 1 : (v - 115) / 40 + 2;
        ch[0] = ch[1] = ch[2] = (l > 5) ? 5 : l;
    }
}

// Colors 8-255 on a terminal with fewer colors: use the nearest of the 8 ANSI colors.
static int fit_color(int c) {
    int ch[3];
    if (c < COLORS)
        return c;
    color_to_cube(c, ch);
    return (ch[0] >= 3) | (ch[1] >= 3) << 1 | (ch[2] >= 3) << 2;
}

// -g: GRAD_STEPS color pairs from the background toward the line color: in the
// 256-color cube, or in the gray ramp 232-255 for grays.
static void init_gradient(int color) {
    int to[3];
    if (light_bg == -1) {
        // Some terminals say "fg;bg" in COLORFGBG, bg 7 or 15 means light.
        const char *fgbg = getenv("COLORFGBG");
        const char *last = fgbg ? strrchr(fgbg, ';') : NULL;
        int bg = last ? atoi(last + 1) : -1;
        light_bg = (bg == 7 || bg == 15);
    }
    const int from = light_bg ? 5 : 0;
    color_to_cube(color, to);
    int far = 0;  // the channel that changes most
    for (int i = 1; i < 3; i++)
        if (abs(to[i] - from) > abs(to[far] - from))
            far = i;

    for (int k = 1; k <= GRAD_STEPS; k++) {
        int c, ch[3];
        if (color >= 232) {
            const int bg = light_bg ? 255 : 232;
            c = bg + (color - bg) * k / GRAD_STEPS;
        } else {
            for (int i = 0; i < 3; i++) {
                int d = to[i] - from;
                int m = (2 * abs(d) * k + GRAD_STEPS) / (2 * GRAD_STEPS);  // rounded
                ch[i] = from + (d < 0 ? -m : m);
            }
            // never the background itself, it would be invisible
            if (ch[0] == from && ch[1] == from && ch[2] == from && to[far] != from)
                ch[far] += (to[far] > from) ? 1 : -1;
            c = 16 + 36 * ch[0] + 6 * ch[1] + ch[2];
            if (k == GRAD_STEPS && color >= 16)
                c = color;
        }
        init_pair(PAIR_GRAD + k - 1, c, -1);
    }
    grad_steps = GRAD_STEPS;
}

// The first character of optarg, as a wide character.
static wchar_t optarg_wchar(void) {
    wchar_t w = L'\0';
    mbtowc(&w, optarg, MB_CUR_MAX);
    return w;
}

int main(int argc, char *argv[]) {
    int i;
    bool stdin_is_open = true;
    int cached_opterr;
    const char *optstring = "2abBfg" AA_OPT "rc:e:E:s:S:m:M:t:u:vhC:";
    int show_ver;
    int show_usage;
    bool mode_set = false;   // -a, -b, -B or -A given
    bool chars_set = false;  // -c, -e or -E given: these only apply to ASCII mode

    // Initialize values to NAN, rather than 0, so that we know when not to
    // draw them
    for (i = 0; i < (int)(sizeof(values1) / sizeof(*values1)); i++) {
        values1[i] = NAN;
        values2[i] = NAN;
    }

    // To make UI testing more robust, we display a clock that is frozen at
    // "Thu Jan  1 00:00:00 1970" when variable FAKETIME is set
    fake_clock = (getenv("FAKETIME") != NULL);

    setlocale(LC_ALL, "");
    if (MB_CUR_MAX > 1)              // if non-ASCII characters are supported:
        cc_init(&plotchar, 0x2502);  // U+2502 box drawings light vertical
    else
        cc_init(&plotchar, L'|');  // U+007C vertical line
    cc_init(&max_errchar, L'e');
    cc_init(&min_errchar, L'v');

    cached_opterr = opterr;
    opterr = 0;

    show_ver = 0;
    show_usage = 0;

    // Run a 1st iteration over the arguments to check for usage,
    // version or error.
    while ((c = getopt(argc, argv, optstring)) != -1) {
        switch (c) {
            case 'v':
                show_ver = 1;
                break;
            case 'h':
                show_usage = 1;
                break;
            case '?':
                // Upon error exit immediately.
                usage();
                exit(1);
        }
    }

    if (show_usage) {
        usage();
        exit(0);
    }
    if (show_ver) {
        version();
        exit(0);
    }

    // Run a 2nd iteration over the arguments to actually process the options.
    // According to getopt's documentation this is done by setting optind to 1
    // (or 0 in some special cases). On BSDs and Macs optreset must be set to 1
    // in addition.
    optind = 1;
#if defined(__OpenBSD__) || defined(__FreeBSD__) || defined(__NetBSD__) || \
    defined(__DragonFly__) || defined(__APPLE__)
    optreset = 1;
#endif

    while ((c = getopt(argc, argv, optstring)) != -1) {
        switch (c) {
            case 'r':
                rate = 1;
                break;
            case '2':
                two = 1;
                break;
            // the last of -a, -b, -B and -A wins
            case 'a':
                braille = block = aa = 0;
                mode_set = true;
                break;
            case 'b':
                braille = 1;
                block = aa = 0;
                mode_set = true;
                break;
            case 'B':
                block = 1;
                braille = aa = 0;
                mode_set = true;
                break;
#ifdef AALIB
            case 'A':
                aa = 1;
                braille = block = 0;
                mode_set = true;
                break;
#endif
            case 'g':
                gradient = 1;
                break;
            case 'f':
                braille_fill = 1;
                break;
            case 'c':
                cc_init(&plotchar, optarg_wchar());
                chars_set = true;
                break;
            case 'e':
                cc_init(&max_errchar, optarg_wchar());
                chars_set = true;
                break;
            case 'E':
                cc_init(&min_errchar, optarg_wchar());
                chars_set = true;
                break;
            case 'C': {
                // Check if it's a predefined color scheme
                if (strcmp(optarg, "dark1") == 0 || strcmp(optarg, "dark2") == 0 ||
                    strcmp(optarg, "light1") == 0 || strcmp(optarg, "light2") == 0) {
                    set_color_scheme(optarg);
                } else {
                    // Process comma-separated color values
                    char *color_str = strdup(optarg);
                    char *token = strtok(color_str, ",");
                    int color_idx = 0;

                    while (token != NULL && color_idx < NUM_COLOR_ELEMENTS) {
                        if (color_idx == 0) {
                            char *slash = strchr(token, '/');
                            if (slash) {
                                *slash = '\0';
                                line2color = atoi(slash + 1);
                            }
                        }
                        if (*token)
                            colors[color_idx] = atoi(token);
                        color_idx++;
                        token = strtok(NULL, ",");
                    }

                    free(color_str);
                }
                break;
            }
            case 's':
                softmax = atof(optarg);
                break;
            case 'S':
                softmin = atof(optarg);
                break;
            case 'm':
                hardmax = atof(optarg);
                break;
            case 'M':
                hardmin = atof(optarg);
                break;
            case 't':
                snprintf(title, sizeof(title), "%s", optarg);
                break;
            case 'u':
                snprintf(unit, sizeof(unit), "%s", optarg);
                break;
        }
    }

    opterr = cached_opterr;

    if (softmax <= hardmin)
        softmax = hardmin + 1;
    if (hardmax <= hardmin)
        hardmax = FLT_MAX;

    // Plot characters only exist in ASCII mode, so asking for one selects it,
    // unless a drawing mode was also given explicitly.
    if (chars_set && ! mode_set)
        braille = block = 0;

    // braille/block need wide glyphs, so fall back to ASCII mode without them.
    // aa is 7-bit ASCII so it works on dumb terminals.
    if (MB_CUR_MAX <= 1)
        braille = block = 0;

    if (initscr() == NULL) {
        fprintf(stderr, "Error: failed to initialize ncurses\n");
        exit(1);
    }

#ifdef __OpenBSD__
    if (pledge("stdio tty", NULL) == -1)
        err(1, "pledge");
#endif

    // Check if any colors are defined
    bool has_colors = false;
    for (int i = 0; i < NUM_COLOR_ELEMENTS; i++) {
        if (colors[i] != -1) {
            has_colors = true;
            break;
        }
    }

    if (has_colors || braille || block || aa) {
        start_color();
        use_default_colors();

        // Initialize color pairs for different elements
        // COLOR_PAIR indexes match the enum + 1 because ncurses starts at 1
        // COLOR_PAIR(1): plot line (LINE_COLOR + 1)
        // COLOR_PAIR(2): axes (AXES_COLOR + 1)
        // COLOR_PAIR(3): text (TEXT_COLOR + 1)
        // COLOR_PAIR(4): title (TITLE_COLOR + 1)
        // COLOR_PAIR(5): max error indicator (MAX_ERROR_COLOR + 1)
        // COLOR_PAIR(6): min error indicator (MIN_ERROR_COLOR + 1)

        for (int i = 0; i < NUM_COLOR_ELEMENTS; i++) {
            if (colors[i] != -1) {
                init_pair(i + 1, fit_color(colors[i]), -1);  // -1: default background
            }
        }

        if (braille || block || aa) {
            int br1 = (colors[LINE_COLOR] != -1) ? colors[LINE_COLOR] : C_GREEN;
            int br2 = (line2color != -1) ? line2color
                      : (br1 == C_BLUE)  ? C_GREEN
                                         : C_BLUE;
            init_pair(PAIR_BR1, fit_color(br1), -1);
            init_pair(PAIR_BR2, fit_color(br2), -1);
            if (gradient && COLORS >= 256 && COLOR_PAIRS > PAIR_GRAD + GRAD_STEPS)
                init_gradient(br1);
        }
    }

    gettimeofday(&now, NULL);
    noecho();
    curs_set(FALSE);
    erase();
    refresh();
    getmaxyx(stdscr, height, width);

    redraw_screen(errstr);

    // If stdin is redirected, open the terminal for reading user's keystrokes.
    int tty = -1;
    if (! isatty(STDIN_FILENO))
        tty = open("/dev/tty", O_RDONLY);
    if (tty != -1) {
        // Disable input line buffering. The function below works even when stdin
        // is redirected: it searches for a terminal in stdout and stderr.
        cbreak();
    }

    int signal_fds[2];
    if (pipe(signal_fds) != 0) {
        perror("pipe");
        exit(1);
    }
    signal_read_fd = signal_fds[0];
    signal_write_fd = signal_fds[1];

    signal(SIGWINCH, signal_handler);
    signal(SIGINT, signal_handler);

    while (1) {
        struct timeval timeout = calculate_clock_refresh_timeout_from(now.tv_usec);

        const int events =
            wait_for_events(signal_read_fd, tty, stdin_is_open, &timeout);

        // Refresh the clock if the seconds have changed.
        const time_t displayed_time = now.tv_sec;
        gettimeofday(&now, NULL);
        if (now.tv_sec != displayed_time)
            redraw_needed = true;

        // Handle signals.
        if (events & EVENT_SIGNAL_READABLE) {
            unsigned char signal_number;
            const ssize_t count = read(signal_read_fd, &signal_number, 1);
            if (count > 0) {
                if (signal_number == SIGINT)
                    break;
                if (signal_number == SIGWINCH) {
                    endwin();
                    initscr();
                    erase();
                    refresh();
                    getmaxyx(stdscr, height, width);
                    redraw_needed = true;
                }
            }
        }

        // Handle user's keystrokes.
        if (events & EVENT_TTY_READABLE) {
            char key;
            int count = read(tty, &key, 1);
            if (count == 1) {    // we did catch a keystroke
                if (key == 'r')  // 'r' = toggle rate mode
                    rate = ! rate;
                else if (key == 'q')  // 'q' = quit
                    break;
                else if (key == '\f' || key == 12) {  // Ctrl+L = full screen refresh
                    clear();
                    redraw_needed = true;
                }
            } else if (count == 0) {
                close(tty);
                tty = -1;
            }
        }

        // Handle input data.
        if (events & EVENT_STDIN_READABLE) {
            bool input_closed = handle_input_event();
            if (input_closed) {
                close(STDIN_FILENO);
                stdin_is_open = false;
            }
        }

        // Refresh the screen if needed.
        if (redraw_needed) {
            redraw_screen(errstr);
            redraw_needed = false;
        }
    }

    endwin();
    return 0;
}
