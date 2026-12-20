// trt-term: a terminal emulator window. Needs trtos_wm (run alone it exits 1). See docs/trt-term.md.
// It opens a pty (posix_openpt), starts CHILD with the slave as stdin, stdout and stderr, feeds everything the child writes to a
// VT100/ANSI emulator that keeps a grid of character cells, draws the grid with libtrtos_gfx and sends the keys it gets to the pty
// master as the bytes a terminal sends. The child only sees a POSIX tty.
#include "trtos_gfx.h"
#include "trtos_term.h"
#include "trtos_wm.h"

#define CHILD "/bin/termdemo"     // no shell yet: the program this terminal runs
#define MAXC 160                  // most columns and rows the grid holds (a window is at most 480 x 300 pixels: 80 x 37 cells at scale 1)
#define MAXR 80
#define DEF_FG TRTOS_GFX_RGB(255, 255, 255)
#define DEF_BG TRTOS_GFX_RGB(12, 14, 22)
#define CARET TRTOS_GFX_RGB(240, 200, 60)

enum { A_BOLD = 1, A_UL = 2, A_REV = 4 };
struct cell { uint8_t ch, attr; uint32_t fg, bg; };   // fg, bg: 0 = the default colour
static struct cell grid[MAXR][MAXC];
static int cols = 80, rows = 24, cx, cy, pending;     // pending: the last column was just written, the next character wraps
static int scx, scy;                                  // saved cursor (ESC [ s, ESC 7)
static int cursor_on = 1;
static uint8_t cur_attr;
static uint32_t cur_fg, cur_bg;

static int mfd = -1, child, exited, focused = 1;
static int W, H, s = 1, cw, chh, ox, oy;              // window size, text scale, cell size, where the grid starts (it is centred), all in pixels
static uint32_t px[TRTOS_WM_MAX_PX];
static struct trtos_gfx_surface surf;
static uint32_t sent[4096], now[4096];                // hash of each row: as the WM has it, as just drawn
static int force = 1, need = 1;

// ---- colours ----
static const uint32_t pal[16] = {
    TRTOS_GFX_RGB(0, 0, 0), TRTOS_GFX_RGB(205, 49, 49), TRTOS_GFX_RGB(13, 188, 121), TRTOS_GFX_RGB(229, 229, 16),
    TRTOS_GFX_RGB(36, 114, 200), TRTOS_GFX_RGB(188, 63, 188), TRTOS_GFX_RGB(17, 168, 205), TRTOS_GFX_RGB(229, 229, 229),
    TRTOS_GFX_RGB(102, 102, 102), TRTOS_GFX_RGB(241, 76, 76), TRTOS_GFX_RGB(35, 209, 139), TRTOS_GFX_RGB(245, 245, 67),
    TRTOS_GFX_RGB(59, 142, 234), TRTOS_GFX_RGB(214, 112, 214), TRTOS_GFX_RGB(41, 184, 219), TRTOS_GFX_RGB(254, 254, 254),
};
static uint32_t color256(int n) {
    static const int lv[6] = {0, 95, 135, 175, 215, 255};
    if (n < 16) return pal[n];
    if (n < 232) { n -= 16; return TRTOS_GFX_RGB(lv[n / 36], lv[n / 6 % 6], lv[n % 6]); }
    int v = 8 + (n - 232) * 10;
    return TRTOS_GFX_RGB(v, v, v);
}

// ---- the child and the pty ----
static void to_child(const char *b, int n) {
    for (int done = 0; done < n && mfd >= 0 && !exited;) {
        int w = SYS(write, mfd, b + done, n - done);
        if (w <= 0) return;
        done += w;
    }
}
static void reply(const char *t) { int n = 0; while (t[n]) n++; to_child(t, n); }
static void set_winsize(void) {
    struct winsize w = {(unsigned short)rows, (unsigned short)cols, (unsigned short)(cols * cw), (unsigned short)(rows * chh)};
    if (mfd >= 0) tcsetwinsize(mfd, &w);
}
static int start_child(void) {
    mfd = posix_openpt(TRTOS_O_RDWR);
    if (mfd < 0 || grantpt(mfd) < 0 || unlockpt(mfd) < 0) return -1;
    char name[32];
    if (ptsname_r(mfd, name, sizeof name) < 0) return -1;
    int sfd = SYS4(openat, TRTOS_AT_FDCWD, name, TRTOS_O_RDWR, 0);
    if (sfd < 0) return -1;
    set_winsize();
    child = SYS4(trtos_spawn, CHILD, sfd, sfd, sfd);
    SYS(close, sfd, 0, 0);                            // only the child keeps the slave open, so the master sees it hang up
    return child > 0 ? 0 : -1;
}

