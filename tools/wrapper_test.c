/* Tests of the C wrapper on its own, for what Silica cannot show: built with AddressSanitizer and
   UndefinedBehaviorSanitizer and run by tools/wrapper_test.sh, in a new folder. The wrapper's
   constructor takes the main thread over and runs this main on a thread of its own, exactly as it
   runs a Silica program's. Windows appear on the screen for a moment.

   It makes a window with every element, reads every one back with get, changes them and reads
   them again, makes every kind of event (clicks, typing, mouse, keys, timers, dialogs), goes
   through every error, and ends with damaged requests: every one must be answered, the process
   must live, and nothing may be left behind. */
#include SILICA_GUI_C
#include <sys/stat.h>

typedef struct {
    int64_t error, value;
    char text[4096];
    char f[16][2048];   /* info, split into fields */
    int fields;
    char data[4096];
    size_t len;
} answer;

static int failures, checks;
static uint32_t seed = 12345;
static uint32_t dice(uint32_t n) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % n; }

static void check(int ok, const char *what) {
    checks++;
    if (!ok) { failures++; printf("FAIL %s\n", what); fflush(stdout); }
}

/* ---- requests: a stack of buffers, each closed into the one below as a field ---- */

static buffer stack[256];
static int top;

static void open_(const char *name) {
    top++;
    clear(&stack[top]);
    if (name) put_field(&stack[top], name, strlen(name));
}
static void close_(void) { put_field(&stack[top - 1], stack[top].at, stack[top].len); top--; }
static void I(int64_t v) { put_int(&stack[top], v); }
static void T(const char *s) { put_field(&stack[top], s, strlen(s)); }
static void Y(const void *p, size_t n) { put_field(&stack[top], p, n); }
static void raw(const char *s) { put(&stack[top], s, strlen(s)); }

static answer parse(silica_gui_bytes r, int64_t op) {
    answer a;
    span in, f;
    int64_t id, o;
    memset(&a, 0, sizeof a);
    a.error = -1;
    if (r.text_ptr == 0) { check(0, "a reply"); return a; }
    in = (span){ (const char *)r.text_ptr, r.text_len };
    if (!take_int(&in, &id) || !take_int(&in, &o) || id != 77 || o != op) { check(0, "the reply's header"); free((void *)r.text_ptr); return a; }
    take_int(&in, &a.error);
    take_int(&in, &a.value);
    take(&in, &f); snprintf(a.text, sizeof a.text, "%.*s", (int)f.len, f.at);
    if (take(&in, &f)) {
        span info = f;
        while (info.len > 0 && a.fields < 16) {
            span g;
            if (!take(&info, &g)) break;
            snprintf(a.f[a.fields++], sizeof a.f[0], "%.*s", (int)g.len, g.at);
        }
    }
    a.len = in.len;
    snprintf(a.data, sizeof a.data, "%.*s", (int)in.len, in.at);
    free((void *)r.text_ptr);
    return a;
}

/* Sends stack[0] as the args of op, and empties it. */
static answer go(int64_t op) {
    answer a;
    op_state *saved = S;
    a = parse(silica_gui_op(op, 77, (const uint8_t *)stack[0].at, stack[0].len), op);
    S = saved;
    clear(&stack[0]);
    top = 0;
    return a;
}

static answer apply(void) { return go(OP_APPLY); }
static answer get(int64_t id) { I(id); return go(OP_GET); }
static answer wait_ev(int64_t ms) { I(ms); return go(OP_WAIT_EVENT); }

static void is(answer a, int error, const char *what) {
    check(a.error == error, what);
    if (a.error != error) printf("     got error %lld: %s\n", (long long)a.error, a.text);
}

static int64_t num(const char *s) { return strtoll(s, 0, 10); }

/* One-command helpers. */
static answer cmd_i(const char *name, int64_t id) { open_(name); I(id); close_(); return apply(); }
static answer cmd_ii(const char *name, int64_t id, int64_t v) { open_(name); I(id); I(v); close_(); return apply(); }
static answer cmd_iii(const char *name, int64_t id, int64_t a, int64_t b) { open_(name); I(id); I(a); I(b); close_(); return apply(); }
static answer cmd_is(const char *name, int64_t id, const char *s) { open_(name); I(id); T(s); close_(); return apply(); }

static void on_main(void (^b)(void)) {
    dispatch_sync(dispatch_get_main_queue(), ^{
        void *pool = objc_autoreleasePoolPush();
        int quiet = g_quiet;
        g_quiet = 0;
        b();
        g_quiet = quiet;
        objc_autoreleasePoolPop(pool);
    });
}

static rec *record(int64_t id) {
    __block rec *r;
    on_main(^{ r = find_id(id); });
    return r;
}

static size_t live_ids(void) {
    __block size_t n;
    on_main(^{ n = g_ids.used; });
    return n;
}

/* Empties the queue; returns how many events were in it. */
static int drain(void) {
    int n = 0;
    while (wait_ev(0).error == E_NONE) n++;
    return n;
}

/* The next event, which must be kind about widget. */
static answer expect(int kind, int64_t widget, const char *what) {
    answer a = wait_ev(2000);
    char why[256];
    snprintf(why, sizeof why, "%s: event kind %d about %lld", what, kind, (long long)widget);
    check(a.error == 0 && a.fields == 8 && num(a.f[0]) == kind && num(a.f[1]) == widget, why);
    if (!(a.error == 0 && a.fields == 8 && num(a.f[0]) == kind && num(a.f[1]) == widget))
        printf("     got error %lld (%s), kind %s, widget %s\n", (long long)a.error, a.text, a.f[0], a.f[1]);
    return a;
}

static void no_event(const char *what) {
    answer a = wait_ev(0);
    check(a.error == E_TIMEOUT, what);
    if (a.error != E_TIMEOUT) printf("     got event kind %s about %s\n", a.f[0], a.f[1]);
}

static void close_window(int64_t id) { is(cmd_i("close", id), 0, "close"); }

/* ---- the window with every element ---- */

static void el_text(const char *name, int64_t id, const char *s) { open_(name); I(id); T(s); close_(); }
static void el_choice(const char *name, int64_t id, const char *items, int64_t sel) { open_(name); I(id); T(items); I(sel); close_(); }

static void every_element_window(void) {
    unsigned char px[16] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 128 };
    open_("window"); I(1); T("Every element"); I(640); I(560);
      open_("tabs"); I(2);
        open_(0);
          open_("tab"); T("Controls");
            open_("scroll"); I(40);
              open_("padded"); I(20);
                open_("column"); I(3); I(8);
                  open_(0);
                    el_text("label", 10, "A label that is long enough to wrap when the window is narrow, as labels should.");
                    el_text("button", 11, "Push");
                    open_("checkbox"); I(12); T("Check"); I(0); close_();
                    open_("switch"); I(13); I(1); close_();
                    el_choice("radio_group", 14, "a\nb\nc\n", 1);
                    open_("text_field"); I(15); T("hello"); T("placeholder"); close_();
                    el_text("secure_field", 16, "password");
                    el_text("search_field", 17, "search");
                    open_("slider"); I(18); I(0); I(100); I(50); close_();
                    open_("stepper"); I(19); I(0); I(10); I(3); close_();
                    open_("progress"); I(20); I(100); I(30); close_();
                    open_("spinner"); I(21); close_();
                    el_choice("dropdown", 22, "x\ny\nz", 0);
                    open_("combo_box"); I(23); T("p\nq"); T("p"); close_();
                    el_choice("segmented", 24, "one\ntwo", 0);
                    open_("date_picker"); I(25); I(86400); T("date_time"); close_();
                    open_("color_well"); I(26); I(0xff0000ff); close_();
                    open_("link"); I(27); T("A link"); T("https://example.com/"); close_();
                    open_("separator"); close_();
                    open_("row"); I(28); I(6);
                      open_(0);
                        el_text("button", 29, "Left");
                        open_("spacer"); close_();
                        open_("separator"); close_();
                        el_text("button", 30, "Right");
                      close_();
                    close_();
                  close_();
                close_();
              close_();
            close_();
          close_();
          open_("tab"); T("More");
            open_("column"); I(9); I(10);
              open_(0);
                open_("split"); I(4); I(1);
                  open_(0);
                    el_choice("list", 31, "one\ntwo\nthree", -1);
                    open_("table"); I(32); T("Name\tSize"); T("a\t1\nb\t2\nc"); close_();
                  close_();
                close_();
                open_("padded"); I(10);
                  open_("group"); I(5); T("Group");
                    el_text("text_area", 33, "Some text\nover two lines");
                  close_();
                close_();
                open_("grid"); I(6); I(2); I(4);
                  open_(0);
                    el_text("label", 34, "g1"); el_text("label", 35, "g2"); el_text("label", 36, "g3");
                  close_();
                close_();
                open_("scroll"); I(7);
                  open_("column"); I(8); I(0); open_(0); el_text("label", 37, "scrolled"); close_(); close_();
                close_();
                open_("canvas"); I(38); I(200); I(100); close_();
                open_("image_pixels"); I(39); I(2); I(2); Y(px, 16); close_();
              close_();
            close_();
          close_();
        close_();
      close_();
    close_();
}

