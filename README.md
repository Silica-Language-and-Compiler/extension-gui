# extension-gui

> [!IMPORTANT]
> **Cryptography: what this extension uses, and where**
>
> - **[Cryptography](contract/cryptography.md)**: every algorithm, protocol, key and certificate.
> - **[Cryptographic bill of materials (CBOM)](contract/cbom.cdx.json)**: the same facts in machine-readable form (CycloneDX 1.6).

Native windows from Silica on a Mac, as an extension a project adds with `silica install gui`:
real AppKit buttons, text fields, lists and menus, laid out in rows and columns, and a canvas to
draw on.

- **`gui`**: pure Silica. Builds the interface and the requests, and decodes replies and events.
- **`dangerous_gui`**: the FFI worker that hands them to AppKit.

| | |
|---|---|
| Windows | open, close, title, size, minimum size, resizable, centre; `:closed` and `:resized` events |
| Layout | column, row, grid, scroll, group box, tabs, split view, padding, spacer, separator |
| Controls | label, button, link, checkbox, switch, radio group, text field, secure field, search field, text area, slider, stepper, progress bar, spinner, dropdown, combo box, segmented control, date picker, colour well, image (from a file or from pixels), list, table |
| Changing them | text, value, items, enabled, visible, tooltip, size, font, colour, editable, focus; add and remove children |
| Canvas | a display list of rectangles, rounded rectangles, ovals, lines, polygons, polylines, text and pixels; mouse, scroll and key events |
| Menus | a menu bar of your own between Edit and Window, shortcuts, context menus; the Quit item becomes a `:quit` event |
| Dialogs | alerts (app-modal or as a sheet), open and save panels |
| Also | timers, the clipboard, opening a URL, a beep, the screen's size and appearance, snapshots of a window or widget to a PNG file |
| Tests | `click`, `answer` and `choose` act as the user would, and send the same events |
| Events | one queue: clicks, toggles, changes, selections, mouse, keys, timers, dialog answers, events of your own |

The program names every window, widget, menu item and timer with an id it chooses, so a whole
window is built in one request and each event says which id it concerns. Numbers are `int64`
throughout, colours included (`0xRRGGBBAA`).

macOS only: it is made on AppKit, through a C wrapper
(`src/dangerous_exposure_source/gui/silica_gui.c`). AppKit works only on a process's main thread,
so the wrapper takes the main thread over before the program starts, and runs the Silica program
on a thread of its own. AppKit ends a program that calls it wrongly, so the wrapper checks every
request first and answers a wrong one with an error. This happens in every program that uses
`dangerous_gui`, even one that opens no window. Without a window server (over SSH, for
instance), or with `SILICA_GUI_NO_DISPLAY=1` in the environment, the program keeps its main
thread and every request answers `:no_display`. [`SPEC.md`](SPEC.md) has every function and the
wire protocol.

## Use it

```bash
silica install gui                      # into ./ext/gui/, C wrapper included
```

Spawn the two workers once: one runs commands and queries, the other waits for events, so
waiting never holds up a command.

```silica
_w: dangerous_actor_ref <- spawn_dangerous_registered(0, dangerous_gui@worker, :dangerous_gui_worker, stack_policy(0, :release_on_return), state_policy(:keep_state_area));
_e: dangerous_actor_ref <- spawn_dangerous_registered(0, dangerous_gui@worker, :dangerous_gui_events, stack_policy(0, :release_on_return), state_policy(:keep_state_area));
```

Then build the interface with the functions of `gui`, send it with `gui@apply`, and ask for
events with `gui@wait_event`. Re-create each `(:gui_reply, raw)` in the handler that receives it
before decoding it with `gui@decode`.

```silica
// A window with a label (id 2) and a button (id 3). Clicking it sends a :clicked event for 3.
_: boolean <- gui@apply(me, 1, gui@window(1, "Hello", 300, 100,
    gui@padded(20, gui@column(0, 12, concat(gui@label(2, "Not clicked yet"), gui@button(3, "Click me"))))));
_: boolean <- gui@wait_event(me, 2, -1);
// ... and on the :clicked event:
_: boolean <- gui@apply(me, 1, gui@set_text(2, "Clicked"));
```

Complete programs, each one folder with a `dangerous_<name>.silica`:

- [`examples/hello`](examples/hello): the smallest complete program, commented as a tutorial: a
  text field, a button that greets you, and a counter.
- [`examples/gallery`](examples/gallery): every widget, in six tabs, with a status line that
  shows each event as it comes; also a menu bar, context menus, an alert, open and save panels,
  a timer driving a progress bar, and a link.
- [`examples/paint`](examples/paint): drawing on a canvas with the mouse; pen colour and width,
  Undo and Clear, Cmd-Z and Delete on the canvas.
- [`examples/todo`](examples/todo): a list of tasks with Add, Remove and Mark done, a search
  filter, a File menu with a shortcut, and an alert that confirms Clear Done.

Run as `silica run .` they are ordinary interactive apps that end when you close the window.
With `silica run . -- --self-test` each one drives its own window (`gui@click`, `set_value`,
`answer`, `choose`, `post_event`), checks the result with `gui@get` and exits 2 (`:ok`) within
seconds; the release workflow runs them that way.

## Develop

```bash
silica test src                  # the tests of src/; they open windows
tools/wrapper_test.sh            # the C wrapper alone, with ASan and UBSan; also tools/wrapper_test.sh <seed>
tools/package.sh                 # dist/gui.zip, as the release builds it
python3 -I tools/check_cbom.py   # the CBOM is well formed and agrees with the source

cd examples/hello                # try the zip the way a user would
silica install ../../dist/gui.zip
silica run .                     # the app; close the window to end it
silica run . -- --self-test      # drives itself and exits 2 (:ok)
```

The tests need a logged-in session with a window server: run them at your desk, not over plain
SSH. `tools/wrapper_test.sh` builds `tools/wrapper_test.c` with AddressSanitizer and
UndefinedBehaviorSanitizer, runs it once with `SILICA_GUI_NO_DISPLAY=1` (every op must answer
`:no_display`), then with the display: every element, event and error, and last 600 damaged
requests. The seed (12345 unless given) chooses the damage. The compiler prints warning W4001
for the FFI binding; that is expected.

## Release

Every merge into `main` is released by the [Build and release](.github/workflows/release.yml)
workflow as `vX.Y.Z`, with `gui.zip` and `SPEC.md`. `main` only accepts pull requests, and the
workflow lints and tests each one. A release bumps the patch number of the newest tag; for a new
minor or major version, raise `version` in `silica.bom`.

## License

Apache License 2.0. See [LICENSE](LICENSE).
