# The extension-gui Specification

## 1. Introduction

### 1.1 Overview

`extension-gui` puts native macOS windows and controls on the screen from Silica, through
AppKit. It has two modules:

- **`gui`**: pure. Builds the interface (windows, layout, controls, drawing, menus) as strings, sends requests to the workers, and decodes replies and events.
- **`dangerous_gui`**: the FFI worker, over the C wrapper `silica_gui.c`.

The widgets are AppKit's own (`NSButton`, `NSTextField`, `NSTableView` ...), so they look and
behave as in any Mac application. "Silica §N" is the language specification (`silica spec`), and
"FFI §N" its `silica_ffi_wrapper_specification.md`.

### 1.2 Design Principles

- **The wrapper takes over the main thread.** AppKit works only on a process's main thread, so the C wrapper moves the Silica program to a thread of its own before `main` starts (§1.5).
- **Ids are chosen by the program.** Every window, widget, menu item, timer and dialog is named by an `int64` id that the program picks. A whole window is therefore built in one request, without waiting for handles, and every event says which id it concerns. Id 0 makes an anonymous element: it exists, but cannot be referred to and sends no events.
- **Integers everywhere.** Coordinates, sizes, values and colours are `int64`. Sizes are in points. A colour is `0xRRGGBBAA`: `0xFF0000FF` is opaque red.
- **Checked before AppKit sees it.** AppKit ends the whole process when it is called wrongly, and C cannot catch that. The wrapper checks every request first (ids, kinds, indexes, sizes, strings), and a wrong one is a reply with `ok: false`. Nothing a program sends through `gui` can end it.
- **Two workers.** One runs commands and queries in order. The other only waits for events. Waiting for the user therefore never holds up a command.
- **Fail soft, never silent.** Every request gets a reply. A failed `apply` says which command failed and why.

### 1.3 Supported Compilers and Targets

Compiler 999887 or later; `macos-applesilicon` only. On any other target the C wrapper does not
compile, and says why. The windows need a logged-in session with a window server.

### 1.4 Installation

`silica install gui` unpacks into `./ext/gui/`, and the CLI builds the C wrapper from there.
Nothing else is needed: AppKit is part of macOS. A project must not have modules of its own named
`gui` or `dangerous_gui`.

### 1.5 The Main Thread

AppKit works only on a process's main thread, and the Silica runtime keeps its main thread parked
in `wait_for_exit`. So the C wrapper has a constructor, which runs before Silica's `main`. It
takes the main thread over when all of these hold:

- it runs on the process's main thread;
- the environment variable `SILICA_GUI_NO_DISPLAY` is not set;
- the process has a window-server session;
- AppKit starts, and the program's thread can be made.

It then starts AppKit as an accessory application (no Dock icon), sets up the main menu (§3.12),
and runs the program's `main`, and so everything it spawns, on a new thread with a 256 MB stack.
The real main thread runs AppKit's event loop for ever. When `main` returns, the process ends with
`exit` and `main`'s status.

When any of them does not hold, the constructor does nothing: the program runs on the main thread
as usual, and every request answers `:no_display`. `SILICA_GUI_NO_DISPLAY` set to any value
(`SILICA_GUI_NO_DISPLAY=1`, for one) forces this.

This happens in every program that links the wrapper, which is every program that uses
`dangerous_gui`, whether or not it opens a window. In such a program:

- `main` and every actor run off the process's main thread. Other C code in the program that needs the main thread (another extension on AppKit, for one) does not get it.
- The process ends with `exit` when `main` returns.
- The program has no Dock icon and no menu bar until it shows its first window. That window makes it a regular application and brings it to the front.

Every AppKit call is made on the main thread. `apply`, `get`, `screen` and `clipboard` wait there
for their turn. `wait_event` and `post_event` touch only the event queue, so they are answered
even while the main thread is busy.

## 2. Modules

| Module | Effects | Exports |
|--------|---------|---------|
| `gui` | `concurrency` inside the requests (§3.3), `mem(normal)` and `transport` inside most others; otherwise pure | §3.3, §3.6 to §3.11, §5 |
| `dangerous_gui` | `external_danger`, `concurrency` | `worker/2` |

## 3. The Worker Protocol

### 3.1 Starting the Workers

Spawn both, once, before the first request:

```silica
_w: dangerous_actor_ref <- spawn_dangerous_registered(0, dangerous_gui@worker, :dangerous_gui_worker, stack_policy(0, :release_on_return), state_policy(:keep_state_area));
_e: dangerous_actor_ref <- spawn_dangerous_registered(0, dangerous_gui@worker, :dangerous_gui_events, stack_policy(0, :release_on_return), state_policy(:keep_state_area));
```

Both run the same function. `gui@wait_event` goes to `:dangerous_gui_events`; every other request
goes to `:dangerous_gui_worker`. Each worker takes one request at a time, in order, on a thread
of its own. A module that uses `dangerous_gui` must be named `dangerous_*` (FFI §3.1); one that
uses only `gui` need not be. A program that spawns dangerous workers also needs a failure
reporter, registered first, and a `region_dump_limit` (§8).

There is one user interface per process. The workers share it: an id made through one request is
known to every later request, whoever sends it.

### 3.2 Ids

An id is an `int64` from 1 to 2^62 (4611686018427387904), chosen by the program. Windows,
widgets, menu items, timers, alerts and panels share one id space.

| Case | Result |
|------|--------|
| Making something with id 0 | It is anonymous: it cannot be referred to and sends no events |
| Making something with an id below 0 or above 2^62 | `:out_of_range` |
| Making something with an id that is alive | `:duplicate_id`, also when the same request made it a moment before |
| Naming an id (to change, query or remove what it names) that is 0, below 0 or above 2^62 | `:out_of_range` |
| Naming an id from 1 to 2^62 that names nothing alive | `:unknown_id` |