static const struct { int64_t id; const char *kind; } kinds[] = {
    { 1, "window" }, { 2, "tabs" }, { 3, "column" }, { 4, "split" }, { 5, "group" }, { 6, "grid" }, { 7, "scroll" },
    { 8, "column" }, { 9, "column" }, { 10, "label" }, { 11, "button" }, { 12, "checkbox" }, { 13, "switch" },
    { 14, "radio_group" }, { 15, "text_field" }, { 16, "secure_field" }, { 17, "search_field" }, { 18, "slider" },
    { 19, "stepper" }, { 20, "progress" }, { 21, "spinner" }, { 22, "dropdown" }, { 23, "combo_box" },
    { 24, "segmented" }, { 25, "date_picker" }, { 26, "color_well" }, { 27, "link" }, { 28, "row" }, { 29, "button" },
    { 30, "button" }, { 31, "list" }, { 32, "table" }, { 33, "text_area" }, { 34, "label" }, { 37, "label" },
    { 38, "canvas" }, { 39, "image_pixels" }, { 40, "scroll" },
};

static void test_get_set(void) {
    answer a;
    size_t i;
    char why[128];
    for (i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
        a = get(kinds[i].id);
        snprintf(why, sizeof why, "get %lld is a %s", (long long)kinds[i].id, kinds[i].kind);
        check(a.error == 0 && a.fields == 10 && strcmp(a.f[0], kinds[i].kind) == 0, why);
        if (a.error) printf("     %s\n", a.text);
    }
    a = get(1); check(num(a.f[7]) == 640 && num(a.f[8]) >= 560 && num(a.f[4]) == 1 && strcmp(a.f[1], "Every element") == 0, "the window's size, title and visibility");
    a = get(2); check(num(a.f[9]) == 2 && num(a.f[2]) == 0 && strcmp(a.f[1], "Controls") == 0, "tabs: 2 pages, the first selected");
    a = get(3); check(num(a.f[9]) == 20, "the column has 20 children");
    a = get(11); check(strcmp(a.f[1], "Push") == 0 && num(a.f[3]) == 1 && num(a.f[7]) > 20 && num(a.f[8]) > 10, "button text, enabled, size");
    a = get(10); check(num(a.f[7]) <= 640, "a long label does not widen the window");
    { int64_t cw = num(get(3).f[7]);
      check(cw > 500 && llabs(num(get(11).f[7]) - cw) <= 6 && llabs(num(get(10).f[7]) - cw) <= 6 && llabs(num(get(28).f[7]) - cw) <= 6 &&
            llabs(num(get(2).f[7]) - 654) <= 20, "a column's children fill its width (to within their alignment insets)");
      check(num(get(38).f[7]) == 200, "a canvas keeps its fixed width in a column"); }
    if (getenv("GUI_DEBUG")) { for (i = 0; i < sizeof kinds / sizeof kinds[0]; i++) { a = get(kinds[i].id); printf("  %lld %s x=%s y=%s w=%s h=%s\n", (long long)kinds[i].id, a.f[0], a.f[5], a.f[6], a.f[7], a.f[8]); } }
    a = get(15); check(strcmp(a.f[1], "hello") == 0, "text field text");
    a = get(13); check(num(a.f[2]) == 1, "switch on");
    a = get(14); check(num(a.f[2]) == 1 && num(a.f[9]) == 3 && strcmp(a.f[1], "b") == 0, "radio: 3 items, b selected (trailing newline ignored)");
    a = get(18); check(num(a.f[2]) == 50, "slider value");
    a = get(20); check(num(a.f[2]) == 30, "progress value");
    a = get(22); check(num(a.f[2]) == 0 && num(a.f[9]) == 3, "dropdown");
    a = get(25); check(num(a.f[2]) == 86400, "date value");
    a = get(26); check(num(a.f[2]) == 0xff0000ff, "colour value");
    a = get(31); check(num(a.f[2]) == -1 && num(a.f[9]) == 3, "list: none selected, 3 rows");
    a = get(32); check(num(a.f[9]) == 3, "table: 3 rows");
    a = get(33); check(strcmp(a.f[1], "Some text\nover two lines") == 0, "text area text");
    a = get(38); check(num(a.f[7]) == 200 && num(a.f[8]) == 100, "canvas size");
    a = get(6); check(num(a.f[9]) == 3, "grid: 3 cells");

    /* set_text on everything that has text */
    { static const int64_t ids[] = { 10, 11, 12, 15, 16, 17, 23, 27, 5, 1, 33 };
      for (i = 0; i < sizeof ids / sizeof ids[0]; i++) {
          snprintf(why, sizeof why, "set_text %lld", (long long)ids[i]);
          is(cmd_is("set_text", ids[i], "Ünïcødé ✓"), 0, why);
          a = get(ids[i]);
          check(strcmp(a.f[1], "Ünïcødé ✓") == 0, why);
      } }
    is(cmd_is("set_text", 18, "x"), E_WRONG_KIND, "set_text on a slider");

    /* set_value round trips */
    { static const struct { int64_t id, v; } sv[] = {
          { 18, 75 }, { 19, 9 }, { 20, 100 }, { 20, -1 }, { 12, 1 }, { 13, 0 }, { 14, 2 }, { 14, -1 }, { 22, 2 }, { 24, 1 },
          { 24, -1 }, { 31, 2 }, { 32, 0 }, { 2, 1 }, { 2, 0 }, { 25, 1700000000 }, { 26, 0x00ff00ff } };
      for (i = 0; i < sizeof sv / sizeof sv[0]; i++) {
          snprintf(why, sizeof why, "set_value %lld = %lld", (long long)sv[i].id, (long long)sv[i].v);
          is(cmd_ii("set_value", sv[i].id, sv[i].v), 0, why);
          a = get(sv[i].id);
          check(num(a.f[2]) == sv[i].v, why);
          if (num(a.f[2]) != sv[i].v) printf("     got %s\n", a.f[2]);
      } }
    no_event("programmatic changes send no events");
    is(cmd_ii("set_value", 18, 101), E_OUT_OF_RANGE, "slider past max");
    is(cmd_ii("set_value", 14, 3), E_OUT_OF_RANGE, "radio past its items");
    is(cmd_ii("set_value", 12, 2), E_OUT_OF_RANGE, "checkbox 2");
    is(cmd_ii("set_value", 26, -5), E_OUT_OF_RANGE, "colour below 0");
    is(cmd_ii("set_value", 2, 5), E_OUT_OF_RANGE, "tab 5 of 2");
    is(cmd_ii("set_value", 10, 1), E_WRONG_KIND, "set_value on a label");

    /* set_items */
    is(cmd_is("set_items", 22, "q\nq\nr\n"), 0, "dropdown items, duplicates kept");
    a = get(22); check(num(a.f[9]) == 3 && num(a.f[2]) == 0, "dropdown: 3 items, the first selected");
    is(cmd_is("set_items", 14, ""), 0, "radio: no items");
    a = get(14); check(num(a.f[9]) == 0 && num(a.f[2]) == -1, "radio: none");
    is(cmd_is("set_items", 14, "d\ne"), 0, "radio items");
    a = get(14); check(num(a.f[9]) == 2 && num(a.f[2]) == 0, "radio: 2, the first selected");
    is(cmd_is("set_items", 24, "s\nt\nu"), 0, "segmented items");
    a = get(24); check(num(a.f[9]) == 3 && num(a.f[2]) == 0, "segmented: 3");
    is(cmd_is("set_items", 23, "m\nn\no\np"), 0, "combo items");
    a = get(23); check(num(a.f[9]) == 4, "combo: 4");
    is(cmd_is("set_items", 31, "x\ny"), 0, "list items");
    a = get(31); check(num(a.f[9]) == 2 && num(a.f[2]) == -1, "list: 2, none");
    is(cmd_is("set_items", 32, "1\t2\t3\n4"), 0, "table rows (extra cells ignored)");
    a = get(32); check(num(a.f[9]) == 2, "table: 2 rows");
    is(cmd_is("set_items", 11, "a"), E_WRONG_KIND, "set_items on a button");

    /* enabled, visible, tooltip, size, font, colour, editable */
    is(cmd_ii("set_enabled", 11, 0), 0, "disable");
    a = get(11); check(num(a.f[3]) == 0, "disabled");
    is(cmd_i("click", 11), 0, "click a disabled button");
    no_event("a disabled button sends nothing");
    is(cmd_ii("set_enabled", 11, 1), 0, "enable");
    is(cmd_ii("set_enabled", 28, 0), 0, "disable a row (all inside it)");
    a = get(29); check(num(a.f[3]) == 0, "a button in a disabled row is disabled");
    is(cmd_ii("set_enabled", 28, 1), 0, "enable a row");
    is(cmd_ii("set_visible", 29, 0), 0, "hide");
    a = get(29); check(num(a.f[4]) == 0, "hidden");
    is(cmd_ii("set_visible", 29, 1), 0, "show");
    is(cmd_is("set_tooltip", 11, "tip"), 0, "tooltip");
    is(cmd_is("set_tooltip", 11, ""), 0, "no tooltip");
    is(cmd_iii("set_size", 11, 150, -1), 0, "set_size");
    a = get(11); check(num(a.f[7]) == 150, "the button is 150 wide");
    is(cmd_iii("set_size", 11, -1, -1), 0, "set_size free again");
    is(cmd_iii("set_size", 11, 100001, 0), E_OUT_OF_RANGE, "set_size too big");
    is(cmd_iii("set_size", 1, 700, 500), 0, "window content size");
    a = get(1); check(num(a.f[7]) == 700, "the window is 700 wide");
    no_event("set_size on a window sends no :resized");
    is(cmd_iii("set_size", 38, 300, 120), 0, "canvas size");
    a = get(38); check(num(a.f[7]) == 300 && num(a.f[8]) == 120, "the canvas is 300 x 120");
    is(cmd_iii("set_font", 10, 18, 1), 0, "font of a label");
    is(cmd_iii("set_font", 33, 0, 0), 0, "font of a text area");
    is(cmd_iii("set_font", 14, 14, 0), 0, "font of radio buttons");
    is(cmd_iii("set_font", 27, 15, 1), 0, "font of a link");
    is(cmd_iii("set_font", 10, 1001, 0), E_OUT_OF_RANGE, "font size 1001");
    is(cmd_iii("set_font", 38, 12, 0), E_WRONG_KIND, "font of a canvas");
    is(cmd_ii("set_color", 10, 0x336699ff), 0, "label colour");
    is(cmd_ii("set_color", 3, 0xeeeeeeff), 0, "column background");
    is(cmd_ii("set_color", 5, 0xddeeffff), 0, "group background");
    is(cmd_ii("set_color", 38, 0xffffffff), 0, "canvas background");
    is(cmd_ii("set_color", 11, 0), E_WRONG_KIND, "button colour");
    is(cmd_ii("set_editable", 15, 0), 0, "text field not editable");
    is(cmd_ii("set_editable", 33, 1), 0, "text area editable");
    is(cmd_ii("set_editable", 10, 1), E_WRONG_KIND, "label editable");
    is(cmd_i("focus", 15), 0, "focus");
    is(cmd_i("focus", 3), E_WRONG_KIND, "focus a column");
    is(cmd_i("center", 1), 0, "center");
    is(cmd_iii("set_min_size", 1, 300, 200), 0, "min size");
    is(cmd_ii("set_resizable", 1, 0), 0, "not resizable");
    is(cmd_ii("set_resizable", 1, 1), 0, "resizable");
    is(cmd_i("center", 11), E_WRONG_KIND, "center a button");
    { unsigned char px[4 * 6];
      memset(px, 200, sizeof px);
      open_("set_pixels"); I(39); I(3); I(2); Y(px, sizeof px); close_(); is(apply(), 0, "set_pixels");
      open_("set_pixels"); I(39); I(3); I(3); Y(px, sizeof px); close_(); is(apply(), E_OUT_OF_RANGE, "set_pixels with too few bytes");
      open_("set_pixels"); I(39); I(0); I(0); Y("", 0); close_(); is(apply(), E_OUT_OF_RANGE, "set_pixels of nothing"); }
}