// ---- the grid ----
static struct cell blank(void) { return (struct cell){' ', 0, 0, cur_bg}; }
static void clear_cells(int r, int c0, int c1) { struct cell b = blank(); for (int c = c0; c < c1; c++) grid[r][c] = b; }
static void scroll_up(void) {
    __builtin_memmove(grid[0], grid[1], (rows - 1) * sizeof grid[0]);
    clear_cells(rows - 1, 0, MAXC);
}
static void scroll_down(void) {
    __builtin_memmove(grid[1], grid[0], (rows - 1) * sizeof grid[0]);
    clear_cells(0, 0, MAXC);
}
static void linefeed(void) { if (cy == rows - 1) scroll_up(); else cy++; }
static void put(int ch) {
    if (pending) { cx = 0; linefeed(); pending = 0; }
    grid[cy][cx] = (struct cell){(uint8_t)ch, cur_attr, cur_fg, cur_bg};
    if (cx == cols - 1) pending = 1; else cx++;
}
static int clamp(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static void reset_terminal(void) {
    cur_attr = 0; cur_fg = cur_bg = 0; cursor_on = 1; cx = cy = scx = scy = pending = 0;
    for (int r = 0; r < MAXR; r++) clear_cells(r, 0, MAXC);
}

// ---- the escape sequence parser ----
enum { S_GROUND, S_ESC, S_CSI, S_OSC, S_SKIP1 };
static int st, par[16], np, priv, ignore_csi, skip_utf8;
static int arg(int i, int def) { return i <= np && par[i] > 0 ? par[i] : def; }   // a missing or 0 parameter means the default

static void sgr(void) {
    for (int i = 0; i <= np; i++) {
        int v = par[i];
        if (v == 0) { cur_attr = 0; cur_fg = cur_bg = 0; }
        else if (v == 1) cur_attr |= A_BOLD;
        else if (v == 4) cur_attr |= A_UL;
        else if (v == 7) cur_attr |= A_REV;
        else if (v == 22) cur_attr &= ~A_BOLD;
        else if (v == 24) cur_attr &= ~A_UL;
        else if (v == 27) cur_attr &= ~A_REV;
        else if (v >= 30 && v <= 37) cur_fg = pal[v - 30];
        else if (v == 39) cur_fg = 0;
        else if (v >= 40 && v <= 47) cur_bg = pal[v - 40];
        else if (v == 49) cur_bg = 0;
        else if (v >= 90 && v <= 97) cur_fg = pal[v - 90 + 8];
        else if (v >= 100 && v <= 107) cur_bg = pal[v - 100 + 8];
        else if (v == 38 || v == 48) {
            uint32_t c = 0;
            if (i + 2 <= np && par[i + 1] == 5) { if (par[i + 2] < 256) c = color256(par[i + 2]); i += 2; }
            else if (i + 4 <= np && par[i + 1] == 2) { c = TRTOS_GFX_RGB(par[i + 2] & 255, par[i + 3] & 255, par[i + 4] & 255); i += 4; }
            if (c) { if (v == 38) cur_fg = c; else cur_bg = c; }
        }
    }
}
static int put_num(char *o, int v) {                   // v >= 0 as decimal at o, NUL terminated; returns its length
    char d[12]; int n = 0, k = 0;
    do { d[n++] = '0' + v % 10; v /= 10; } while (v);
    while (n) o[k++] = d[--n];
    o[k] = 0;
    return k;
}
static void csi(int f) {
    pending = 0;
    if (ignore_csi) return;
    if (priv) {                                       // ESC [ ? Pm h / l: only the cursor visibility (25)
        if ((f == 'h' || f == 'l') && par[0] == 25) cursor_on = f == 'h';
        return;
    }
    int n = arg(0, 1);
    switch (f) {
    case 'A': cy = clamp(cy - n, 0, rows - 1); break;
    case 'B': cy = clamp(cy + n, 0, rows - 1); break;
    case 'C': cx = clamp(cx + n, 0, cols - 1); break;
    case 'D': cx = clamp(cx - n, 0, cols - 1); break;
    case 'E': cy = clamp(cy + n, 0, rows - 1); cx = 0; break;
    case 'F': cy = clamp(cy - n, 0, rows - 1); cx = 0; break;
    case 'G': cx = clamp(n - 1, 0, cols - 1); break;
    case 'd': cy = clamp(n - 1, 0, rows - 1); break;
    case 'H': case 'f': cy = clamp(arg(0, 1) - 1, 0, rows - 1); cx = clamp(arg(1, 1) - 1, 0, cols - 1); break;
    case 'J':
        if (par[0] == 0) { clear_cells(cy, cx, MAXC); for (int r = cy + 1; r < rows; r++) clear_cells(r, 0, MAXC); }
        else if (par[0] == 1) { for (int r = 0; r < cy; r++) clear_cells(r, 0, MAXC); clear_cells(cy, 0, cx + 1); }
        else for (int r = 0; r < rows; r++) clear_cells(r, 0, MAXC);
        break;
    case 'K':
        if (par[0] == 0) clear_cells(cy, cx, MAXC); else if (par[0] == 1) clear_cells(cy, 0, cx + 1); else clear_cells(cy, 0, MAXC);
        break;
    case 'L': for (int i = 0; i < n && i < rows; i++) {   // insert lines at the cursor row
            __builtin_memmove(grid[cy + 1], grid[cy], (rows - 1 - cy) * sizeof grid[0]); clear_cells(cy, 0, MAXC); }
        break;
    case 'M': for (int i = 0; i < n && i < rows; i++) {   // delete lines
            __builtin_memmove(grid[cy], grid[cy + 1], (rows - 1 - cy) * sizeof grid[0]); clear_cells(rows - 1, 0, MAXC); }
        break;
    case 'P': for (int i = 0; i < n && i < cols; i++) {   // delete characters
            __builtin_memmove(&grid[cy][cx], &grid[cy][cx + 1], (cols - 1 - cx) * sizeof(struct cell)); clear_cells(cy, cols - 1, cols); }
        break;
    case '@': for (int i = 0; i < n && i < cols; i++) {   // insert blanks
            __builtin_memmove(&grid[cy][cx + 1], &grid[cy][cx], (cols - 1 - cx) * sizeof(struct cell)); clear_cells(cy, cx, cx + 1); }
        break;
    case 'X': clear_cells(cy, cx, clamp(cx + n, 0, cols)); break;
    case 'm': sgr(); break;
    case 's': scx = cx; scy = cy; break;
    case 'u': cx = clamp(scx, 0, cols - 1); cy = clamp(scy, 0, rows - 1); break;
    case 'n':
        if (par[0] == 5) reply("\x1b[0n");
        else if (par[0] == 6) {                                    // cursor position report: ESC [ row ; col R
            char r[32] = "\x1b[";
            int k = 2;
            k += put_num(r + k, cy + 1);
            r[k++] = ';';
            k += put_num(r + k, cx + 1);
            r[k++] = 'R';
            r[k] = 0;
            reply(r);
        }
        break;
    case 'c': reply("\x1b[?1;0c"); break;
    }
}
static void control(int b) {
    switch (b) {
    case '\r': cx = 0; pending = 0; break;
    case '\n': case 11: case 12: linefeed(); pending = 0; break;
    case '\b': if (cx > 0) cx--; pending = 0; break;
    case '\t': cx = clamp((cx / 8 + 1) * 8, 0, cols - 1); pending = 0; break;
    }
}
static void feed(int b) {
    need = 1;
    if (b == 24 || b == 26) { st = S_GROUND; return; }               // CAN, SUB cancel a sequence
    if (b == 27) { st = S_ESC; return; }
    if (b < 32) { if (st == S_OSC && b == 7) st = S_GROUND; else control(b); return; }
    switch (st) {
    case S_ESC:
        st = S_GROUND;
        if (b == '[') { st = S_CSI; np = 0; priv = ignore_csi = 0; for (int i = 0; i < 16; i++) par[i] = 0; }
        else if (b == ']') st = S_OSC;
        else if (b == '(' || b == ')' || b == '#' || b == '%') st = S_SKIP1;
        else if (b == '7') { scx = cx; scy = cy; }
        else if (b == '8') { cx = clamp(scx, 0, cols - 1); cy = clamp(scy, 0, rows - 1); pending = 0; }
        else if (b == 'c') reset_terminal();
        else if (b == 'D') { linefeed(); pending = 0; }
        else if (b == 'E') { cx = 0; linefeed(); pending = 0; }
        else if (b == 'M') { if (cy == 0) scroll_down(); else cy--; pending = 0; }
        return;
    case S_SKIP1: st = S_GROUND; return;
    case S_OSC: return;                                               // title and the like: ignored until BEL or ST
    case S_CSI:
        if (b >= '0' && b <= '9') { if (par[np] < 6553) par[np] = par[np] * 10 + (b - '0'); }
        else if (b == ';') { if (np < 15) np++; }
        else if (b == '?') priv = 1;
        else if (b == '<' || b == '=' || b == '>' || (b >= ' ' && b <= '/')) ignore_csi = 1;
        else if (b >= '@' && b <= '~') { st = S_GROUND; csi(b); }
        return;
    }
    if (skip_utf8 > 0 && (b & 0xC0) == 0x80) { skip_utf8--; return; }  // the rest of a UTF-8 character already shown as ?
    if (b >= 0xC0) { put('?'); skip_utf8 = b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : 1; return; }
    if (b >= 0x7F) return;
    put(b);
}
static void say(const char *t) { for (int i = 0; t[i]; i++) feed((unsigned char)t[i]); }

// ---- drawing ----
static void draw(void) {
    trtos_gfx_fill(&surf, 0, 0, W, H, DEF_BG);
    for (int r = 0; r < rows; r++)
        for (int c = 0; c < cols; c++) {
            struct cell *k = &grid[r][c];
            uint32_t f = k->fg ? k->fg : DEF_FG, b = k->bg ? k->bg : DEF_BG;
            if (k->attr & A_REV) { uint32_t t = f; f = b; b = t; }
            int x = ox + c * cw, y = oy + r * chh;
            if (b != DEF_BG) trtos_gfx_fill(&surf, x, y, cw, chh, b);
            if (k->ch > ' ') {
                char t[2] = {(char)k->ch, 0};
                trtos_gfx_text(&surf, x, y, s, t, f);
                if (k->attr & A_BOLD) trtos_gfx_text(&surf, x + 1, y, s, t, f);
            }
            if (k->attr & A_UL) trtos_gfx_fill(&surf, x, y + 7 * s, cw, s, f);
        }
    if (cursor_on && !exited && cx < cols && cy < rows) {
        int x = ox + cx * cw, y = oy + cy * chh;
        if (focused) {                                                // a block, the character under it drawn dark
            struct cell *k = &grid[cy][cx];
            trtos_gfx_fill(&surf, x, y, cw - s, chh - s, CARET);
            if (k->ch > ' ') { char t[2] = {(char)k->ch, 0}; trtos_gfx_text(&surf, x, y, s, t, DEF_BG); }
        } else {                                                      // an outline when the window has no focus
            trtos_gfx_fill(&surf, x, y, cw - s, s, CARET);
            trtos_gfx_fill(&surf, x, y + chh - 2 * s, cw - s, s, CARET);
            trtos_gfx_fill(&surf, x, y, s, chh - s, CARET);
            trtos_gfx_fill(&surf, x + cw - 2 * s, y, s, chh - s, CARET);
        }
    }
}
// Draw, then send the rows that differ from what the WM has (one PIXELS request per run of rows).
static void flush(void) {
    if (!need && !force) return;
    need = 0;
    draw();
    for (int y = 0; y < H; y++) {
        uint32_t h = 2166136261u;
        for (int x = 0; x < W; x++) h = (h ^ px[y * W + x]) * 16777619u;
        now[y] = h;
    }
    for (int y = 0; y < H;) {
        if (!force && now[y] == sent[y]) { y++; continue; }
        int y0 = y;
        while (y < H && (force || now[y] != sent[y])) { sent[y] = now[y]; y++; }
        uint32_t head[4] = {TRTOS_WM_REQ_PIXELS, (uint32_t)y0, (uint32_t)(y - y0), (uint32_t)W};
        SYS(write, 1, head, 16);
        SYS(write, 1, px + y0 * W, (y - y0) * W * 4);
    }
    force = 0;
}

// ---- the keyboard: what a terminal sends ----
static void key(uint32_t k) {
    char b[8];
    int n = 0;
    const char *seq = 0;
    if (k == TRTOS_KEY_UP) seq = "\x1b[A";
    else if (k == TRTOS_KEY_DOWN) seq = "\x1b[B";
    else if (k == TRTOS_KEY_RIGHT) seq = "\x1b[C";
    else if (k == TRTOS_KEY_LEFT) seq = "\x1b[D";
    else if (k == 127) seq = "\x1b[3~";                                // Delete
    if (seq) { reply(seq); return; }
    if (k == 8) b[n++] = 127;                                          // Backspace sends DEL, the tty's ERASE
    else if (k == 10 || k == 13) b[n++] = '\r';                        // Enter sends CR; the tty turns it into a newline (ICRNL)
    else if (k < 0x80) b[n++] = (char)k;
    else if (k < 0x800) { b[n++] = 0xC0 | k >> 6; b[n++] = 0x80 | (k & 63); }
    else if (k < 0x10000) { b[n++] = 0xE0 | k >> 12; b[n++] = 0x80 | (k >> 6 & 63); b[n++] = 0x80 | (k & 63); }
    else if (k < 0x110000) { b[n++] = 0xF0 | k >> 18; b[n++] = 0x80 | (k >> 12 & 63); b[n++] = 0x80 | (k >> 6 & 63); b[n++] = 0x80 | (k & 63); }
    to_child(b, n);
}

// ---- the window ----
static int configure(const struct trtos_wm_msg *m) {
    if (m->a == 0 || m->b == 0 || m->b > 4096 || m->a > 16384 || m->a * m->b > TRTOS_WM_MAX_PX) return -1;
    W = m->a;
    H = m->b;
    s = m->c > 0 ? (int)m->c : 2;
    while (s > 1 && W / (6 * s) < 80) s--;                 // the biggest text that still gives 80 columns
    cw = 6 * s;
    chh = 8 * s;
    cols = clamp(W / cw, 1, MAXC);
    rows = clamp(H / chh, 1, MAXR);
    ox = (W - cols * cw) / 2;
    oy = (H - rows * chh) / 2;
    surf = (struct trtos_gfx_surface){px, W, H};
    for (int r = 0; r < MAXR; r++)                                     // nothing outside the new size survives a later growth
        for (int c = 0; c < MAXC; c++) if (r >= rows || c >= cols) grid[r][c] = (struct cell){' ', 0, 0, 0};
    cx = clamp(cx, 0, cols - 1); cy = clamp(cy, 0, rows - 1); pending = 0;
    set_winsize();                                                     // there is no SIGWINCH: a program asks TIOCGWINSZ again
    force = need = 1;
    return 0;
}
static void child_gone(void) {
    if (exited) return;
    int status = 0;
    SYS(wait4, child, &status, 0);
    exited = 1;
    char t[48] = "\r\n[process exited, status ";
    int k = 0;
    while (t[k]) k++;
    k += put_num(t + k, (status >> 8) & 255);
    t[k++] = ']';
    t[k] = 0;
    cur_attr = 0; cur_fg = cur_bg = 0;
    say(t);
}
static void pump(void) {                                               // everything the child has written, up to a limit
    for (int rounds = 0; rounds < 16 && !exited; rounds++) {
        struct pollfd p = {mfd, TRTOS_POLLIN, 0};
        if (SYS(trtos_poll, &p, 1, 0) <= 0) return;
        if (!(p.revents & TRTOS_POLLIN)) { if (p.revents & (TRTOS_POLLHUP | TRTOS_POLLERR)) child_gone(); return; }
        char buf[4096];
        int n = SYS(read, mfd, buf, sizeof buf);
        if (n <= 0) { child_gone(); return; }                          // EIO: every slave end is closed
        for (int i = 0; i < n; i++) feed((unsigned char)buf[i]);
    }
}
static int handle(const struct trtos_wm_msg *m) {                      // 0: the window is closed
    switch (m->type) {
    case TRTOS_WM_EV_CLOSE: return 0;
    case TRTOS_WM_EV_CONFIGURE: return configure(m) == 0;
    case TRTOS_WM_EV_FOCUS: focused = m->a != 0; need = 1; break;
    case TRTOS_WM_EV_KEY: if (m->c & TRTOS_WM_PRESSED) key(m->a); break;
    }
    return 1;
}

__attribute__((export_name("trtos_start")))
void trtos_start(void) {
    struct trtos_wm_msg ev;
    if (SYS(read, 0, &ev, 16) != 16 || ev.type != TRTOS_WM_EV_CONFIGURE) SYS(exit, 1, 0, 0);
    reset_terminal();
    if (configure(&ev) < 0) SYS(exit, 1, 0, 0);
    if (start_child() < 0) { exited = 1; say("trt-term: cannot start " CHILD "\r\n"); }
    for (;;) {
        flush();
        struct pollfd p[2] = {{0, TRTOS_POLLIN, 0}, {mfd, TRTOS_POLLIN, 0}};
        SYS(trtos_poll, p, exited ? 1 : 2, -1);
        if (!exited && p[1].revents) pump();
        if (p[0].revents & (TRTOS_POLLIN | TRTOS_POLLHUP)) {
            if (SYS(read, 0, &ev, 16) != 16 || !handle(&ev)) SYS(exit, 0, 0, 0);
        }
    }
}
