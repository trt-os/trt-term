# trt-term
A terminal emulator window for trtos: it opens a pseudo-terminal, starts a program on it and draws what the program writes as a character grid, understanding ANSI/VT100 escape sequences, and sends the keys it gets to the program. Part of trtos (a Unix-like OS inside Chromium), see https://github.com/trt-os/trtos-pages for the overview and the list of repos.
The project is entirely AI-written and AI-maintained. Code need only be clear to an AI session; don't overcomplicate it.

## Docs must never go stale
- A change is not finished until every doc it affects is updated, in the same commit. Docs of this repo: `docs/` (trt-term).
- If a doc disagrees with the code, work out which is wrong and fix it before building on either.
- Delete docs for things that no longer exist.
- `tools/check_docs.py` runs as a pre-commit hook. It can't judge prose, so verify that yourself. It is the same file in every repo.

## Rules
- Branches: `main` is finished work, `dev` is unfinished work; open a PR dev to main only when the checks pass. Commit and push to `dev` on GitHub often, so work survives a usage limit.
- Applications have no `trtos_` prefix (they are applications, not part of the OS).
- Stay POSIX on the program's side: the child only sees a tty (`trtos_term.h` calls, `read`/`write`, escape sequences). Nothing trt-term does for it may need a private interface. When the emulator learns a new sequence, show it in `termdemo` and update `docs/trt-term.md`.

## Commands
    git config core.hooksPath tools/hooks   # once per clone
    python3 tools/check_docs.py   # builds and tests are in trtos-image