static void test_clicks(void) {
    answer a;
    int opened = g_urls_opened;
    drain();
    is(cmd_i("click", 11), 0, "click a button");
    expect(EV_CLICKED, 11, "a click");
    is(cmd_i("click", 12), 0, "click a checkbox");
    a = expect(EV_TOGGLED, 12, "a checkbox toggles"); check(num(a.f[2]) == 0, "the checkbox is off (it was set on)");
    is(cmd_i("click", 13), 0, "click a switch");
    a = expect(EV_TOGGLED, 13, "a switch toggles"); check(num(a.f[2]) == 1, "the switch is on");
    is(cmd_i("click", 27), 0, "click a link");
    expect(EV_CLICKED, 27, "a link click");
    check(g_urls_opened == opened + 1, "the link opened its URL");
    is(cmd_i("click", 18), E_WRONG_KIND, "click a slider");
    a = wait_ev(0); check(a.error == E_TIMEOUT && strstr(a.text, "no event") != 0, "an empty queue times out");
}

/* Events a user makes, made on the main thread as AppKit would. */
static void test_user_events(void) {
    answer a;
    rec *tf = record(15), *ta = record(33), *sl = record(18), *dd = record(22), *sg = record(24), *rg = record(14),
        *li = record(31), *tb = record(32), *cb = record(23), *dp = record(25), *cw = record(26), *cv = record(38), *se = record(17), *tbs = record(2);
    drain();
    cmd_ii("set_editable", 15, 1);
    /* typing in a text field, then Return */
    on_main(^{
        id w = SEND(id)(tf->view, SEL_("window")), fe;
        SEND(_Bool, id)(w, SEL_("makeFirstResponder:"), tf->view);
        fe = SEND(id)(w, SEL_("firstResponder"));
        SEND(void, id)(fe, SEL_("selectAll:"), nil);
        SEND(void, id)(fe, SEL_("insertText:"), ns("typed"));
        SEND(void, SEL)(fe, SEL_("doCommandBySelector:"), SEL_("insertNewline:"));
    });
    a = expect(EV_CHANGED, 15, "typing"); check(strcmp(a.f[7], "typed") == 0, "the typed text");
    a = expect(EV_SUBMITTED, 15, "Return"); check(strcmp(a.f[7], "typed") == 0, "the submitted text");
    /* a search field, and its cancel (the action with the same text sends nothing) */
    on_main(^{
        id w = SEND(id)(se->view, SEL_("window")), fe;
        SEND(_Bool, id)(w, SEL_("makeFirstResponder:"), se->view);
        fe = SEND(id)(w, SEL_("firstResponder"));
        SEND(void, id)(fe, SEL_("insertText:"), ns("s"));
        SEND(void, id)(se->view, SEL_("setStringValue:"), ns(""));
        t_act(g_target, SEL_("act:"), se->view);
        t_act(g_target, SEL_("act:"), se->view);
    });
    expect(EV_CHANGED, 17, "typing in a search field");
    a = expect(EV_CHANGED, 17, "clearing a search field"); check(strcmp(a.f[7], "") == 0, "cleared");
    no_event("the same search text again sends nothing");
    /* a text area */
    on_main(^{ SEND(void, id)(ta->inner, SEL_("insertText:"), ns("!")); });
    a = expect(EV_CHANGED, 33, "typing in a text area"); check(strstr(a.f[7], "!") != 0, "the text area's text");
    /* controls moved by the user */
    on_main(^{
        SEND(void, double)(sl->view, SEL_("setDoubleValue:"), 33.4);
        t_act(g_target, SEL_("act:"), sl->view);
        SEND(void, long)(dd->view, SEL_("selectItemAtIndex:"), 1L);
        t_act(g_target, SEL_("act:"), dd->view);
        SEND(void, long)(sg->view, SEL_("setSelectedSegment:"), 2L);
        t_act(g_target, SEL_("act:"), sg->view);
        SEND(void, id)(at_index(SEND(id)(rg->body, SEL_("arrangedSubviews")), 1), SEL_("performClick:"), nil);
        table_select(li->inner, 1);
        table_select(tb->inner, 0);
        SEND(void, long)(cb->view, SEL_("selectItemAtIndex:"), 2L);
        SEND(void, id)(dp->view, SEL_("setDateValue:"), date_of(1000));
        t_act(g_target, SEL_("act:"), dp->view);
        SEND(void, id)(cw->view, SEL_("setColor:"), color_of(0x0000ffff));
        t_act(g_target, SEL_("act:"), cw->view);
        SEND(void, long)(tbs->body, SEL_("selectTabViewItemAtIndex:"), 1L);
    });
    a = expect(EV_CHANGED, 18, "slider"); check(num(a.f[2]) == 33, "slider value rounded");
    a = expect(EV_SELECTED, 22, "dropdown"); check(num(a.f[2]) == 1 && strcmp(a.f[7], "q") == 0, "dropdown index and title");
    a = expect(EV_SELECTED, 24, "segmented"); check(num(a.f[2]) == 2 && strcmp(a.f[7], "u") == 0, "segment index and label");
    a = expect(EV_SELECTED, 14, "radio"); check(num(a.f[2]) == 1 && strcmp(a.f[7], "e") == 0, "radio index and title");
    a = expect(EV_SELECTED, 31, "list"); check(num(a.f[2]) == 1 && strcmp(a.f[7], "y") == 0, "list row and text");
    a = expect(EV_SELECTED, 32, "table"); check(num(a.f[2]) == 0 && strcmp(a.f[7], "1") == 0, "table row and first cell");
    a = expect(EV_SELECTED, 23, "combo box"); check(num(a.f[2]) == 2 && strcmp(a.f[7], "o") == 0, "combo index and text");
    a = expect(EV_CHANGED, 25, "date"); check(num(a.f[2]) == 1000, "date seconds");
    a = expect(EV_CHANGED, 26, "colour"); check(num(a.f[2]) == 0x0000ffff, "colour value");
    a = expect(EV_SELECTED, 2, "tabs"); check(num(a.f[2]) == 1 && strcmp(a.f[7], "More") == 0, "tab index and label");
    a = get(14); check(num(a.f[2]) == 1, "the radio group knows the user's choice");

    /* the canvas: mouse, keys, scrolling */
    drain();   /* Auto Layout may have resized the window: a real :resized */
    on_main(^{
        id w = SEND(id)(cv->view, SEL_("window"));
        CGPoint p = SEND(CGPoint, CGPoint, id)(cv->view, SEL_("convertPoint:toView:"), CGPointMake(30, 20), nil);
        long number = SEND(long)(w, SEL_("windowNumber"));
        int i;
        static const unsigned long types[] = { 1 /* left down */, 6 /* left dragged */, 6, 2 /* left up */, 3 /* right down */ };
        for (i = 0; i < 5; i++) {
            id ev = SEND(id, unsigned long, CGPoint, unsigned long, double, long, id, long, long, float)(CLASS("NSEvent"),
                SEL_("mouseEventWithType:location:modifierFlags:timestamp:windowNumber:context:eventNumber:clickCount:pressure:"),
                types[i], CGPointMake(p.x + (i == 2 ? 5 : 0), p.y), 0UL, 0.0, number, nil, 0L, 1L, 1.0f);
            SEND(void, id)(w, SEL_("sendEvent:"), ev);
        }
        {
            id ev = SEND(id, unsigned long, CGPoint, unsigned long, double, long, id, long, long, float)(CLASS("NSEvent"),
                SEL_("mouseEventWithType:location:modifierFlags:timestamp:windowNumber:context:eventNumber:clickCount:pressure:"),
                5UL /* moved */, p, 0UL, 0.0, number, nil, 0L, 0L, 0.0f);
            SEND(void, id)(cv->view, SEL_("mouseMoved:"), ev);
            SEND(void, id)(cv->view, SEL_("mouseMoved:"), ev);
        }
        {
            id ev = SEND(id, unsigned long, CGPoint, unsigned long, double, long, id, id, id, _Bool, unsigned short)(CLASS("NSEvent"),
                SEL_("keyEventWithType:location:modifierFlags:timestamp:windowNumber:context:characters:charactersIgnoringModifiers:isARepeat:keyCode:"),
                10UL /* key down */, CGPointZero, 0UL, 0.0, number, nil, ns("a"), ns("a"), 0, (unsigned short)0);
            id up = SEND(id, unsigned long, CGPoint, unsigned long, double, long, id, id, id, _Bool, unsigned short)(CLASS("NSEvent"),
                SEL_("keyEventWithType:location:modifierFlags:timestamp:windowNumber:context:characters:charactersIgnoringModifiers:isARepeat:keyCode:"),
                11UL /* key up */, CGPointZero, 0UL, 0.0, number, nil, ns("a"), ns("a"), 0, (unsigned short)0);
            SEND(void, id)(w, SEL_("sendEvent:"), ev);
            SEND(void, id)(w, SEL_("sendEvent:"), up);
        }
        {
            CGEventRef cg = CGEventCreateScrollWheelEvent(0, kCGScrollEventUnitPixel, 2, -15, 4);
            id ev = cg ? SEND(id, CGEventRef)(CLASS("NSEvent"), SEL_("eventWithCGEvent:"), cg) : nil;
            if (ev) SEND(void, id)(cv->view, SEL_("scrollWheel:"), ev);
            if (cg) CFRelease(cg);
        }
    });
    a = expect(EV_MOUSE_DOWN, 38, "mouse down"); check(num(a.f[2]) == 1 && num(a.f[3]) == 30 && num(a.f[4]) == 20 && num(a.f[5]) == 0, "click count, position (top left origin), left button");
    a = expect(EV_MOUSE_DRAGGED, 38, "dragged (two coalesced)"); check(num(a.f[3]) == 35, "the newest drag position");
    a = expect(EV_MOUSE_UP, 38, "mouse up");
    a = expect(EV_MOUSE_DOWN, 38, "right mouse down"); check(num(a.f[5]) == 1, "right button");
    a = expect(EV_MOUSE_MOVED, 38, "moved (two coalesced)");
    a = expect(EV_KEY_DOWN, 38, "key down"); check(num(a.f[5]) == 0 && strcmp(a.f[7], "a") == 0, "key code and characters");
    expect(EV_KEY_UP, 38, "key up");
    a = expect(EV_SCROLLED, 38, "scrolled"); check(num(a.f[2]) != 0, "a scroll amount");
    no_event("nothing more from the canvas");
    on_main(^{ SEND(void, long)(tbs->body, SEL_("selectTabViewItemAtIndex:"), 0L); });
    drain();
}

