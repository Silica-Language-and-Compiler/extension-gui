# Contributing to extension-gui

Thank you for your interest in `extension-gui`, a Silica extension for native
windows and controls on a Mac. This document describes how to participate and what to expect when you open
issues or pull requests.

## License

By contributing code, documentation, or other materials to this repository,
you agree that your contributions are licensed under the **Apache License,
Version 2.0**, the same license as the project. See the [`LICENSE`](LICENSE) file
for the full text. If you add a new file, you may use the standard Apache 2.0
header for that file type (see the appendix in `LICENSE`).

## AI use

Read the [AI policy](AI_POLICY.md) before you contribute. In short: you are responsible for every
change you submit, AI is not accepted as a co-contributor on commits, and issues, comments and
pull request descriptions must be in your own words.

## Before you start

- Read the [README](README.md) for what the extension does and how to build, test and release it.
- Read [`SPEC.md`](SPEC.md), the specification of every module and of the worker protocol, down
  to the bytes on the wire. A change to behaviour starts as a change to `SPEC.md`.
- Silica itself is specified in the language specification (`silica spec`). Look things up there
  rather than guessing syntax from other languages.

## How to contribute

1. **Issues**: use GitHub issues for bug reports, feature ideas, and design
   discussion. Include enough context to reproduce bugs (platform, `silica version`, commands,
   expected vs. actual behavior).
2. **Pull requests**: keep changes focused on a single concern when possible.
   Reference related issues in the PR description. Update `SPEC.md`, the tests and the
   changelog (`SPEC.md` §11) when your change affects behavior that users rely on.
   A change to the cryptography the extension uses updates `contract/cbom.cdx.json` and
   `contract/cryptography.md` in the same commit.
3. **Commits**: write clear commit messages in plain language. Group related
   edits so reviewers can follow the history.
4. **Continuous Integration**: before a pull request is submitted, all of these must pass:
   - `silica test src`: every `*_test.silica` under `src/`.
   - `tools/wrapper_test.sh`: the C wrapper alone (`tools/wrapper_test.c`), built with
     AddressSanitizer and UndefinedBehaviorSanitizer, `-Wall -Wextra -Werror`. It runs twice:
     once with `SILICA_GUI_NO_DISPLAY=1`, where every op must answer `:no_display` and the
     program must keep the main thread, and once with the display, through every element,
     event and error, ending with 600 damaged requests that must all be answered and leave
     nothing behind. `tools/wrapper_test.sh <seed>` damages them differently (the seed is 12345
     unless given); try a few seeds after a change to the parsing.
   - `tools/package.sh`: packaging, which also checks that every exported module is described
     in `SPEC.md`.
   - `python3 -I tools/check_cbom.py`: the cryptography bill of materials (CBOM).
   - Every program under `examples/`, run against the packaged zip
     (`silica install ../../dist/gui.zip`, then `silica run . -- --self-test`, which must
     exit 2).

   The tests open real windows, so they need a logged-in macOS session with a window server.
   Run them at your desk, not over plain SSH: without a window server every request answers
   `:no_display`. CI runs the same steps on GitHub's macOS (Apple silicon) runners, which have
   such a session.

## The C wrapper

`src/dangerous_exposure_source/gui/silica_gui.c` is the only foreign code in the extension, and
every line of it runs outside Silica's safety guarantees. Changes to it get extra scrutiny:

- **It takes over the main thread.** A constructor runs before Silica's `main`, moves the Silica
  program to a thread of its own and keeps the real main thread for AppKit's event loop
  (`SPEC.md` §1.5). Every program that links the wrapper is started this way, even one that never
  opens a window. Keep the constructor short, and keep the fallback: with no window server, with
  `SILICA_GUI_NO_DISPLAY` set, or when it is not on the main thread, it must do nothing and let
  the program run as usual.
- **AppKit only on the main thread.** Every AppKit call goes through
  `dispatch_sync(dispatch_get_main_queue(), ...)`. The widget registry is touched only there. The
  event queue is the one thing the threads share, under its mutex.
- **Check first, then call AppKit.** AppKit raises Objective-C exceptions on bad input, and an
  exception that reaches C ends the user's whole program. Check every index, range, size, kind
  and string (no NUL bytes) before AppKit sees it. A new command comes with tests of its wrong
  uses in `tools/wrapper_test.c`.
- **All or nothing per command.** A command that makes widgets takes each id as it makes the
  element, so a repeated id in one request is `:duplicate_id`. When the command fails it destroys
  what it made and gives every id back, so a failure leaves nothing behind.
- **Keep its surface small.** New requests go through `silica_gui_op` as a new op number, and new
  commands, elements and drawing ops as new names inside `apply`, not as new exported symbols.
- **There is no ARC.** The wrapper holds one retain on everything it makes, in the registry, and
  `remove` releases it. Work on each thread runs inside an autorelease pool.
- It must build without warnings (`-Wall -Wextra`), and must never retain a pointer it was given
  or return one it still uses (FFI wrapper specification §11).

## Code and documentation style

- Match the style of surrounding code and files in the same area of the tree.
- Prefer minimal, purposeful changes over large refactors unless coordinated
  through an issue or design discussion.

## Rules

* We have a zero tolerance policy for failure to abide by the Silica
  [code of conduct](https://github.com/Silica-Language-and-Compiler/silica/blob/main/CODE_OF_CONDUCT.md).
  It is very standard, but please make sure you have read it.
* Issues may be opened to propose new ideas, to ask questions, or to file bugs.
* Before working on a feature, please propose it in an issue first. Discussions are best centered
  on the *use case* for a feature rather than the proposed feature itself.
* Before starting work, please comment on the issue so others know it is being handled.

## Questions

If something in this document or the build is unclear, open an issue so the
project can improve these instructions.