An id is freed when what it names goes: by `remove`, by `close`, by the user closing a window, by
a one-shot timer firing, by an alert being answered, by a panel being closed, and by `menu_bar` or
`context_menu` replacing the menu that held it. Removing a container frees every id inside it. A
freed id may be used again.

Some elements take no id: `tab`, `padded`, `spacer`, `separator`, `menu` and `menu_separator`.

### 3.3 Requests

Each takes `reply_to: actor_ref` and `id: int64` first (left out below), sends the request, and
gives `true` when it was queued. The request's `id` is the program's own number for matching the
reply; it is not a widget id.

| Function | Worker | Does | `value` and `info` |
|----------|--------|------|--------------------|
| `apply(commands: string)` | `:dangerous_gui_worker` | Runs the commands (§3.5 to §3.11) in order | `value`: how many ran, also on failure. On failure `gui@failed_command(info)` |
| `wait_event(timeout_ms)` | `:dangerous_gui_events` | Replies with the oldest event in the queue; `timeout_ms` -1 waits for ever, 0 does not wait | `value`: the event's code. `gui@event_of(info)`: §4. With no event in time, the error `:timeout` |
| `get(widget)` | `:dangerous_gui_worker` | The state of a widget, window, menu item, timer, alert or panel | `gui@state_of(info)`: §5.1 |
| `screen()` | `:dangerous_gui_worker` | The main screen | `gui@screen_of(info)`: §5.2 |
| `clipboard()` | `:dangerous_gui_worker` | The clipboard's text, as the reply's `data`; "" when it holds none | 0 |
| `post_event(value, text: string)` | `:dangerous_gui_worker` | Queues a `:user` event with that value and text (§4), for any actor to wake the one waiting for events | 0 |

**apply stops at the first command that fails.** The commands before it stay done; the failing
one and those after it are not done. `value` says how many ran, `error_text` names the failing
command and why (`set_value 7: no such id (7)`), and `gui@failed_command(info)` gives its
position, counting from 1. A command that makes widgets and fails leaves nothing behind: no
half-built window, no id taken.

**Commands send no events.** A change that a command makes (`set_text`, `set_value`, `set_size`
on a window ...) sends no event. The exceptions are `click`, `answer` and `choose`, which send
what the user's action would.

Send `wait_event` again after each event. One request waits at a time; a second one queues behind
it on the events worker.

### 3.4 Replies

The reply is `(:gui_reply, raw)`. `raw` is external-danger-touched: the handler that receives it
must re-create it before anything else (FFI §7.7), with a `max_bytes` larger than the longest text
it can hold (a clipboard, a text area). Then `gui@decode` gives:

```silica
{ id: int64, op: atom, ok: boolean, error: atom, value: int64, error_text: string, info: string, data: string }
```

| Field | Meaning |
|-------|---------|
| `id` | The request's id; -1 when the reply is malformed |
| `op` | The function that asked: `:apply`, `:wait_event`, `:get`, `:screen`, `:clipboard` or `:post_event`; `:unknown` for another op number |
| `ok` | Whether it worked |
| `error` | `:none` when ok, or why not (§6) |
| `value` | By request (§3.3); 0 on failure, except for `apply` |
| `error_text` | The failure in words; "" when ok |
| `info` | More; read it with the function §3.3 names. "" on failure, except for `apply` |
| `data` | The text of `clipboard` only; "" on failure |

### 3.5 Building Commands

The functions of §3.6 to §3.11 are pure and give a `string`. A string of commands is passed to
`apply`; join several and they run in that order. Elements (things that make a widget) are
commands too, but an element can only stand inside a window, inside another element, or in
`append`: one given to `apply` on its own is `:bad_request`. A container takes its children as
one string: the elements joined, or "" for none. Drawing ops (§3.11) and menu entries (§3.10) are
joined the same way. Join with `concat`, with `gui@join2(a, b)` to `gui@join8(...)`, or with
`gui@join(xs)` on a list (§5.3).

| Argument | Meaning |
|----------|---------|
| any not typed below | `int64` |
| a `string` | UTF-8 with no NUL byte; otherwise `:bad_request`. The text of `post_event` may hold any bytes |
| `items: string` | Entries separated by `"\n"`. A trailing `"\n"` is ignored, "" is no entries, and an empty line is an empty entry. At most 100000 entries. `gui@items(xs)` makes one from a list |
| `selected` | An index from 0, or -1 for none. Another value is `:out_of_range` |
| `color` | `0xRRGGBBAA`, from 0 to 4294967295; `gui@rgb` and the named colours of §5.3 make one |
| `width`, `height` | Points; the limits are in §7 |

### 3.6 Windows

A window can only be made at the top level of `apply`, not inside another element.

| Function | Does |
|----------|------|
| `window(id, title: string, width, height, content: string)` | Opens a window whose content area is `width` × `height` points (1 to 100000), holding the element `content` with no padding (use `padded`). It is resizable, closable and minimisable, centred, and becomes the key window. When the user closes it (the close button, Cmd-W, Window > Close), it sends `:closed` and is removed |
| `close(id)` | Closes and removes a window. No `:closed` event |
| `set_min_size(id, width, height)` | The smallest content size the user can resize it to, 0 to 100000 |
| `set_resizable(id, on: boolean)` | Whether the user can resize it |
| `center(id)` | Centres it on the screen |

These take a window id; another kind is `:wrong_kind`. `set_text`, `set_visible`, `set_size`,
`focus`, `append`, `remove`, `get` and `snapshot` also work on windows (§3.9). The first window
shown gives the program a Dock icon and brings it to the front.

### 3.7 Layout