static void test_drawing(const char *dir) {
    answer a;
    char path[1024], bad[1024];
    unsigned char px[4 * 4];
    struct stat st;
    FILE *f;
    memset(px, 255, sizeof px);
    open_("draw"); I(38);
      open_(0);
        open_("clear"); I(0xf0f0f0ff); close_();
        open_("fill_rect"); I(5); I(5); I(40); I(30); I(0xff0000ff); close_();
        open_("stroke_rect"); I(50); I(5); I(40); I(30); I(2); I(0x00ff00ff); close_();
        open_("fill_round_rect"); I(95); I(5); I(40); I(30); I(8); I(0x0000ffff); close_();
        open_("fill_oval"); I(140); I(5); I(40); I(30); I(0xffff00ff); close_();
        open_("stroke_oval"); I(185); I(5); I(40); I(30); I(3); I(0xff00ffff); close_();
        open_("line"); I(0); I(0); I(300); I(120); I(1); I(0x000000ff); close_();
        open_("polygon"); open_(0); I(10); I(60); I(40); I(60); I(25); I(90); close_(); I(0x008080ff); close_();
        open_("polyline"); open_(0); I(60); I(60); I(80); I(90); I(100); I(60); close_(); I(4); I(0x800000ff); close_();
        open_("text"); I(120); I(60); I(14); I(0x000000ff); T("Canvas ✓"); close_();
        open_("text"); I(120); I(80); I(0); I(0x000000ff); T("default size"); close_();
        open_("pixels"); I(220); I(60); I(40); I(40); I(2); I(2); Y(px, 16); close_();
      close_();
    close_();
    is(apply(), 0, "draw every op");
    a = get(38); check(num(a.f[9]) == 12, "12 ops in the display list");
    open_("draw"); I(38); open_(0); open_("fill_rect"); I(1); I(1); I(1); I(1); I(0); close_(); open_("polygon"); open_(0); I(1); I(2); I(3); I(4); close_(); I(0); close_(); close_(); close_();
    is(apply(), E_BAD_REQUEST, "a polygon of 2 points");
    a = get(38); check(num(a.f[9]) == 12, "a bad list leaves the old one");
    open_("draw"); I(38); open_(0); open_("pixels"); I(0); I(0); I(4); I(4); I(2); I(2); Y(px, 15); close_(); close_(); close_();
    is(apply(), E_OUT_OF_RANGE, "pixels with a byte missing");
    open_("draw"); I(38); open_(0); open_("frob"); close_(); close_(); close_(); is(apply(), E_BAD_REQUEST, "no such op");
    open_("draw"); I(38); open_(0); open_("line"); I(0); I(0); I(1); close_(); close_(); close_(); is(apply(), E_BAD_REQUEST, "a line cut short");
    open_("draw"); I(38); open_(0); open_("fill_rect"); I(0); I(0); I(-1); I(1); I(0); close_(); close_(); close_(); is(apply(), E_OUT_OF_RANGE, "a negative width");
    open_("draw"); I(38); open_(0); open_("text"); I(0); I(0); I(12); I(0); Y("a\0b", 3); close_(); close_(); close_(); is(apply(), E_BAD_REQUEST, "text with a NUL");
    open_("draw"); I(11); open_(0); close_(); close_(); is(apply(), E_WRONG_KIND, "draw on a button");

    snprintf(path, sizeof path, "%s/window.png", dir);
    is(cmd_is("snapshot", 1, path), 0, "snapshot a window");
    check(stat(path, &st) == 0 && st.st_size > 1000, "the window's PNG is written");
    snprintf(path, sizeof path, "%s/canvas.png", dir);
    is(cmd_is("snapshot", 38, path), 0, "snapshot a canvas");
    check(stat(path, &st) == 0 && st.st_size > 100, "the canvas's PNG is written");
    is(cmd_is("snapshot", 1, "/nonexistent-dir/x.png"), E_IO, "snapshot to a folder that is not there");
    open_("snapshot"); I(1); Y("a\0b", 3); close_(); is(apply(), E_BAD_REQUEST, "snapshot path with a NUL");
    /* the snapshot as an image */
    open_("append"); I(9); el_text("image", 41, path); close_(); is(apply(), 0, "an image from a PNG");
    a = get(41); check(strcmp(a.f[0], "image") == 0 && num(a.f[7]) >= 300, "the image fills its column");
    snprintf(bad, sizeof bad, "%s/not-an-image.png", dir);
    f = fopen(bad, "w"); if (f) { fputs("not a picture", f); fclose(f); }
    open_("append"); I(9); el_text("image", 42, bad); close_(); is(apply(), E_NOT_FOUND, "an image that is not one");
    check(record(42) == 0, "no id is taken by the failed image");
    open_("append"); I(9); el_text("image", 42, "/nonexistent.png"); close_(); is(apply(), E_NOT_FOUND, "an image that is not there");
    is(cmd_is("set_image", 41, bad), E_NOT_FOUND, "set_image to a file that is not an image");
    is(cmd_is("set_image", 41, path), 0, "set_image");
}

