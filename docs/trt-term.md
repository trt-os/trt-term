covers: `src/trt-term.c`

# trt-term
A terminal emulator window, linked with `libtrtos_gfx` only. It needs `trtos_wm` (run alone it exits 1). There is no shell yet, so it starts one fixed program, `/bin/termdemo` (`CHILD` in the source; when a shell exists, change it there), directly. The program only sees a POSIX tty.

## The pty
After the first `CONFIGURE` it opens a pty with `posix_openpt`/`grantpt`/`unlockpt`/`ptsname_r` from `trtos_term.h`, opens the slave, sets the window size (`TIOCSWINSZ`: rows, columns, pixels) and starts the child with `trtos_spawn`, the slave as its stdin, stdout and stderr. The parent then closes its slave end, so when the child exits the master hangs up. It waits on the WM pipe and the master together (`trtos_poll`). When the master hangs up it reaps the child with `wait4` and writes `[process exited, status N]` into the grid; the window stays open until closed. A close event ends trt-term (there are no signals, so a still running child is not killed; it sees the hang-up on its tty). If the pty or the child cannot be started it says so in the window.

## The screen
A grid of cells (character, bold / underline / reverse, foreground and background colour), up to 160 x 80, drawn with the 5x7 font at the WM's unit, reduced until 80 columns fit (so 6 x 8 pixel cells at 1 in the usual 480 x 300 window: 80 x 37), centred in the window. Window resizes change the grid size and the pty's window size (the child is not told: there is no `SIGWINCH`, it asks `TIOCGWINSZ` again); text keeps its position, what no longer fits is cut. Only changed rows are sent, found by hashing each row. The cursor is a yellow block (an outline when the window has no focus), hidden with `ESC [ ? 25 l`. No blinking, scrollback, selection or clipboard; non-ASCII text shows as `?` (the font has nothing else; a UTF-8 character is one `?`).

## What it understands
- Characters: CR, LF (also VT, FF), BS, TAB (every 8 columns), BEL ignored; printing wraps at the last column (the wrap happens on the next character) and scrolls at the bottom.
- `ESC [` (CSI): `A B C D E F G d H f` (cursor), `J K` (erase, 0 1 2), `L M` (insert/delete lines), `P @ X` (delete/insert/erase characters), `m` (SGR: 0, 1, 4, 7, 22, 24, 27, 30-37, 39, 40-47, 49, 90-97, 100-107, 38/48 with `;5;n` for 256 colours and `;2;r;g;b` for 24 bit), `s` / `u` (save and restore the cursor), `n` (5 answers `ESC [ 0 n`, 6 answers the cursor position `ESC [ row ; col R`), `c` (answers `ESC [ ? 1 ; 0 c`), `? 25 h` / `l` (cursor visibility). Erasing and scrolling fill with the current background. Other sequences, and everything with `<`, `=`, `>` or intermediate bytes, are ignored.
- `ESC` alone: `7` / `8` (save and restore), `c` (reset), `D`, `E`, `M`; `ESC ( ) # %` and one more byte, and `ESC ]` strings up to BEL or `ESC \`, are skipped. No scroll regions, character sets, tab stops, alternate screen or mouse modes.

## The keyboard
WM key events carry no modifiers, so Ctrl combinations cannot be typed. Printable keys and UTF-8 are sent as they are; Enter sends CR (the tty's ICRNL makes it a newline), Backspace sends DEL (the tty's ERASE), Escape and Tab send ESC and TAB, Delete (the WM sends 127) sends `ESC [ 3 ~`, the arrows send `ESC [ A` to `D`. Home and End do not exist in the WM's key set.

## Tests
`test_term.mjs` in `trtos-image` runs `/bin/trt-term` on its `wm_host.mjs` test host with the real `/bin/termdemo` on a real pty (see that file for what is checked).