| Function | AppKit | Does |
|----------|--------|------|
| `column(id, spacing, children: string)` | `NSStackView` | Children top to bottom, `spacing` points apart (0 to 1000), aligned left. Each child is stretched to the column's width; one with a fixed width (`set_size`, a canvas) keeps it |
| `row(id, spacing, children: string)` | `NSStackView` | Children left to right, at their natural width, centred vertically. A separator in a row is as tall as the row |
| `grid(id, columns, spacing, children: string)` | `NSGridView` | Children fill rows left to right, `columns` (1 to 64) to a row; the last row is padded with empty cells. `spacing` is between rows and between columns |
| `scroll(id, child: string)` | `NSScrollView` | A vertical scroller around `child`, which is as wide as the scroll view and starts at its top |
| `group(id, title: string, child: string)` | `NSBox` | A titled box |
| `tabs(id, pages: string)` | `NSTabView` | `pages` are `tab` elements; anything else is `:bad_request`. Sends `:selected` when the user picks a tab |
| `tab(title: string, child: string)` | `NSTabViewItem` | One page; only inside `tabs`, else `:bad_request`. No id |
| `split(id, vertical: boolean, children: string)` | `NSSplitView` | Panes with thin dividers the user can drag; `vertical` puts them side by side |
| `padded(amount, child: string)` | `NSView` | `child` inset by `amount` points (0 to 100000) on every side. No id |
| `spacer()` | `NSView` | Takes the free space in a column or row before anything else does. No id |
| `separator()` | `NSBox` | A line: horizontal in a column, vertical in a row. No id |

Layout is AppKit's Auto Layout. Free space at the end of a column or row stays empty, unless a
spacer or a widget that grows takes it. Text fields, secure fields, search fields and combo boxes
grow sideways in a row. To keep a button at its natural width inside a column, put it in a row.
Labels wrap to their width instead of widening the window. Least sizes, which `set_size` can make
smaller: text area 200 × 80, list and table 200 × 120, scroll 100 × 80, slider and progress bar
160 wide. A canvas keeps its size.

### 3.8 Controls

| Function | AppKit | Events (§4) |
|----------|--------|-------------|
| `label(id, text: string)` | `NSTextField`, not editable or selectable, wraps | none |
| `button(id, text: string)` | `NSButton`, push | `:clicked` |
| `hyperlink(id, text: string, url: string)` | `NSButton`, borderless, in the link colour and underlined; a click opens `url`. Its kind is `"link"` | `:clicked` |
| `checkbox(id, text: string, checked: boolean)` | `NSButton`, switch | `:toggled`, value 0 or 1 |
| `switch(id, on: boolean)` | `NSSwitch` | `:toggled`, value 0 or 1 |
| `radio_group(id, items: string, selected)` | a column of radio `NSButton`s, 6 points apart | `:selected`, value the index, text its title |
| `text_field(id, text: string, placeholder: string)` | `NSTextField`, editable | `:changed` with the text on every edit; `:submitted` on Return |
| `secure_field(id, placeholder: string)` | `NSSecureTextField` | `:changed`, `:submitted` |
| `search_field(id, placeholder: string)` | `NSSearchField` | `:changed` (also when its cancel button empties it), `:submitted` |
| `text_area(id, text: string)` | `NSTextView` in an `NSScrollView`, plain text, with undo; the id names both | `:changed` with the text |
| `slider(id, min, max, value)` | `NSSlider`, continuous | `:changed` while it moves, value rounded to an integer |
| `stepper(id, min, max, value)` | `NSStepper`, steps of 1, does not wrap | `:changed`, value |
| `progress(id, max, value)` | `NSProgressIndicator`, bar from 0 to `max`; `value` -1 is indeterminate (animated) | none |
| `spinner(id)` | `NSProgressIndicator`, spinning | none |
| `dropdown(id, items: string, selected)` | `NSPopUpButton` | `:selected`, value and text |
| `combo_box(id, items: string, text: string)` | `NSComboBox`, does not complete | `:changed` when typed in; `:selected` when an item is picked |
| `segmented(id, items: string, selected)` | `NSSegmentedControl`, one selected | `:selected`, value and text |
| `date_picker(id, seconds, mode: atom)` | `NSDatePicker`, text field and stepper; `seconds` since 1970 UTC, in the years 1 to 9999; `mode` is `:date`, `:time` or `:date_time`, another atom is `:bad_request` | `:changed`, value in seconds |
| `color_well(id, color)` | `NSColorWell` | `:changed`, value the colour |
| `image(id, path: string)` | `NSImageView` of a file, scaled down to fit, keeping its proportions. `:not_found` when there is no such file, it is not a regular file, or it is not an image | none |
| `image_pixels(id, width, height, rgba: string)` | `NSImageView` of a bitmap: `width` × `height` × 4 bytes, rows from the top, red, green, blue and alpha, not premultiplied, sRGB | none |
| `list(id, items: string, selected)` | `NSTableView`, one column, no header, in a scroll view | `:selected`, value the row, text the item; `:activated` on a double click |
| `table(id, columns: string, rows: string)` | `NSTableView` with a header and alternating rows, in a scroll view. `columns` are the titles, as items, at most 1000. `rows` holds rows separated by `"\n"`, cells by `"\t"`; missing cells are empty, cells past the last column are dropped | `:selected` and `:activated`, text the row's first cell |
| `canvas(id, width, height)` | a view of its own, `width` × `height` points (1 to 100000), origin top left, that draws its display list (§3.11) | mouse, scroll and key events |

`slider` and `stepper` take `min` ≤ `max`, each from -10^15 to 10^15, and `value` between them.
`progress` takes `max` from 0 to 10^15 and `value` from 0 to `max`, or -1. Lists and tables
select one row at most, and their cells cannot be edited.

### 3.9 Changing Widgets