static void test_structure(void) {
    answer a;
    /* append to every container */
    open_("append"); I(3); el_text("button", 50, "Appended"); close_(); is(apply(), 0, "append to a column");
    a = get(3); check(num(a.f[9]) == 21, "the column has 21 children");
    open_("append"); I(28); el_text("label", 51, "r"); close_(); is(apply(), 0, "append to a row");
    open_("append"); I(6); el_text("label", 52, "g4"); close_(); is(apply(), 0, "append to a grid");
    a = get(6); check(num(a.f[9]) == 4, "the grid has 4 cells");
    open_("append"); I(4); el_text("label", 53, "pane"); close_(); is(apply(), 0, "append to a split");
    open_("append"); I(2); open_("tab"); T("Third"); el_text("label", 54, "third"); close_(); close_(); is(apply(), 0, "append a tab");
    a = get(2); check(num(a.f[9]) == 3, "three tabs");
    open_("append"); I(2); el_text("label", 55, "x"); close_(); is(apply(), E_BAD_REQUEST, "append a label to tabs");
    check(record(55) == 0, "its id is free");
    open_("append"); I(7); open_("column"); I(56); I(0); open_(0); el_text("label", 57, "new"); close_(); close_(); close_();
    is(apply(), 0, "append to a scroll replaces its child");
    check(record(8) == 0 && record(37) == 0 && record(57) != 0, "the old child's ids are free");
    open_("append"); I(5); el_text("label", 58, "boxed"); close_(); is(apply(), 0, "append to a group replaces");
    check(record(33) == 0, "the text area went with it");
    open_("append"); I(11); el_text("label", 59, "x"); close_(); is(apply(), E_WRONG_KIND, "append to a button");
    /* remove and clear */
    is(cmd_i("remove", 35), 0, "remove a grid cell");
    a = get(6); check(num(a.f[9]) == 3, "the grid has 3 cells");
    is(cmd_i("remove", 28), 0, "remove a row");
    check(record(29) == 0 && record(30) == 0 && record(51) == 0, "the row's ids are free");
    is(get(28), E_UNKNOWN_ID, "get a removed widget");
    is(cmd_i("clear", 6), 0, "clear a grid");
    a = get(6); check(num(a.f[9]) == 0 && record(34) == 0, "the grid is empty");
    is(cmd_i("clear", 4), 0, "clear a split");
    is(cmd_i("clear", 11), E_WRONG_KIND, "clear a button");
    is(cmd_i("clear", 2), 0, "clear tabs");
    a = get(2); check(num(a.f[9]) == 0 && record(15) == 0 && record(3) == 0, "no tabs, and every id inside is free");
    is(cmd_ii("set_value", 2, -1), 0, "tabs with no pages may select none");
}

static void test_menus(void) {
    answer a;
    open_("menu_bar");
      open_(0);
        open_("menu"); T("File");
          open_(0);
            open_("menu_item"); I(60); T("New"); T("n"); close_();
            open_("menu_item"); I(61); T("Save As…"); T("S"); close_();
            open_("menu_separator"); close_();
            open_("menu"); T("Recent"); open_(0); open_("menu_item"); I(62); T("one"); T(""); close_(); close_(); close_();
          close_();
        close_();
        open_("menu"); T("Tools"); open_(0); open_("menu_item"); I(63); T("Run"); T("r"); close_(); close_(); close_();
      close_();
    close_();
    is(apply(), 0, "menu_bar");
    a = get(60); check(strcmp(a.f[0], "menu_item") == 0 && strcmp(a.f[1], "New") == 0, "a menu item");
    is(cmd_i("click", 62), 0, "click a menu item");
    expect(EV_CLICKED, 62, "a menu item's click");
    is(cmd_ii("set_enabled", 61, 0), 0, "disable a menu item");
    a = get(61); check(num(a.f[3]) == 0, "disabled menu item");
    is(cmd_i("click", 61), 0, "click a disabled menu item");
    no_event("a disabled menu item sends nothing");
    is(cmd_is("set_text", 60, "New Window"), 0, "rename a menu item");
    is(cmd_i("remove", 63), 0, "remove a menu item");
    check(record(63) == 0, "its id is free");
    open_("menu_bar"); open_(0); open_("menu_item"); I(64); T("x"); T(""); close_(); close_(); close_();
    is(apply(), E_BAD_REQUEST, "a menu item at the top of the menu bar");
    check(record(60) != 0 && record(64) == 0, "the old menus stay");
    open_("menu_bar"); open_(0); open_("menu"); T("M"); open_(0); open_("menu_item"); I(65); T("x"); T("ab"); close_(); close_(); close_(); close_(); close_();
    is(apply(), E_BAD_REQUEST, "a shortcut of two characters");
    open_("menu_bar"); open_(0); open_("menu"); T("Edit2"); open_(0); open_("menu_item"); I(60); T("dup"); T(""); close_(); close_(); close_(); close_(); close_();
    is(apply(), E_DUPLICATE_ID, "a menu item with a live id");
    open_("menu_bar"); open_(0); open_("menu"); T("Only"); open_(0); open_("menu_item"); I(66); T("y"); T("y"); close_(); close_(); close_(); close_(); close_();
    is(apply(), 0, "replace the menu bar");
    check(record(60) == 0 && record(61) == 0 && record(62) == 0 && record(66) != 0, "the old menu items are freed");
    /* context menus */
    open_("context_menu"); I(11); open_(0); open_("menu_item"); I(67); T("Inspect"); T(""); close_(); close_(); close_();
    is(apply(), 0, "context menu");
    is(cmd_i("click", 67), 0, "click a context menu item");
    expect(EV_CLICKED, 67, "a context menu item's click");
    open_("context_menu"); I(11); open_(0); close_(); close_(); is(apply(), 0, "remove a context menu");
    check(record(67) == 0, "its items are freed");
    open_("context_menu"); I(38); open_(0); open_("menu_item"); I(68); T("Clear"); T(""); close_(); close_(); close_(); is(apply(), 0, "a canvas context menu");
    open_("menu_bar"); open_(0); close_(); close_(); is(apply(), 0, "an empty menu bar");
    check(record(66) == 0, "freed");
    open_("set_app_name"); I(1); T("x"); close_(); is(apply(), E_BAD_REQUEST, "set_app_name takes only a name");
    open_("set_app_name"); T("Silica Test"); close_(); is(apply(), 0, "set_app_name");
}

static void test_timers_and_queue(void) {
    answer a;
    int i, n;
    drain();
    open_("timer"); I(70); I(20); I(0); close_(); is(apply(), 0, "a one-shot timer");
    a = expect(EV_TIMER, 70, "it fires"); check(num(a.f[2]) == 1, "once");
    usleep(20000);
    is(get(70), E_UNKNOWN_ID, "a one-shot timer frees its id");
    open_("timer"); I(71); I(10); I(1); close_(); is(apply(), 0, "a repeating timer");
    for (i = 1; i <= 3; i++) { a = expect(EV_TIMER, 71, "it fires again"); check(num(a.f[2]) == i, "the count of firings"); }
    is(cmd_i("remove", 71), 0, "stop it");
    drain();
    usleep(50000);
    no_event("a stopped timer sends nothing");
    open_("timer"); I(72); I(0); I(1); close_(); is(apply(), E_OUT_OF_RANGE, "a timer of 0 ms");
    open_("timer"); I(72); I(86400001); I(1); close_(); is(apply(), E_OUT_OF_RANGE, "a timer of over a day");

    I(42); Y("user\0text", 9); a = go(OP_POST_EVENT); is(a, 0, "post_event");
    a = expect(EV_USER, 0, "a user event"); check(num(a.f[2]) == 42 && memcmp(a.f[7], "user", 5) == 0, "its value and text");
    /* coalescing */
    push_event(EV_MOUSE_MOVED, 38, 0, 1, 1, 0, 0, 0);
    push_event(EV_MOUSE_MOVED, 38, 0, 2, 2, 0, 0, 0);
    push_event(EV_MOUSE_MOVED, 39, 0, 3, 3, 0, 0, 0);
    push_event(EV_RESIZED, 1, 0, 10, 10, 0, 0, 0);
    push_event(EV_RESIZED, 1, 0, 20, 30, 0, 0, 0);
    a = expect(EV_MOUSE_MOVED, 38, "coalesced moves"); check(num(a.f[3]) == 2, "the newest position");
    expect(EV_MOUSE_MOVED, 39, "another canvas is not coalesced");
    a = expect(EV_RESIZED, 1, "coalesced resizes"); check(num(a.f[3]) == 20 && num(a.f[4]) == 30, "the newest size");
    no_event("all coalesced");
    /* a full queue drops the newest and counts */
    a = go(OP_SCREEN);
    { int64_t before = num(a.f[4]);
      for (i = 0; i < MAX_QUEUE + 5; i++) push_event(EV_USER, 0, i, 0, 0, 0, 0, 0);
      a = go(OP_SCREEN); check(num(a.f[4]) == before + 5, "5 events dropped and counted"); }
    a = wait_ev(0); check(num(a.f[2]) == 0, "the oldest is first");
    n = 1 + drain();
    check(n == MAX_QUEUE, "the queue held 10000");
    I(-2); is(go(OP_WAIT_EVENT), E_OUT_OF_RANGE, "a timeout of -2");
}

static answer thread_answer;
static void *waiter(void *unused) {
    (void)unused;
    thread_answer = parse(silica_gui_op(OP_WAIT_EVENT, 77, (const uint8_t *)"2:-1", 4), OP_WAIT_EVENT);
    return 0;
}

static void test_concurrency(void) {
    pthread_t t;
    int i;
    answer a;
    drain();
    memset(&thread_answer, 0, sizeof thread_answer);
    pthread_create(&t, 0, waiter, 0);
    usleep(50000);
    for (i = 0; i < 20; i++) { a = get(1); check(a.error == 0, "commands run while wait_event blocks"); }
    I(7); T("wake"); go(OP_POST_EVENT);
    pthread_join(t, 0);
    check(thread_answer.error == 0 && num(thread_answer.f[0]) == EV_USER && num(thread_answer.f[2]) == 7, "the blocked wait_event got the event");
}

static void test_dialogs(void) {
    answer a;
    __block int running = 0;
    rec *r;
    int spins;
    drain();
    /* a sheet, answered by its second button */
    open_("alert"); I(80); T("warning"); T("Title"); T("Message"); T("OK\nCancel"); I(1); close_(); is(apply(), 0, "a sheet alert");
    r = record(80);
    check(r != 0, "the alert's id is busy");
    usleep(300000);
    on_main(^{ SEND(void, id)(at_index(SEND(id)(r->inner, SEL_("buttons")), 1), SEL_("performClick:"), nil); });
    a = expect(EV_ANSWERED, 80, "the sheet is answered"); check(num(a.f[2]) == 1 && strcmp(a.f[7], "Cancel") == 0, "by Cancel");
    usleep(10000);
    check(record(80) == 0, "the alert's id is free once answered");
    /* app-modal: the main queue is still served while it is up */
    open_("alert"); I(81); T("critical"); T("Modal"); T(""); T(""); I(0); close_(); is(apply(), 0, "an app-modal alert");
    for (spins = 0; spins < 200 && !running; spins++) { usleep(20000); on_main(^{ rec *x = find_id(81); running = x && x->modal; }); }
    check(running, "the modal alert runs");
    a = get(1); check(a.error == 0, "operations work while a modal alert is up");
    usleep(200000);
    is(cmd_ii("answer", 81, 1), E_OUT_OF_RANGE, "answer with a button it does not have");
    is(cmd_ii("answer", 81, 0), 0, "answer a modal alert");
    a = expect(EV_ANSWERED, 81, "the modal alert is answered"); check(num(a.f[2]) == 0 && strcmp(a.f[7], "OK") == 0, "with the one OK button");
    /* answer: a sheet, and an app-modal alert answered before it is even shown */
    open_("alert"); I(87); T("info"); T("Sheet"); T(""); T("Yes\nNo"); I(1); close_(); is(apply(), 0, "a sheet to answer");
    usleep(100000);
    is(cmd_ii("answer", 87, 1), 0, "answer a sheet");
    a = expect(EV_ANSWERED, 87, "the answered sheet"); check(num(a.f[2]) == 1 && strcmp(a.f[7], "No") == 0, "by No");
    open_("alert"); I(88); T("info"); T("Quick"); T(""); T("A\nB"); I(0); open_("answer"); I(88); I(1); close_(); close_();
    stack[0].len = 0; top = 0;
    open_("alert"); I(88); T("info"); T("Quick"); T(""); T("A\nB"); I(0); close_();
    open_("answer"); I(88); I(1); close_();
    a = apply(); check(a.error == 0 && a.value == 2, "an alert answered in the request that makes it");
    a = expect(EV_ANSWERED, 88, "answered before shown"); check(num(a.f[2]) == 1 && strcmp(a.f[7], "B") == 0, "by B");
    usleep(200000);
    no_event("the pending modal run sends nothing more");
    check(record(88) == 0, "its id is free");
    is(cmd_ii("answer", 999999, 0), E_UNKNOWN_ID, "answer an unknown id");
    is(cmd_ii("answer", 38, 0), E_WRONG_KIND, "answer a canvas");
    /* removed before it is answered: no event */
    open_("alert"); I(82); T("info"); T("Gone"); T(""); T("A\nB\nC"); I(1); close_(); is(apply(), 0, "another sheet");
    usleep(200000);
    is(cmd_i("remove", 82), 0, "remove an alert");
    usleep(100000);
    no_event("a removed alert sends nothing");
    check(record(82) == 0, "its id is free");
    open_("alert"); I(83); T(""); T("t"); T("m"); T(""); I(0); close_(); is(apply(), E_BAD_REQUEST, "an unknown style (empty atom)");
    open_("alert"); I(83); T("info"); T("t"); T("m"); T(""); I(999999); close_(); is(apply(), E_UNKNOWN_ID, "a sheet on a widget id that is gone");
    open_("alert"); I(83); T("info"); T("t"); T("m"); T(""); I(38); close_(); is(apply(), E_WRONG_KIND, "a sheet on a canvas");
    check(record(83) == 0, "no id taken");
    /* panels, cancelled */
    open_("open_panel"); I(84); T("Open"); T("txt\n.png"); I(1); I(0); close_(); is(apply(), 0, "open panel");
    usleep(500000);
    r = record(84);
    if (r) on_main(^{ SEND(void, id)(r->inner, SEL_("cancel:"), nil); });
    a = expect(EV_CHOSEN, 84, "the open panel is cancelled"); check(num(a.f[2]) == 0, "nothing chosen");
    open_("open_panel"); I(89); T("Open many"); T(""); I(1); I(0); close_(); is(apply(), 0, "an open panel to choose in");
    usleep(300000);
    is(cmd_is("choose", 89, "/tmp/a.txt\n/tmp/b.txt\n"), 0, "choose two paths");
    a = expect(EV_CHOSEN, 89, "chosen"); check(num(a.f[2]) == 2 && strcmp(a.f[7], "/tmp/a.txt\n/tmp/b.txt") == 0, "two paths, joined by a newline");
    check(record(89) == 0, "a chosen panel frees its id");
    open_("save_panel"); I(89); T("Save"); T("x"); close_(); is(apply(), 0, "a save panel to choose in");
    usleep(300000);
    is(cmd_is("choose", 89, "a\nb"), E_OUT_OF_RANGE, "two paths for a save panel");
    is(cmd_is("choose", 89, "/tmp/out.txt"), 0, "choose a save path");
    a = expect(EV_CHOSEN, 89, "saved"); check(num(a.f[2]) == 1 && strcmp(a.f[7], "/tmp/out.txt") == 0, "one path");
    open_("save_panel"); I(89); T("Save"); T("x"); close_(); is(apply(), 0, "a save panel to cancel");
    is(cmd_is("choose", 89, ""), 0, "choose nothing");
    a = expect(EV_CHOSEN, 89, "cancelled by choose"); check(num(a.f[2]) == 0 && strcmp(a.f[7], "") == 0, "nothing");
    is(cmd_is("choose", 11, ""), E_WRONG_KIND, "choose on a button");
    is(cmd_is("choose", 999999, ""), E_UNKNOWN_ID, "choose on an unknown id");
    open_("save_panel"); I(85); T("Save"); T("untitled.txt"); close_(); is(apply(), 0, "save panel");
    usleep(500000);
    r = record(85);
    if (r) on_main(^{ SEND(void, id)(r->inner, SEL_("cancel:"), nil); });
    a = expect(EV_CHOSEN, 85, "the save panel is cancelled"); check(num(a.f[2]) == 0, "nothing chosen");
    open_("open_panel"); I(86); T("Dirs"); T(""); I(0); I(1); close_(); is(apply(), 0, "a folder panel");
    usleep(300000);
    is(cmd_i("remove", 86), 0, "remove a panel");
    usleep(200000);
    no_event("a removed panel sends nothing");
    drain();
}