| Function | Applies to |
|----------|------------|
| `set_text(id, text: string)` | label, button, link, checkbox, text_field, secure_field, search_field, combo_box, text_area; the title of a group, window or menu item |
| `set_value(id, value)` | slider and stepper (`min` to `max`), progress (0 to `max`, -1 indeterminate), checkbox and switch (0 or 1), radio_group, dropdown, segmented, list and table (an index, -1 for none), tabs (an index; -1 only when it has no tabs), date_picker (seconds, years 1 to 9999), color_well (a colour) |
| `set_items(id, items: string)` | radio_group, dropdown, combo_box, segmented, list; for a table, its rows as in `table`. A dropdown, segmented control or radio group with items then selects 0; the others select nothing |
| `set_enabled(id, on: boolean)` | any widget, and menu items. On a container it applies to every widget inside it now; widgets added later start enabled. On a text area it sets whether it can be edited, as `set_editable` does |
| `set_visible(id, on: boolean)` | any widget: a hidden widget takes no room in a column or row. A window: hides it without closing it, or shows it and makes it key. A menu item |
| `set_tooltip(id, text: string)` | any widget, and menu items; "" removes it |
| `set_size(id, width, height)` | any widget: a fixed size in points, 0 to 100000; -1 leaves that side free (and removes a fixed size set before, a canvas's too). A window: its content size, 1 to 100000; -1 keeps that side as it is |
| `set_font(id, size, bold: boolean)` | label, button, link, checkbox, radio_group, text_field, secure_field, search_field, combo_box, text_area, dropdown, segmented, date_picker, list, table: the system font at `size` points (0 to 1000), 0 for the usual size |
| `set_color(id, color)` | label, text_field, secure_field, search_field, combo_box, text_area: the text. canvas: the background, drawn under the display list. column, row, padded and group: the background |
| `set_editable(id, on: boolean)` | text_field, secure_field, search_field, combo_box, text_area |
| `set_image(id, path: string)` | image; errors as `image` |
| `set_pixels(id, width, height, rgba: string)` | image_pixels |
| `focus(id)` | a control: it takes the keyboard in its window (a radio group: its selected button). A window: shows it and makes it key |
| `append(parent, element: string)` | column, row, split, grid (a new cell), tabs (a `tab`): adds the element at the end. scroll, group and window: replaces the content, and frees the ids of the old one |
| `remove(id)` | any widget (taken out of its parent), a window (as `close`), a timer (stops it), a menu item, an alert or panel (closes it, with no event). Frees its id and every id inside it |
| `clear(id)` | column, row, grid, split, tabs, scroll, group: removes every child |
| `draw(id, ops: string)` | canvas: replaces its display list (§3.11) and redraws |
| `click(id)` | button, link, checkbox, switch, menu item: does what a user's click does, and so sends the same event. A disabled one does nothing and sends nothing. For tests |

A command on something it does not apply to is `:wrong_kind`. "Any widget" leaves out windows,
menu items, timers, alerts and panels. `focus` also leaves out containers, spacers and separators.

### 3.10 App, Menus and Dialogs

| Function | Does |
|----------|------|
| `menu_bar(menus: string)` | Replaces the program's menus, which stand between the Edit and Window menus (§3.12), and frees the ids of the items it replaces. Each top-level entry must be a `menu`, else `:bad_request`. "" removes them |
| `context_menu(id, entries: string)` | The menu shown when the widget is right-clicked; replaces the one before and frees its ids. "" removes it |
| `alert(id, style: atom, title: string, message: string, buttons: string, window)` | An alert; `style` is `:info`, `:warning` or `:critical`, another atom is `:bad_request`. `buttons` are items, the first the default; "" gives one "OK". `window` 0 makes it app-modal, otherwise it is a sheet on that window. `apply` does not wait for it: the answer is an `:answered` event. The id is taken until then |
| `open_panel(id, title: string, extensions: string, multiple: boolean, directories: boolean)` | An open panel, shown at once; `title` is also its message. `extensions` are items (`"png\njpg"`, a leading `.` is ignored), "" for any file. `multiple` lets the user pick more than one. With `directories` it picks folders only, without it files only. Sends `:chosen` |
| `save_panel(id, title: string, name: string)` | A save panel with `name` filled in; `title` is also its message. Sends `:chosen` |
| `answer(id, button)` | Closes the open alert `id` as if its button `button` (from 0) were pressed, and sends the same `:answered` event. A button past the last is `:out_of_range`. For tests |
| `choose(id, paths: string)` | Closes the open panel `id` as if the paths (items) were chosen, and sends the same `:chosen` event; "" cancels. A save panel, or an open panel without `multiple`, takes at most one path, else `:out_of_range`. The paths are not checked. For tests |
| `timer(id, interval_ms, repeat: boolean)` | Sends `:timer` every `interval_ms` milliseconds (1 to 86400000), or once. It fires also while a menu is open, a window is resized or an alert is up. A one-shot timer frees its id after firing. `remove` stops one |
| `set_clipboard(text: string)` | Puts the text on the clipboard |
| `open_url(url: string)` | Opens the URL in the user's default application for it. `:bad_request` when it is not a URL with a scheme, `:io_error` when no application opens it |
| `beep()` | The system alert sound |
| `set_app_name(name: string)` | The name of the application menu, and in its About, Hide and Quit items. It starts as the program file's name |
| `snapshot(id, path: string)` | Writes a PNG file of a window's content, or of one widget, as it is drawn now, on the window's background colour. An empty path is `:bad_request`, a widget of no size `:out_of_range`, a file that cannot be written `:io_error`. For tests and documentation |

**Alerts.** An `:answered` event gives the button's index and title. An alert that closes without
a button answers -1 and "". While an app-modal alert is up, the user can use only the alert, but
the workers keep serving every request. A second app-modal alert waits until the first one
closes. `remove` closes an alert or panel and sends no event.

**Panels** do not block anything. When the panel closes, `:chosen` gives how many paths were
chosen (0 when cancelled) and the paths, `"\n"` between them.

**Menu entries** are joined with `concat` like elements:

| Function | Does |
|----------|------|
| `menu(title: string, entries: string)` | A submenu. Menus nest 64 deep |
| `menu_item(id, title: string, shortcut: string)` | An item that sends `:clicked`. `shortcut` is "" for none, or one character for Command and that key: `"n"` is Cmd-N, `"S"` (upper case) is Cmd-Shift-S. More than one character is `:bad_request` |
| `menu_separator()` | A line between items |

A menu item takes `set_text`, `set_enabled`, `set_visible`, `set_tooltip`, `click`, `remove` and
`get`. A new menu bar or context menu cannot reuse the ids of the one it replaces: they are alive
while it is built, so that is `:duplicate_id`. Send `menu_bar("")` (or `context_menu(id, "")`)
first, or pick other ids.

### 3.11 Drawing

A canvas draws its **display list**: drawing ops, joined with `concat` and given to `draw`, which
replaces the list. AppKit asks the canvas to redraw whenever it needs to, and the canvas draws the
background (`set_color`) and then the list again; the program does not redraw. Coordinates are
points from the canvas's top left, y downwards. A malformed op makes the whole `draw` fail and
leaves the old list in place.

| Function | Draws |
|----------|-------|
| `clear_to(color)` | Replaces every pixel of the canvas with the colour; a transparent colour makes it transparent. The wire name is `clear` |
| `fill_rect(x, y, w, h, color)` | A filled rectangle |
| `stroke_rect(x, y, w, h, line_width, color)` | A rectangle's outline |
| `fill_round_rect(x, y, w, h, radius, color)` | A filled rectangle with rounded corners; the radius is at most half the shorter side |
| `fill_oval(x, y, w, h, color)` | A filled ellipse inside the rectangle |
| `stroke_oval(x, y, w, h, line_width, color)` | An ellipse's outline |
| `line(x1, y1, x2, y2, line_width, color)` | A straight line with round ends |
| `polygon(points: string, color)` | A filled polygon of at least 3 points |
| `polyline(points: string, line_width, color)` | Connected lines through at least 2 points, with round joins and ends |
| `text(x, y, size, color, text: string)` | Text in the system font at `size` points (0 for the usual size); (x, y) is its top left |
| `pixels(x, y, w, h, src_width, src_height, rgba: string)` | A bitmap, as in `image_pixels`, scaled to the rectangle without smoothing |

`points` is `gui@points(xs)`, of a list of numbers `x0, y0, x1, y1, ...`, or `gui@point(x, y)`
for each point, joined. An odd count of numbers, or too few points, is `:bad_request`. The limits
of coordinates, sizes and line widths are in §7.

### 3.12 The Main Menu

From the start the program has the menus of a Mac application:

- **The application menu**: About, Hide (Cmd-H), Hide Others (Cmd-Option-H), Show All, Quit (Cmd-Q). About, Hide and Quit carry the program's name (`set_app_name`). Quit does not end the program: it sends `:quit` (§4), and the program decides.
- **Edit**: Undo (Cmd-Z), Redo (Cmd-Shift-Z), Cut, Copy, Paste, Select All, so text fields have the usual shortcuts.
- **Window**: Minimize (Cmd-M), Close (Cmd-W).

`menu_bar` puts the program's own menus between Edit and Window.

### 3.13 On the Wire

Needed only to send requests without `gui`.

**Fields.** A field is `<length>:<bytes>`: the length in bytes in decimal (1 to 18 digits), a
`:`, then exactly that many bytes. A number is a field holding decimal digits with an optional
leading `-`, at most 19 digits, within `int64`. A boolean is `1` or `0`. An atom is its name
without the colon. A string is its UTF-8 bytes.

**The request** is `(:gui_request, reply_to: actor_ref, id: int64, op: int64, args: string)`,
cast to the worker's registered name. The worker calls the wrapper's
`silica_gui_op(op, id, args)` and casts `(:gui_reply, raw)` to `reply_to`.

| `op` | Request | Worker | `args` | `value` | `info` | `data` |
|------|---------|--------|--------|---------|--------|--------|
| 1 | `apply` | `:dangerous_gui_worker` | one field for each command | commands that ran | on failure, one field: the failing command's position | |
| 2 | `wait_event` | `:dangerous_gui_events` | `timeout_ms` | the event's code | 8 fields: code, widget, value, x, y, key, modifiers, text (§4) | |
| 3 | `get` | `:dangerous_gui_worker` | the widget id | 0 | 10 fields: kind, text, value, enabled, visible, x, y, width, height, count (§5.1) | |
| 4 | `screen` | `:dangerous_gui_worker` | nothing | 0 | 5 fields: width, height, scale_percent, dark, dropped_events (§5.2) | |
| 5 | `clipboard` | `:dangerous_gui_worker` | nothing | 0 | | the text |
| 6 | `post_event` | `:dangerous_gui_worker` | `value`, `text` | 0 | | |

Booleans in `info` are `1` or `0`. Another `op` is `:bad_request`, and so is an `args` with fields
missing, left over or malformed. `args` over 256 MB is `:out_of_range`. Without a display every
op answers `:no_display` (§1.5).

**Commands.** A command, an element, a drawing op and a menu entry are each one field holding
fields: the name, then the arguments in the order of the `gui` function (§3.6 to §3.11). The name
is the function's name, except the element `hyperlink`, which is `link`, and the drawing op
`clear_to`, which is `clear`. The arguments are:

| Argument | On the wire |
|----------|-------------|
| `int64` (ids, sizes, indexes, colours, seconds) | a number |
| `boolean` | a boolean |
| `string`, items, `rgba` | one field of its bytes |
| `mode`, `style` | the atom's name: `date`, `time`, `date_time`; `info`, `warning`, `critical` |
| one element (`content`, `child`, `element`) | the element's own field, as it is |
| a run (`children`, `pages`, `ops`, `entries`, `menus`) | one field holding the fields of the run; "" for none |
| `points` | one field holding a number for each coordinate, `x0 y0 x1 y1 ...` |

So `gui@label(2, "Name")` is `16:5:label1:24:Name`, and `gui@set_value(7, 3)` is
`17:9:set_value1:71:3`.

**The reply.** `raw` is six fields, id, op, error, value, error_text, info, and then `data` as it
is, unframed. `id` and `op` are the request's own. `error` is the code of §6. A reply that could
not be made for want of memory is empty, which decodes as `:bad_reply`.

`error_text` of a failed `apply` is `<command> <n>: <reason>` when the command's first argument is
a number `n`, `<command>: <reason>` when it is not, and `command <position>: <reason>` when the
command's field itself is malformed.

## 4. Events

`wait_event` replies with one event. `gui@event_of(info)` gives:

```silica
{ kind: atom, widget: int64, value: int64, x: int64, y: int64, key: int64, modifiers: int64, text: string }
```

| Code | `kind` | `widget` | `value` | `x`, `y` | `key` | `text` |
|------|--------|----------|---------|----------|-------|--------|
| 1 | `:clicked` | button, link or menu item | | | | |
| 2 | `:toggled` | checkbox or switch | 0 or 1 | | | |
| 3 | `:changed` | the widget | the new value (slider, stepper, date picker, colour well) | | | the new text (text, secure and search fields, combo box, text area) |
| 4 | `:submitted` | text, secure or search field | | | | the text |
| 5 | `:selected` | radio group, dropdown, segmented, combo box, list, table or tabs | the index, -1 for none | | | the item's title; a table row's first cell; a tab's title |
| 6 | `:activated` | list or table | the row double-clicked | | | the item; the row's first cell |
| 7 | `:closed` | window, closed by the user | | | | |
| 8 | `:resized` | window, resized by the user | | content width, height | | |
| 9 | `:mouse_down` | canvas | click count | position | button: 0 left, 1 right, 2 other | |
| 10 | `:mouse_up` | canvas | | position | button | |
| 11 | `:mouse_moved` | canvas | | position | | |
| 12 | `:mouse_dragged` | canvas | | position | button | |
| 13 | `:scrolled` | canvas | vertical scroll in points (AppKit's `scrollingDeltaY`) | position | horizontal scroll in points | |
| 14 | `:key_down` | canvas with the keyboard | 1 when the key repeats | | macOS virtual key code | the characters typed |
| 15 | `:key_up` | canvas with the keyboard | | | key code | the characters |
| 16 | `:timer` | timer | how many times it has fired | | | |
| 17 | `:answered` | alert | the button's index; -1 when closed without a button | | | the button's title; "" |
| 18 | `:chosen` | open or save panel | how many paths; 0 when cancelled | | | the paths, `"\n"` between them |
| 19 | `:quit` | 0 | | | | |
| 20 | `:user` | 0 | as given to `post_event` | | | as given |

Fields an event does not use are 0 or "". Anonymous widgets (id 0) send no events.

- **`modifiers`** is, for every event, the keys held down when it was queued, added together: 1 Shift, 2 Control, 4 Option, 8 Command, 16 Caps Lock. `gui@has_shift` and the others of §5.3 read it.
- **The canvas.** A position is in points from its top left, rounded. A click on a canvas gives it the keyboard; only a canvas sends key events. It sends `:mouse_moved` whenever the pointer moves over it, also when its window is not key. A right click sends `:mouse_down` and then shows its context menu, if it has one.
- **Scrolling** sends whole points, and carries what is left over to the next event. A mouse wheel without precise scrolling counts 10 points per line.
- **`:quit`** comes from Cmd-Q and the Quit item. The application does not end.

**The queue** holds up to 10000 events. When it is full, new events are dropped and counted
(`dropped_events`, §5.2). A `:mouse_moved`, `:mouse_dragged` or `:resized` event of the same kind
and widget as the newest event in the queue replaces that event instead of joining the queue,
also when the queue is full. A slow program so does not fall behind the mouse.

## 5. Queries and Other Functions of `gui`

### 5.1 get

`gui@state_of(info)` gives:

```silica
{ kind: string, text: string, value: int64, enabled: boolean, visible: boolean, x: int64, y: int64, width: int64, height: int64, count: int64 }
```

| Field | Meaning |
|-------|---------|
| `kind` | The wire name of what made it: `"window"`, `"button"`, `"link"`, `"menu_item"`, `"timer"`, `"alert"`, `"open_panel"`, `"save_panel"` ... |
| `text` | What `set_text` sets. For a dropdown, segmented control, radio group, list, table or tabs, the selected item's title (a table's first cell, a tab's title). "" when it has none |
| `value` | What `set_value` sets: progress -1 when indeterminate, -1 for no selection. A combo box: the index of the item picked, or -1. A timer: how many times it has fired. 0 when it has none |
| `enabled` | What `set_enabled` set, on it or on a container around it |
| `visible` | A widget or menu item: not hidden by its own `set_visible`. A window: whether it is on screen. Others: true |
| `x`, `y`, `width`, `height` | Its frame in its window's content, from the top left, rounded, after layout. For a window: its position on the screen, from the top left of the screen with the menu bar, and its content size. 0 for menu items, timers, alerts and panels |
| `count` | Items (radio group, dropdown, combo box, segmented), rows (list, table), tabs (tabs), drawing ops (canvas), children (containers; a window has 1); 0 otherwise |

### 5.2 screen

`gui@screen_of(info)` gives:

```silica
{ width: int64, height: int64, scale_percent: int64, dark: boolean, dropped_events: int64 }
```

The main screen's size in points; its scale × 100 (200 on a Retina screen); whether the program's
appearance is dark; how many events the queue has dropped so far.

### 5.3 Others

| Function | Result |
|----------|--------|
| `decode(raw: string)` | The reply (§3.4). Never fails: see `id`. An error code §6 does not list gives `:bad_reply` |
| `event_of(info: string)` | §4. `kind` is `:unknown` for a code §4 does not list |
| `state_of(info: string)` | §5.1 |
| `screen_of(info: string)` | §5.2 |
| `failed_command(info: string) -> int64` | §3.3; 0 when `apply` did not fail |
| `join2(a, b)` to `join8(a, ..., h)`, of strings `-> string` | The pieces one after the other, as `concat` of them |
| `join(xs: List[string, mem(normal)]) -> string` | All the pieces of a list, for any number of commands, children, ops or entries |
| `items(xs: List[string, mem(normal)]) -> string` | Items text: the entries with `"\n"` between |
| `cells(xs: List[string, mem(normal)]) -> string` | One table row: the cells with `"\t"` between. Join rows with `items` |
| `split_lines(s: string) -> List[string, mem(normal)]` | The other way round from `items`, such as the paths of `:chosen`. A trailing `"\n"` is ignored; "" gives no entries |
| `point(x, y) -> string` | One point of a `polygon` or `polyline`; join several |
| `points(xs: List[int64, mem(normal)]) -> string` | The points from a list `x0, y0, x1, y1, ...` |
| `rgba(r, g, b, a) -> int64` | A colour from four parts, each 0 to 255 (others are clamped) |
| `rgb(r, g, b) -> int64` | An opaque colour |
| `with_alpha(color, a) -> int64` | The same colour with another alpha, 0 to 255 |
| `black()`, `white()`, `gray()`, `red()`, `green()`, `blue()`, `yellow()`, `orange()`, `purple()`, `transparent()` | Named colours: 0,0,0; 255,255,255; 128,128,128; 255,0,0; 0,128,0; 0,0,255; 255,255,0; 255,165,0; 128,0,128, all opaque; and 0, alpha 0 |
| `has_shift(modifiers) -> boolean` | Whether Shift was down; also `has_control`, `has_option`, `has_command`, `has_caps_lock` |
| `key_return()`, `key_tab()`, `key_space()`, `key_delete()`, `key_escape()`, `key_forward_delete()`, `key_home()`, `key_end()`, `key_page_up()`, `key_page_down()`, `key_left()`, `key_right()`, `key_down()`, `key_up()` | Virtual key codes for `:key_down` and `:key_up`: 36, 48, 49, 51, 53, 117, 115, 119, 116, 121, 123, 124, 125, 126. `key_delete` is the key above Return |
| `decimal(n: int64) -> string` | `n` in decimal |

## 6. Errors

| Code | `error` | Meaning |
|------|---------|---------|
| 0 | `:none` | It worked |
| 1 | `:no_display` | No window server, `SILICA_GUI_NO_DISPLAY` is set, or the wrapper could not take the main thread (§1.5) |
| 2 | `:bad_request` | Malformed: a field cut short, missing or left over, a number or boolean that is not one, an unknown op, command, element, drawing op or menu entry, an unknown atom, a string with a NUL byte or not UTF-8, an element outside a window or `append`, a misplaced `tab`, a menu bar entry that is not a `menu`, a shortcut of more than one character, too few points, a URL with no scheme, an empty snapshot path |
| 3 | `:unknown_id` | An id from 1 to 2^62 that names nothing alive |
| 4 | `:duplicate_id` | Making something with an id that is alive |
| 5 | `:wrong_kind` | The command does not apply to that kind of thing, such as `set_value` on a label |
| 6 | `:out_of_range` | An id, index, size, value or count outside its limits (§3.2, §7) |
| 7 | `:io_error` | A snapshot could not be written; no application opens a URL |
| 8 | `:timeout` | `wait_event`: no event within the time |
| 9 | `:out_of_memory` | No memory for it |
| 10 | `:not_found` | An image file that does not exist, is not a regular file, or is not an image |
| | `:bad_reply` | `decode` was given something that is not a reply, or an error code this table does not list |

A reply that could not be made for want of memory is an empty `raw`, which decodes as `:bad_reply`.

## 7. Limits

Outside these, a command is `:out_of_range`.

| What | Limit |
|------|-------|
| Ids | 1 to 2^62; 0 for anonymous where something is made (§3.2) |
| Window content and canvas size | 1 to 100000 points |
| `set_size`, `set_min_size`, `padded` | 0 to 100000 points; -1 in `set_size` |
| Spacing | 0 to 1000 |
| Font size (`set_font`, `text`) | 0 to 1000 |
| Grid columns | 1 to 64 |
| Table columns | 1000 |
| Items, rows, buttons, extensions, paths | 100000 entries |
| Slider and stepper `min`, `max`; progress `max` | -10^15 to 10^15; 0 to 10^15 |
| Date picker seconds | -62135596800 to 253402300799 (the years 1 to 9999) |
| Drawing coordinates | -10^9 to 10^9 points |
| Drawing widths and heights | 0 to 10^9 points |
| Line width, corner radius | 0 to 100000 points |
| A bitmap | each side at least 1, `width` × `height` at most 268435456 (16384 × 16384), and exactly `width` × `height` × 4 bytes |
| Nesting of elements, of menus | 64 deep |
| Timer interval | 1 to 86400000 ms |
| `wait_event` timeout | -1 to 4611686018427 ms |
| The event queue | 10000 events |
| A request | 256 MB (the runtime's own limit may be lower) |

## 8. A Complete Program

A window with a counter and two buttons. It exits with 2 (`:ok`) when the user presses Quit,
closes the window or chooses Quit from the menu.

```silica
module dangerous_counter;

use gui;
use dangerous_gui;

fn finish(code: int64) -> boolean {
    sequence proc[concurrency]
        r: boolean <- cast_exit(code)
    produces
        pure r
    end
}

// Window 1 holds label 2 and buttons 3 and 4. The column and row need no ids.
fn interface() -> string {
    gui@window(1, "Counter", 320, 120,
        gui@padded(20, gui@column(0, 12, concat(
            gui@label(2, "0"),
            gui@row(0, 8, concat(gui@button(3, "Add one"), gui@button(4, "Quit")))))))
}

// Request 1 is every apply; request 2 every wait_event.
fn on_click(widget: int64, me: actor_ref, count: int64) -> int64 {
    case widget of {
        3 -> {
            _: boolean <- gui@apply(me, 1, gui@set_text(2, gui@decimal(count + 1)));
            count + 1
        };
        _: int64 -> {
            _: boolean <- finish(2);
            count
        }
    }
}

fn on_event(e: { kind: atom, widget: int64, value: int64, x: int64, y: int64, key: int64, modifiers: int64, text: string }, me: actor_ref, count: int64) -> int64 {
    case e.kind of {
        :clicked -> on_click(e.widget, me, count);
        :closed -> {
            _: boolean <- finish(2);
            count
        };
        :quit -> {
            _: boolean <- finish(2);
            count
        };
        _: atom -> {
            _: boolean <- gui@wait_event(me, 2, -1);
            count
        }
    }
}

fn on_reply(r: { id: int64, op: atom, ok: boolean, error: atom, value: int64, error_text: string, info: string, data: string }, me: actor_ref, count: int64) -> int64 {
    case r.ok of {
        false -> {
            _: boolean <- finish(1);
            count
        };
        true -> case r.id of {
            2 -> on_event(gui@event_of(r.info), me, count);
            _: int64 -> {
                _: boolean <- gui@wait_event(me, 2, -1);
                count
            }
        }
    }
}

fn client(msg: (:gui_reply, string), count: int64) -> (:no_reply, int64) {
    case msg of {
        (:gui_reply, raw: string) -> {
            sequence proc[transport, concurrency]
                me: actor_ref <- self();
                rc: (:ok, string) | (:rejected, atom) <- recreate(raw, { max_bytes: 1048576 });
                next: int64 <- case rc of {
                    (:ok, text: string) -> on_reply(gui@decode(text), me, count);
                    (:rejected, _why: atom) -> {
                        _: boolean <- finish(1);
                        count
                    }
                }
            produces
                pure (:no_reply, next)
            end
        }
    }
}

// A program that spawns dangerous workers needs a failure reporter, registered first, and a
// region_dump_limit.
fn reporter(report: string, st: int64) -> (:no_reply, int64) {
    sequence proc[device_io, concurrency]
        _: atom <- println_stderr(report);
        _: boolean <- cast_exit(1)
    produces
        pure (:no_reply, st)
    end
}

fn region_dump_limit() -> int64 {
    0
}

fn main() -> int64 {
    sequence proc[concurrency, device_io]
        rep: actor_ref <- spawn(0, reporter, stack_policy(0, :release_on_return), state_policy(:keep_state_area));
        _: atom <- register_failure_reporter(rep);
        _w: dangerous_actor_ref <- spawn_dangerous_registered(0, dangerous_gui@worker, :dangerous_gui_worker, stack_policy(0, :release_on_return), state_policy(:keep_state_area));
        _e: dangerous_actor_ref <- spawn_dangerous_registered(0, dangerous_gui@worker, :dangerous_gui_events, stack_policy(0, :release_on_return), state_policy(:keep_state_area));
        me: actor_ref <- spawn(0, client, stack_policy(0, :release_on_return), state_policy(:keep_state_area));
        _: boolean <- gui@apply(me, 1, interface());
        code: int64 <- wait_for_exit()
    produces
        pure code
    end
}
```

The reply to each `apply` asks for the next event. A click on button 3 changes the label, with
another `apply`; a click on button 4, closing the window or Quit ends the program. Any other
event, such as `:resized`, just asks for the next one. Without a display the first `apply`
answers `:no_display`, and the program exits with 1. The failure reporter and
`region_dump_limit` are required of any program that spawns dangerous workers (E2236, E2090).

The examples in the repository are longer: [`examples/hello`](examples/hello) (a text field, a
button and a counter, commented as a tutorial), [`examples/gallery`](examples/gallery) (every
kind of widget in six tabs, with the last event shown; menus, context menus, an alert, open and
save panels, a timer and a link), [`examples/paint`](examples/paint) (a canvas drawn on with the
mouse, Undo and Clear, key shortcuts) and [`examples/todo`](examples/todo) (a list, a text field,
a search filter, a menu with a shortcut and a confirming alert). Each also takes `--self-test`
(`silica run . -- --self-test`): it then drives its own window with `click`, `set_value`,
`answer`, `choose` and `post_event`, checks the result with `get` and exits 2 within seconds,
with nobody there to click.

## 9. Known Limitations

- **macOS only**, on Apple silicon, with a window server. Over plain SSH, or in a session that is not logged in, every request is `:no_display`.
- **The constructor takes over the main thread of any program that links the wrapper** (every program that uses `dangerous_gui`), whether or not it opens a window (§1.5). The Silica program then runs on another thread, with a 256 MB stack, and the process ends with `exit` when `main` returns. Other C code in the same program that needs the main thread (another extension on AppKit, for one) will not get it.
- **One user interface per process.** All workers share it; there is no second application or second menu bar.
- Closing the last window does not end the program, and Cmd-Q only sends `:quit`. The program decides when to end.
- A new menu bar or context menu cannot reuse the ids of the one it replaces (§3.10).
- `modifiers` are read when the event is queued, not taken from AppKit's event.
- Lists and tables select one row at most; their cells cannot be edited, and a table cannot be sorted.
- There is no tree view, no rich text, no drag and drop, no custom cursors, no toolbars and no full-screen control yet. Text is the system font only.
- The canvas redraws its whole display list each time AppKit asks; a list of many thousands of ops redraws slowly. There is no partial update.
- Commands change widgets without sending events; a program that needs to know of a change it made itself keeps it in its own state.

## 10. Anti-Patterns

| Must not | Instead |
|----------|---------|
| Use `raw` before `recreate` | Re-create it in the handler that receives it (§3.4) |
| Send one `apply` per widget while building a window | Build the window in one `apply` |
| Send `wait_event` to `:dangerous_gui_worker` | `gui@wait_event` sends it to `:dangerous_gui_events` |
| Send another `wait_event` before the last one answered | One at a time: send the next one after each event |
| Reuse an id before what it named is removed | Remove it first, or pick another |
| Send a new `menu_bar` with the ids of the old one | Send `menu_bar("")` first, or use new ids |
| Redraw a canvas on every `:mouse_moved` with a growing list | Keep the list short; merge what is done into `pixels` |
| Poll a widget with `get` to notice a user's change | Wait for its event |

## 11. Versions

| Version | Change |
|---------|--------|
| 0.1.0 | First release |