static void test_window_events(void) {
    answer a;
    rec *r;
    drain();
    open_("window"); I(90); T("Second"); I(300); I(200); el_text("label", 91, "second window"); close_(); is(apply(), 0, "a second window");
    r = record(90);
    on_main(^{
        CGRect f = SEND(CGRect)(r->view, SEL_("frame"));
        f.size.width += 40;
        SEND(void, CGRect, _Bool)(r->view, SEL_("setFrame:display:"), f, 1);
        f.size.width += 10;
        SEND(void, CGRect, _Bool)(r->view, SEL_("setFrame:display:"), f, 1);
    });
    a = expect(EV_RESIZED, 90, "the user resizes"); check(num(a.f[3]) == 350, "the new content width, coalesced");
    on_main(^{ SEND(void, id)(r->view, SEL_("performClose:"), nil); });
    expect(EV_CLOSED, 90, "the red button");
    check(record(90) == 0 && record(91) == 0, "a closed window frees its ids");
    on_main(^{ t_should_terminate(g_target, SEL_("applicationShouldTerminate:"), g_app); });
    expect(EV_QUIT, 0, "Cmd-Q");
    open_("window"); I(92); T("Third"); I(300); I(200); el_text("label", 93, "third"); close_(); is(apply(), 0, "a third window");
    is(cmd_i("remove", 92), 0, "remove a window");
    no_event("closing by command sends no :closed");
    check(record(93) == 0, "its ids are free");
}

static void test_errors(void) {
    answer a;
    int i;
    size_t before = live_ids();
    is(cmd_is("set_text", 999999, "x"), E_UNKNOWN_ID, "an unknown id");
    a = cmd_is("set_text", 999999, "x"); check(strncmp(a.text, "set_text 999999: ", 17) == 0, "the error names the command");
    is(cmd_is("set_text", 0, "x"), E_OUT_OF_RANGE, "id 0 as a reference");
    is(cmd_is("set_text", -3, "x"), E_OUT_OF_RANGE, "a negative id");
    open_("append"); I(9); el_text("label", (int64_t)1 << 62 | 1, "x"); close_(); is(apply(), E_OUT_OF_RANGE, "an id over 2^62");
    open_("append"); I(9); el_text("label", 38, "x"); close_(); is(apply(), E_DUPLICATE_ID, "a live id");
    open_("append"); I(9); open_("column"); I(100); I(0); open_(0); el_text("label", 101, "a"); el_text("label", 101, "b"); close_(); close_(); close_();
    is(apply(), E_DUPLICATE_ID, "the same id twice in one subtree");
    check(record(100) == 0 && record(101) == 0 && live_ids() == before, "a failed creation leaves nothing");
    open_("append"); I(9); open_("column"); I(100); I(0); open_(0); el_text("label", 101, "a"); open_("slider"); I(102); I(0); I(10); I(11); close_(); close_(); close_(); close_();
    is(apply(), E_OUT_OF_RANGE, "a slider value past max, deep in a subtree");
    check(live_ids() == before, "nothing left behind");
    /* apply stops at the first failure: value counts the ones done, info is the position */
    open_("set_tooltip"); I(38); T("one"); close_();
    open_("set_value"); I(38); I(1); close_();
    open_("set_tooltip"); I(38); T("three"); close_();
    a = apply();
    check(a.error == E_WRONG_KIND && a.value == 1 && a.fields == 1 && num(a.f[0]) == 2, "apply: 1 done, the 2nd failed");
    open_("frobnicate"); I(1); close_(); is(apply(), E_BAD_REQUEST, "an unknown command");
    open_("button"); I(103); T("x"); close_(); is(apply(), E_BAD_REQUEST, "an element at the top level");
    open_("append"); I(9); open_("frob"); I(1); close_(); close_(); is(apply(), E_BAD_REQUEST, "an unknown element");
    open_("append"); I(9); open_("tab"); T("x"); el_text("label", 104, "x"); close_(); close_(); is(apply(), E_BAD_REQUEST, "a tab outside tabs");
    open_("append"); I(9); open_("checkbox"); I(105); T("x"); T("2"); close_(); close_(); is(apply(), E_BAD_REQUEST, "a boolean of 2");
    open_("append"); I(9); open_("label"); I(106); Y("a\0b", 3); close_(); close_(); is(apply(), E_BAD_REQUEST, "a NUL in a string");
    open_("append"); I(9); open_("label"); I(106); Y("\xff\xfe", 2); close_(); close_(); is(apply(), E_BAD_REQUEST, "a string that is not UTF-8");
    open_("append"); I(9); open_("label"); I(106); T("x"); T("extra"); close_(); close_(); is(apply(), E_BAD_REQUEST, "an extra field");
    open_("append"); I(9); open_("label"); I(106); close_(); close_(); is(apply(), E_BAD_REQUEST, "a missing field");
    open_("append"); I(9); open_("date_picker"); I(107); I(0); T(""); close_(); close_(); is(apply(), E_BAD_REQUEST, "an empty atom");
    open_("append"); I(9); open_("date_picker"); I(107); I(INT64_C(300000000000)); T("date"); close_(); close_(); is(apply(), E_OUT_OF_RANGE, "a date past 9999");
    open_("append"); I(9); open_("grid"); I(108); I(0); I(0); open_(0); close_(); close_(); close_(); is(apply(), E_OUT_OF_RANGE, "a grid of 0 columns");
    open_("append"); I(9); open_("column"); I(108); I(1001); open_(0); close_(); close_(); close_(); is(apply(), E_OUT_OF_RANGE, "spacing 1001");
    open_("append"); I(9); el_choice("list", 108, "a\nb", 2); close_(); is(apply(), E_OUT_OF_RANGE, "a selection past the items");
    open_("append"); I(9); open_("canvas"); I(108); I(0); I(10); close_(); close_(); is(apply(), E_OUT_OF_RANGE, "a canvas 0 wide");
    open_("append"); I(9); open_("image_pixels"); I(108); I(100000); I(100000); Y("x", 1); close_(); close_(); is(apply(), E_OUT_OF_RANGE, "a bitmap too big");
    open_("window"); I(108); T("x"); I(0); I(10); el_text("label", 109, "x"); close_(); is(apply(), E_OUT_OF_RANGE, "a window 0 wide");
    check(record(109) == 0, "its content's ids are free");
    raw("5:abc"); is(apply(), E_BAD_REQUEST, "a field cut short");
    raw("x:abc"); is(apply(), E_BAD_REQUEST, "a field with no length");
    raw("3:1:"); is(apply(), E_BAD_REQUEST, "a command cut short");
    raw("999999999999999999999:x"); is(apply(), E_BAD_REQUEST, "a length of 21 digits");
    is(go(99), E_BAD_REQUEST, "no such operation");
    I(1); I(2); is(go(OP_GET), E_BAD_REQUEST, "get with two fields");
    I(1); is(go(OP_SCREEN), E_BAD_REQUEST, "screen with a field");
    T("x"); is(go(OP_WAIT_EVENT), E_BAD_REQUEST, "wait_event of x");
    { silica_gui_bytes r = silica_gui_op(OP_GET, 77, 0, 5); answer b = parse(r, OP_GET); check(b.error == E_BAD_REQUEST, "a NULL request"); }
    /* deep nesting: 70 columns */
    open_("append"); I(9);
    for (i = 0; i < 70; i++) { open_("column"); I(200 + i); I(0); open_(0); }
    for (i = 0; i < 70; i++) { close_(); close_(); }
    close_();
    is(apply(), E_OUT_OF_RANGE, "elements nested 70 deep");
    check(live_ids() == before, "the deep tree left nothing");
    /* 60 deep is fine */
    open_("append"); I(9);
    for (i = 0; i < 58; i++) { open_("column"); I(200 + i); I(0); open_(0); }
    el_text("label", 300, "deep");
    for (i = 0; i < 58; i++) { close_(); close_(); }
    close_();
    is(apply(), 0, "elements nested 60 deep");
    is(cmd_i("remove", 200), 0, "remove the deep tree");
    check(live_ids() == before, "every id of the deep tree is free");
    open_("open_url"); T("not a url"); close_(); is(apply(), E_BAD_REQUEST, "open_url of something that is not a URL");
    open_("open_url"); T("https://example.com/"); close_(); is(apply(), 0, "open_url (counted, not opened)");
    open_("beep"); close_(); is(apply(), 0, "beep");
    open_("beep"); I(1); close_(); is(apply(), E_BAD_REQUEST, "beep with a field");
}

/* Valid requests, to damage. */
static int corpus(int which) {
    unsigned char px[16];
    memset(px, 9, sizeof px);
    switch (which % 8) {
    case 0: every_element_window(); return OP_APPLY;
    case 1:
        open_("draw"); I(38); open_(0);
          open_("fill_rect"); I(1); I(2); I(3); I(4); I(0xff); close_();
          open_("polygon"); open_(0); I(1); I(2); I(3); I(4); I(5); I(6); close_(); I(5); close_();
          open_("pixels"); I(0); I(0); I(4); I(4); I(2); I(2); Y(px, 16); close_();
          open_("text"); I(1); I(1); I(10); I(0); T("t"); close_();
        close_(); close_();
        return OP_APPLY;
    case 2:
        open_("menu_bar"); open_(0); open_("menu"); T("F"); open_(0); open_("menu_item"); I(400); T("a"); T("a"); close_(); open_("menu_separator"); close_(); close_(); close_(); close_(); close_();
        return OP_APPLY;
    case 3:
        open_("set_text"); I(10); T("x"); close_(); open_("set_value"); I(18); I(5); close_(); open_("set_items"); I(22); T("a\nb"); close_();
        open_("set_size"); I(11); I(10); I(10); close_(); open_("click"); I(11); close_(); open_("set_visible"); I(12); I(0); close_();
        return OP_APPLY;
    case 4:
        open_("append"); I(3); open_("row"); I(410); I(4); open_(0); el_text("button", 411, "b"); open_("table"); I(412); T("a\tb"); T("1\t2"); close_(); close_(); close_(); close_();
        open_("timer"); I(413); I(1000); I(0); close_();
        return OP_APPLY;
    case 5: I(1); return OP_GET;
    case 6: I(dice(5)); T("x"); return OP_POST_EVENT;
    default:
        open_("context_menu"); I(11); open_(0); open_("menu_item"); I(420); T("c"); T(""); close_(); close_(); close_();
        open_("remove"); I(410); close_();
        return OP_APPLY;
    }
}

/* Takes away every window, timer, dialog and menu: what is left after the damaged requests. */
static void clean_up(void) {
    on_main(^{
        while (g_root.first) {
            rec *r = g_root.first;
            if (r->kind == K_ALERT || r->kind == K_OPEN_PANEL || r->kind == K_SAVE_PANEL) end_dialog(r);
            else rec_destroy(r);
        }
        free_menu_items(&g_menubar);
        while (count_of(g_user_menus) > 0) {
            id item = at_index(g_user_menus, 0);
            if (SEND(id)(item, SEL_("menu")) == g_main_menu) SEND(void, id)(g_main_menu, SEL_("removeItem:"), item);
            SEND(void, unsigned long)(g_user_menus, SEL_("removeObjectAtIndex:"), 0UL);
        }
    });
}

static void test_fuzz(void) {
    int round, damaged = 0, good = 0;
    for (round = 0; round < 600; round++) {
        int op = corpus(round), mode = (int)dice(4);
        answer a;
        size_t n = stack[0].len;
        if (round % 50 == 0) { clean_up(); every_element_window(); apply(); }
        if (mode == 0 && n) stack[0].len = dice((uint32_t)n);                       /* cut short */
        else if (mode == 1 && n) { int k = 1 + (int)dice(4); while (k--) stack[0].at[dice((uint32_t)n)] = (char)dice(256); }
        else if (mode == 2 && n) { int k = 1 + (int)dice(3); while (k--) { char *c = &stack[0].at[dice((uint32_t)n)]; if (*c >= '0' && *c <= '9') *c = (char)('0' + dice(10)); } }
        damaged += mode != 3;
        a = go(op);
        check(a.error >= 0 && a.error <= E_NOT_FOUND, "a damaged request is answered");
        good += a.error == 0;
        if (round % 25 == 0) drain();
    }
    clean_up();
    drain();
    printf("damaged requests: %d damaged, %d of 600 still valid\n", damaged, good);
}

static int no_display_run(void) {
    static const int ops[] = { OP_APPLY, OP_WAIT_EVENT, OP_GET, OP_SCREEN, OP_CLIPBOARD, OP_POST_EVENT };
    size_t i;
    check(!atomic_load(&g_display) && pthread_main_np(), "without a display the program keeps the main thread");
    for (i = 0; i < sizeof ops / sizeof ops[0]; i++) {
        I(0);
        is(go(ops[i]), E_NO_DISPLAY, "every op answers :no_display");
    }
    printf("no display: %d checks, %d failed\n", checks, failures);
    return failures != 0;
}

int main(int argc, char **argv) {
    char dir[1024];
    answer a;
    char saved_clip[4096];
    if (argc > 1 && strcmp(argv[1], "--no-display") == 0) return no_display_run();
    if (argc > 1) seed = (uint32_t)atoi(argv[1]);
    if (!getcwd(dir, sizeof dir)) strcpy(dir, ".");
    check(atomic_load(&g_display) && !pthread_main_np(), "the main thread is taken and this runs on another");

    a = go(OP_SCREEN); is(a, 0, "screen");
    check(a.fields == 5 && num(a.f[0]) > 0 && num(a.f[1]) > 0 && num(a.f[2]) >= 100, "screen size and scale");
    printf("screen: %s x %s at %s%%, dark %s\n", a.f[0], a.f[1], a.f[2], a.f[3]);
    a = go(OP_CLIPBOARD); is(a, 0, "clipboard");
    snprintf(saved_clip, sizeof saved_clip, "%s", a.data);
    open_("set_clipboard"); T("silica gui ☃"); close_(); is(apply(), 0, "set_clipboard");
    a = go(OP_CLIPBOARD); check(strcmp(a.data, "silica gui ☃") == 0, "the clipboard round trip");
    open_("set_clipboard"); T(saved_clip); close_(); apply();

    every_element_window();
    a = apply();
    is(a, 0, "a window with every element");
    check(a.value == 1, "one command ran");
    test_get_set();
    test_clicks();
    test_user_events();
    test_drawing(dir);
    test_menus();
    test_timers_and_queue();
    test_concurrency();
    test_dialogs();
    test_window_events();
    test_errors();
    test_structure();
    close_window(1);
    check(live_ids() == 0, "every id is free once the window is closed");
    drain();
    test_fuzz();
    check(live_ids() == 0, "nothing is left after the damaged requests");
    open_("set_clipboard"); T(saved_clip); close_(); apply();
    printf("%d checks, %d failed\n", checks, failures);
    return failures != 0;
}
