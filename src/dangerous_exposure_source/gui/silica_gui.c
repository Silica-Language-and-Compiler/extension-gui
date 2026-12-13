/*
   Copyright 2026 extension-gui contributors

   Licensed under the Apache License, Version 2.0 (the "License");
   you may not use this file except in compliance with the License.
   You may obtain a copy of the License at

       http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing, software
   distributed under the License is distributed on an "AS IS" BASIS,
   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
   See the License for the specific language governing permissions and
   limitations under the License.
*/

/* The C wrapper of extension-gui: native macOS widgets (AppKit), behind one function.

     silica_gui_op(op, id, args, args_len) -> { tag, text_ptr, text_len, error_code }

   args is a run of fields, each <decimal length>:<bytes>; SPEC.md §3.13 says which an
   operation takes. The reply is a malloc'd span, which the runtime copies and frees: six fields
   (id, op, error, value, error_text, info), then raw bytes (only :clipboard gives any).

   AppKit works only on the process's main thread, and Silica parks its own main thread in
   wait_for_exit. So a constructor, which runs before Silica's main, takes the main thread over:
   it starts AppKit, runs the Silica entry on a thread of its own, and pumps events forever.
   Every operation then does its AppKit work on the main thread through dispatch_sync, so the
   registry of widgets is touched by one thread only. The event queue is shared between the main
   thread (which fills it) and the worker blocked in wait_event (which empties it): a mutex and a
   condition variable. wait_event never waits for the main thread, so it never holds the UI up.

   AppKit raises Objective-C exceptions on bad input (an index past the end, a nil string, a
   constraint between views with no common ancestor), and an exception ends the process: C cannot
   catch it. So everything is checked here before AppKit sees it, and a request that fails a check
   has changed nothing.

   It is C, not Objective-C, because the silica CLI builds a wrapper from <name>.c. AppKit is
   reached through the Objective-C runtime (SEND below), with no ARC: what alloc/init returns is
   owned here and released here, and everything else belongs to an autorelease pool, one per
   operation and one per turn of the event loop. */

#ifndef __APPLE__
#error "extension-gui needs AppKit, so it builds for macos-applesilicon only"
#endif

#include <Block.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <objc/message.h>
#include <objc/runtime.h>

/* Asks the linker for the frameworks from inside this object file: a sidecar has no way to name
   one. The linker drops a framework that no symbol is used from, so each of them has a symbol
   used below: NSApplicationLoad and NSBeep (AppKit), NSDefaultRunLoopMode (Foundation),
   CGSessionCopyCurrentDictionary (CoreGraphics), CFRunLoopGetMain (CoreFoundation). */
__asm__(".linker_option \"-framework\", \"AppKit\"\n"
        ".linker_option \"-framework\", \"Foundation\"\n"
        ".linker_option \"-framework\", \"CoreGraphics\"\n"
        ".linker_option \"-framework\", \"CoreFoundation\"\n"
        ".linker_option \"-lobjc\"\n");

extern _Bool NSApplicationLoad(void);
extern void NSBeep(void);
extern id const NSDefaultRunLoopMode;
extern id const NSRunLoopCommonModes;
extern id const NSForegroundColorAttributeName;
extern id const NSFontAttributeName;
extern id const NSUnderlineStyleAttributeName;
extern id const NSPasteboardTypeString;
extern id const NSAppearanceNameAqua;
extern id const NSAppearanceNameDarkAqua;
extern void *objc_autoreleasePoolPush(void);
extern void objc_autoreleasePoolPop(void *pool);
extern id objc_retain(id object);
extern void objc_release(id object);
extern id objc_autorelease(id object);

/* The program's entry. Silica names it main with no underscore; a C test names its own (_main). */
#ifndef SILICA_GUI_ENTRY
#define SILICA_GUI_ENTRY "main"
#endif
extern int silica_entry(int argc, char **argv) __asm__(SILICA_GUI_ENTRY);

/* SEND(result type, argument types...)(receiver, SEL_("name:"), arguments...)
   On arm64 objc_msgSend returns structs (NSRect, NSSize, NSPoint) itself: there is no _stret.
   BOOL is bool, NSInteger long, NSUInteger unsigned long, CGFloat double. */
#define SEND(result, ...) ((result (*)(id, SEL, ##__VA_ARGS__))objc_msgSend)
#define SEL_(name) sel_registerName(name)
#define CLASS(name) ((id)objc_getClass(name))

typedef struct { double top, left, bottom, right; } edge_insets;  /* NSEdgeInsets */

typedef struct silica_gui_bytes {
    int64_t tag;
    const uint8_t *text_ptr;
    uint64_t text_len;
    int64_t error_code;
} silica_gui_bytes;

enum { OP_APPLY = 1, OP_WAIT_EVENT, OP_GET, OP_SCREEN, OP_CLIPBOARD, OP_POST_EVENT };

enum {
    E_NONE = 0, E_NO_DISPLAY, E_BAD_REQUEST, E_UNKNOWN_ID, E_DUPLICATE_ID, E_WRONG_KIND,
    E_OUT_OF_RANGE, E_IO, E_TIMEOUT, E_OUT_OF_MEMORY, E_NOT_FOUND
};

enum {
    EV_CLICKED = 1, EV_TOGGLED, EV_CHANGED, EV_SUBMITTED, EV_SELECTED, EV_ACTIVATED, EV_CLOSED,
    EV_RESIZED, EV_MOUSE_DOWN, EV_MOUSE_UP, EV_MOUSE_MOVED, EV_MOUSE_DRAGGED, EV_SCROLLED,
    EV_KEY_DOWN, EV_KEY_UP, EV_TIMER, EV_ANSWERED, EV_CHOSEN, EV_QUIT, EV_USER
};

/* What a record is: the element name it was made with (kind_names), plus internal holders. */
enum {
    K_NONE = 0, K_WINDOW, K_COLUMN, K_ROW, K_GRID, K_SCROLL, K_GROUP, K_TABS, K_TAB, K_SPLIT,
    K_PADDED, K_SPACER, K_SEPARATOR, K_LABEL, K_BUTTON, K_CHECKBOX, K_SWITCH, K_RADIO,
    K_TEXT_FIELD, K_SECURE, K_SEARCH, K_TEXT_AREA, K_SLIDER, K_STEPPER, K_PROGRESS, K_SPINNER,
    K_DROPDOWN, K_COMBO, K_SEGMENTED, K_DATE, K_COLOR, K_IMAGE, K_IMAGE_PIXELS, K_LIST, K_TABLE,
    K_CANVAS, K_LINK, K_MENU_ITEM, K_TIMER, K_ALERT, K_OPEN_PANEL, K_SAVE_PANEL, K_HOLDER,
    K_COUNT
};

static const char *const kind_names[K_COUNT] = {
    "nothing", "window", "column", "row", "grid", "scroll", "group", "tabs", "tab", "split",
    "padded", "spacer", "separator", "label", "button", "checkbox", "switch", "radio_group",
    "text_field", "secure_field", "search_field", "text_area", "slider", "stepper", "progress",
    "spinner", "dropdown", "combo_box", "segmented", "date_picker", "color_well", "image",
    "image_pixels", "list", "table", "canvas", "link", "menu_item", "timer", "alert",
    "open_panel", "save_panel", "holder"
};

/* Limits (SPEC.md §7); a value outside them is :out_of_range. */
#define MAX_ID ((int64_t)1 << 62)
#define MAX_REQUEST ((uint64_t)256 << 20)
#define MAX_PIXELS ((int64_t)16384 * 16384)
#define MAX_COORD 1000000000.0
#define MAX_NUMBER ((int64_t)1000000000000000)   /* slider, stepper, progress: exact in a double */
enum {
    MAX_SIZE = 100000, MAX_ITEMS = 100000, MAX_DEPTH = 64, MAX_SPACING = 1000, MAX_FONT = 1000,
    MAX_QUEUE = 10000, MAX_GRID_COLUMNS = 64, MAX_TABLE_COLUMNS = 1000, MAX_INTERVAL = 86400000
};
#define MIN_SECONDS ((int64_t)-62135596800)   /* 0001-01-01 */
#define MAX_SECONDS ((int64_t)253402300799)   /* 9999-12-31 */

/* Auto Layout priorities (SPEC.md §3.7). A column pins every child to its width (P_FILL_ACROSS) unless
   the child has a fixed width (set_size, canvas), which is required and so wins. Lower gives way first: a spacer takes free space before a
   widget that likes to grow (text fields, lists), which takes it before the filler at the end of
   every column and row. A deeper filler is a little stronger, so that a column inside a column
   hugs its content and the outer one takes the free space. */
#define P_SPACER 1.0f
#define P_GROW 2.0f
#define P_FILLER 3.0f
#ifndef P_FILL_ACROSS
#define P_FILL_ACROSS 490.0f   /* above default hugging (250), below a window keeping its size (500) */
#endif
#ifndef P_STACK_HUG
#define P_STACK_HUG 240.0f
#endif
#define P_MIN 999.0f
#define P_REQUIRED 1000.0f

/* ---- bytes and fields ---------------------------------------------------------------------- */

typedef struct buffer { char *at; size_t len, cap; int failed; } buffer;
typedef struct span { const char *at; size_t len; } span;

static void reserve(buffer *b, size_t n) {
    size_t cap = b->cap ? b->cap : 256;
    char *grown;
    if (b->failed || n <= b->cap - b->len) return;
    if (n > SIZE_MAX / 4 - b->len) { b->failed = 1; return; }
    while (cap < b->len + n) cap *= 2;
    grown = (char *)realloc(b->at, cap);
    if (grown == 0) { b->failed = 1; return; }
    b->at = grown;
    b->cap = cap;
}

static void put(buffer *b, const void *bytes, size_t n) {
    reserve(b, n);
    if (b->failed || n == 0) return;
    memcpy(b->at + b->len, bytes, n);
    b->len += n;
}

static void put_field(buffer *b, const void *bytes, size_t n) {
    char head[32];
    put(b, head, (size_t)snprintf(head, sizeof head, "%zu:", n));
    put(b, bytes, n);
}

static void put_int(buffer *b, int64_t v) {
    char text[32];
    put_field(b, text, (size_t)snprintf(text, sizeof text, "%lld", (long long)v));
}

static void clear(buffer *b) { b->len = 0; b->failed = 0; }

/* The operation under way, on the thread doing it (the main thread for most of them). */
typedef struct op_state {
    int error;
    int64_t value;
    buffer text, info, data;
} op_state;

static __thread op_state *S;

/* Records a failure; only the first of an operation counts. Returns 0, for "return fail(...)". */
__attribute__((format(printf, 2, 3)))
static int fail(int error, const char *format, ...) {
    char text[512];
    va_list list;
    if (S == 0 || S->error != E_NONE) return 0;
    S->error = error;
    va_start(list, format);
    vsnprintf(text, sizeof text, format, list);
    va_end(list);
    put(&S->text, text, strlen(text));
    return 0;
}

static int failed(void) { return S == 0 || S->error != E_NONE; }

/* The next field of in, which moves past it. */
static int take(span *in, span *out) {
    size_t i = 0, n = 0;
    while (i < in->len && i < 18 && in->at[i] >= '0' && in->at[i] <= '9') n = n * 10 + (size_t)(in->at[i++] - '0');
    if (i == 0 || i >= in->len || in->at[i] != ':' || in->len - i - 1 < n)
        return fail(E_BAD_REQUEST, "malformed request: a field is cut short or has no length");
    out->at = in->at + i + 1;
    out->len = n;
    in->at += i + 1 + n;
    in->len -= i + 1 + n;
    return 1;
}

static int parse_int(span f, int64_t *out) {
    size_t i = 0;
    uint64_t v = 0;
    int negative = f.len > 0 && f.at[0] == '-';
    if (negative) i = 1;
    if (i == f.len || f.len - i > 19) return 0;
    for (; i < f.len; i++) {
        if (f.at[i] < '0' || f.at[i] > '9') return 0;
        v = v * 10 + (uint64_t)(f.at[i] - '0');   /* 19 digits fit in 64 bits unsigned */
    }
    if (v > (uint64_t)INT64_MAX + (negative ? 1u : 0u)) return 0;
    *out = negative ? (int64_t)(0 - v) : (int64_t)v;
    return 1;
}

static int take_int(span *in, int64_t *out) {
    span f;
    if (!take(in, &f)) return 0;
    if (!parse_int(f, out)) return fail(E_BAD_REQUEST, "malformed number");
    return 1;
}

/* A number within lo..hi. */
static int take_range(span *in, const char *what, int64_t lo, int64_t hi, int64_t *out) {
    if (!take_int(in, out)) return 0;
    if (*out < lo || *out > hi)
        return fail(E_OUT_OF_RANGE, "%s %lld is outside %lld..%lld", what, (long long)*out, (long long)lo, (long long)hi);
    return 1;
}

static int take_bool(span *in, int *out) {
    span f;
    if (!take(in, &f)) return 0;
    if (f.len != 1 || (f.at[0] != '0' && f.at[0] != '1')) return fail(E_BAD_REQUEST, "a boolean is not 1 or 0");
    *out = f.at[0] == '1';
    return 1;
}

static int take_color(span *in, uint32_t *out) {
    int64_t v;
    if (!take_range(in, "colour", 0, 0xFFFFFFFFLL, &v)) return 0;
    *out = (uint32_t)v;
    return 1;
}

static int ends(span *in) {
    return in->len == 0 ? 1 : fail(E_BAD_REQUEST, "more fields than the command takes");
}

static int is_name(span s, const char *name) { return s.len == strlen(name) && memcmp(s.at, name, s.len) == 0; }

/* ---- Objective-C helpers ------------------------------------------------------------------- */

static id retain(id o) { return o ? objc_retain(o) : 0; }
static void release(id o) { if (o) objc_release(o); }

/* An autoreleased NSString of bytes that are UTF-8, or nil. */
static id ns_bytes(const char *at, size_t len) {
    id made = SEND(id, const void *, unsigned long, unsigned long)(SEND(id)(CLASS("NSString"), SEL_("alloc")),
        SEL_("initWithBytes:length:encoding:"), at, (unsigned long)len, 4UL /* UTF-8 */);
    return made ? SEND(id)(made, SEL_("autorelease")) : 0;
}

static id ns(const char *s) { return ns_bytes(s, strlen(s)); }

/* A string AppKit may see: UTF-8 and no NUL byte. */
static id ns_checked(span s) {
    id made;
    if (memchr(s.at, 0, s.len)) { fail(E_BAD_REQUEST, "a string holds a NUL byte"); return 0; }
    made = ns_bytes(s.at, s.len);
    if (made == 0) fail(E_BAD_REQUEST, "a string is not UTF-8");
    return made;
}

static id take_str(span *in) {
    span f;
    if (!take(in, &f)) return 0;
    return ns_checked(f);
}

static const char *utf8(id s) {
    const char *c = s ? SEND(const char *)(s, SEL_("UTF8String")) : 0;
    return c ? c : "";
}

/* A new object of the class, owned (+1). */
static id make(const char *class_name) {
    return SEND(id)(SEND(id)(CLASS(class_name), SEL_("alloc")), SEL_("init"));
}

static id make_frame(const char *class_name, CGRect r) {
    return SEND(id, CGRect)(SEND(id)(CLASS(class_name), SEL_("alloc")), SEL_("initWithFrame:"), r);
}

static unsigned long count_of(id array) { return array ? SEND(unsigned long)(array, SEL_("count")) : 0; }
static id at_index(id array, unsigned long i) { return SEND(id, unsigned long)(array, SEL_("objectAtIndex:"), i); }
static id mutable_array(void) { return SEND(id)(CLASS("NSMutableArray"), SEL_("array")); }
static void push(id array, id o) { SEND(void, id)(array, SEL_("addObject:"), o); }

static id dictionary(id *values, id *keys, unsigned long n) {
    return SEND(id, id *, id *, unsigned long)(CLASS("NSDictionary"), SEL_("dictionaryWithObjects:forKeys:count:"), values, keys, n);
}

static id color_of(uint32_t c) {
    return SEND(id, double, double, double, double)(CLASS("NSColor"), SEL_("colorWithSRGBRed:green:blue:alpha:"),
        (double)(c >> 24 & 255) / 255.0, (double)(c >> 16 & 255) / 255.0, (double)(c >> 8 & 255) / 255.0, (double)(c & 255) / 255.0);
}

static uint32_t packed_color(id color) {
    double r = 0, g = 0, b = 0, a = 1;
    id srgb = SEND(id)(CLASS("NSColorSpace"), SEL_("sRGBColorSpace"));
    id c = color ? SEND(id, id)(color, SEL_("colorUsingColorSpace:"), srgb) : 0;
    if (c == 0) return 0;
    SEND(void, double *, double *, double *, double *)(c, SEL_("getRed:green:blue:alpha:"), &r, &g, &b, &a);
#define CH(x) ((uint32_t)lround(fmin(fmax((x), 0.0), 1.0) * 255.0))
    return CH(r) << 24 | CH(g) << 16 | CH(b) << 8 | CH(a);
#undef CH
}

static id font_of(int64_t size, int bold) {
    double points = size > 0 ? (double)size : SEND(double)(CLASS("NSFont"), SEL_("systemFontSize"));
    return SEND(id, double)(CLASS("NSFont"), SEL_(bold ? "boldSystemFontOfSize:" : "systemFontOfSize:"), points);
}

static int is_kind_of(id o, const char *class_name) {
    return o && SEND(_Bool, id)(o, SEL_("isKindOfClass:"), CLASS(class_name));
}

/* ---- Auto Layout helpers ------------------------------------------------------------------- */

static void no_autoresizing(id v) { SEND(void, _Bool)(v, SEL_("setTranslatesAutoresizingMaskIntoConstraints:"), 0); }
static id anchor(id v, const char *name) { return SEND(id)(v, SEL_(name)); }

/* The priority is set before activation: AppKit raises if it changes between required and not
   required on an active constraint. */
static id activate(id c, float priority) {
    if (c == 0) return 0;
    SEND(void, float)(c, SEL_("setPriority:"), priority);
    SEND(void, _Bool)(c, SEL_("setActive:"), 1);
    return c;
}

enum { REL_EQ, REL_LE, REL_GE };

static id relate(id a, int rel, id b, double k, float priority) {
    static const char *const names[] = { "constraintEqualToAnchor:constant:", "constraintLessThanOrEqualToAnchor:constant:", "constraintGreaterThanOrEqualToAnchor:constant:" };
    return activate(SEND(id, id, double)(a, SEL_(names[rel]), b, k), priority);
}

static id relate_constant(id dimension, int rel, double k, float priority) {
    static const char *const names[] = { "constraintEqualToConstant:", "constraintLessThanOrEqualToConstant:", "constraintGreaterThanOrEqualToConstant:" };
    return activate(SEND(id, double)(dimension, SEL_(names[rel]), k), priority);
}

/* child inside container, inset on all sides; both must already share a superview chain. */
static void pin(id child, id container, double inset) {
    relate(anchor(child, "leadingAnchor"), REL_EQ, anchor(container, "leadingAnchor"), inset, P_REQUIRED);
    relate(anchor(child, "trailingAnchor"), REL_EQ, anchor(container, "trailingAnchor"), -inset, P_REQUIRED);
    relate(anchor(child, "topAnchor"), REL_EQ, anchor(container, "topAnchor"), inset, P_REQUIRED);
    relate(anchor(child, "bottomAnchor"), REL_EQ, anchor(container, "bottomAnchor"), -inset, P_REQUIRED);
}

static void hug(id v, float horizontal, float vertical) {
    if (horizontal > 0) SEND(void, float, long)(v, SEL_("setContentHuggingPriority:forOrientation:"), horizontal, 0L);
    if (vertical > 0) SEND(void, float, long)(v, SEL_("setContentHuggingPriority:forOrientation:"), vertical, 1L);
}

static void resist(id v, float horizontal, float vertical) {
    if (horizontal > 0) SEND(void, float, long)(v, SEL_("setContentCompressionResistancePriority:forOrientation:"), horizontal, 0L);
    if (vertical > 0) SEND(void, float, long)(v, SEL_("setContentCompressionResistancePriority:forOrientation:"), vertical, 1L);
}

/* A least size that holds unless the program asks for less (set_size), and a wish to be that
   size that gives way when there is room to grow. */
static void prefer_size(id v, double w, double h) {
    if (w > 0) {
        relate_constant(anchor(v, "widthAnchor"), REL_GE, w, P_MIN);
        relate_constant(anchor(v, "widthAnchor"), REL_EQ, w, P_GROW);
    }
    if (h > 0) {
        relate_constant(anchor(v, "heightAnchor"), REL_GE, h, P_MIN);
        relate_constant(anchor(v, "heightAnchor"), REL_EQ, h, P_GROW);
    }
}

/* ---- maps ---------------------------------------------------------------------------------- */

/* Open addressing from a 64-bit key to a pointer; NULL is an empty slot, TOMB a deleted one. */
typedef struct map_entry { uint64_t key; void *value; } map_entry;
typedef struct map { map_entry *slots; size_t room, used, dead; } map;
#define TOMB ((void *)1)

static uint64_t mix(uint64_t k) {
    k ^= k >> 33; k *= 0xff51afd7ed558ccdULL; k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ULL; k ^= k >> 33;
    return k;
}

static void *map_get(const map *m, uint64_t key) {
    size_t i;
    if (m->room == 0) return 0;
    for (i = mix(key) & (m->room - 1);; i = (i + 1) & (m->room - 1)) {
        map_entry *e = &m->slots[i];
        if (e->value == 0) return 0;
        if (e->value != TOMB && e->key == key) return e->value;
    }
}

static int map_grow(map *m) {
    size_t room = m->room ? m->room : 64, i;
    map_entry *old = m->slots, *slots;
    size_t old_room = m->room;
    while ((m->used + 1) * 2 > room) room *= 2;
    slots = (map_entry *)calloc(room, sizeof *slots);
    if (slots == 0) return 0;
    m->slots = slots;
    m->room = room;
    m->used = 0;
    m->dead = 0;
    for (i = 0; i < old_room; i++) {
        if (old[i].value != 0 && old[i].value != TOMB) {
            size_t j;
            for (j = mix(old[i].key) & (room - 1); slots[j].value != 0; j = (j + 1) & (room - 1)) {}
            slots[j] = old[i];
            m->used++;
        }
    }
    free(old);
    return 1;
}

static int map_put(map *m, uint64_t key, void *value) {
    size_t i;
    if ((m->used + m->dead + 1) * 2 > m->room && !map_grow(m)) return 0;
    for (i = mix(key) & (m->room - 1);; i = (i + 1) & (m->room - 1)) {
        map_entry *e = &m->slots[i];
        if (e->value == 0 || e->value == TOMB) {
            if (e->value == TOMB) m->dead--;
            e->key = key;
            e->value = value;
            m->used++;
            return 1;
        }
        if (e->key == key) { e->value = value; return 1; }
    }
}

static void map_del(map *m, uint64_t key, void *value) {
    size_t i;
    if (m->room == 0) return;
    for (i = mix(key) & (m->room - 1);; i = (i + 1) & (m->room - 1)) {
        map_entry *e = &m->slots[i];
        if (e->value == 0) return;
        if (e->value != TOMB && e->key == key) {
            if (e->value == value) { e->value = TOMB; m->used--; m->dead++; }
            return;
        }
    }
}

/* ---- the event queue ----------------------------------------------------------------------- */

/* f: kind, widget, value, x, y, key, modifiers. text is malloc'd (or NULL). */
typedef struct event { int64_t f[7]; char *text; size_t len; } event;

static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t q_cond = PTHREAD_COND_INITIALIZER;
static event q_ring[MAX_QUEUE];
static size_t q_head, q_count;
static int64_t q_dropped;

static int coalesces(int64_t kind) { return kind == EV_MOUSE_MOVED || kind == EV_MOUSE_DRAGGED || kind == EV_RESIZED; }

/* Takes e (and its text) over. */
static void q_push(event e) {
    pthread_mutex_lock(&q_lock);
    if (q_count > 0 && coalesces(e.f[0])) {
        event *tail = &q_ring[(q_head + q_count - 1) % MAX_QUEUE];
        if (tail->f[0] == e.f[0] && tail->f[1] == e.f[1]) {
            free(tail->text);
            *tail = e;
            pthread_mutex_unlock(&q_lock);
            return;
        }
    }
    if (q_count == MAX_QUEUE) {
        q_dropped++;
        free(e.text);
    } else {
        q_ring[(q_head + q_count) % MAX_QUEUE] = e;
        q_count++;
        pthread_cond_signal(&q_cond);
    }
    pthread_mutex_unlock(&q_lock);
}

/* The oldest event, waiting up to ms milliseconds (forever below 0). */
static int q_pop(event *out, int64_t ms) {
    int got = 0;
    pthread_mutex_lock(&q_lock);
    if (q_count == 0 && ms != 0) {
        if (ms < 0) {
            while (q_count == 0) pthread_cond_wait(&q_cond, &q_lock);
        } else {
            struct timespec until;
            clock_gettime(CLOCK_REALTIME, &until);
            until.tv_sec += (time_t)(ms / 1000);
            until.tv_nsec += (long)(ms % 1000) * 1000000L;
            if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
            while (q_count == 0) if (pthread_cond_timedwait(&q_cond, &q_lock, &until) == ETIMEDOUT) break;
        }
    }
    if (q_count > 0) {
        *out = q_ring[q_head];
        memset(&q_ring[q_head], 0, sizeof q_ring[q_head]);
        q_head = (q_head + 1) % MAX_QUEUE;
        q_count--;
        got = 1;
    }
    pthread_mutex_unlock(&q_lock);
    return got;
}

static int64_t q_dropped_count(void) {
    int64_t n;
    pthread_mutex_lock(&q_lock);
    n = q_dropped;
    pthread_mutex_unlock(&q_lock);
    return n;
}

/* 1 shift, 2 control, 4 option, 8 command, 16 caps lock; safe on any thread. */
static int64_t modifiers_now(void) {
    CGEventFlags f = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
    return ((f & kCGEventFlagMaskShift) ? 1 : 0) | ((f & kCGEventFlagMaskControl) ? 2 : 0) |
           ((f & kCGEventFlagMaskAlternate) ? 4 : 0) | ((f & kCGEventFlagMaskCommand) ? 8 : 0) |
           ((f & kCGEventFlagMaskAlphaShift) ? 16 : 0);
}

static char *copy_bytes(const char *at, size_t len) {
    char *c = (char *)malloc(len + 1);
    if (c == 0) return 0;
    if (len) memcpy(c, at, len);
    c[len] = 0;
    return c;
}

static void push_event(int64_t kind, int64_t widget, int64_t value, int64_t x, int64_t y, int64_t key, const char *text, size_t len) {
    event e;
    memset(&e, 0, sizeof e);
    e.f[0] = kind; e.f[1] = widget; e.f[2] = value; e.f[3] = x; e.f[4] = y; e.f[5] = key;
    e.f[6] = modifiers_now();
    if (text && len) {
        e.text = copy_bytes(text, len);
        e.len = e.text ? len : 0;
    }
    q_push(e);
}

/* ---- records ------------------------------------------------------------------------------- */

/* A canvas drawing op, checked and ready to draw (SPEC.md §3.11). */
enum { D_CLEAR = 1, D_FILL_RECT, D_STROKE_RECT, D_FILL_ROUND, D_FILL_OVAL, D_STROKE_OVAL, D_LINE, D_POLYGON, D_POLYLINE, D_TEXT, D_PIXELS };
typedef struct dop {
    int kind;
    double v[6];          /* x, y, w, h, then line width / radius / size, by kind */
    uint32_t color;
    double *points;       /* polygon, polyline: x0 y0 x1 y1 ... */
    size_t point_count;   /* points, not numbers */
    id text;              /* NSString, owned */
    CGImageRef image;     /* pixels, owned */
} dop;

/* Everything the wrapper made: a window, a widget, a menu item, a timer, a dialog. Records form a
   tree (window > content > children; a widget > its context menu items), so that removing one
   frees every id inside it. Each object is owned with one retain. */
typedef struct rec rec;
struct rec {
    int64_t id;               /* 0: anonymous */
    uint64_t serial;          /* never reused: async callbacks check it */
    int kind, live, enabled, closing, depth, axis, bold, repeat, has_background, shown, building, modal;
    int64_t font_size, inset, columns, selected, fires;
    uint32_t background;
    double carry_x, carry_y;  /* canvas: scroll remainders */
    id view;                  /* the view placed in the parent; a window's NSWindow */
    id inner;                 /* the control acted on (text view, table view, tab item, menu item, timer, alert, panel) */
    id body;                  /* where children go */
    id data;                  /* list items, table rows, link text, alert buttons, search text */
    id extra;                 /* link url, alert parent window */
    id menu;                  /* context menu */
    id wc, hc;                /* set_size constraints */
    id keys[4];
    int key_count;
    dop *ops;
    size_t op_count;
    rec *parent, *first, *last, *prev, *next;
};

enum { AX_NONE, AX_COLUMN, AX_ROW, AX_TABS };

static atomic_int g_display;          /* 1 once the main thread is ours and pumping */
static id g_app, g_target;            /* NSApp, the one SilicaGuiTarget */
static Class g_target_class, g_canvas_class, g_flipped_class;
static map g_ids, g_objs;             /* id -> rec, object -> rec */
static map g_serials;                 /* serial -> rec, for dialogs that answer later */
static uint64_t g_serial;
static rec g_root;                    /* windows, timers, dialogs */
static rec g_menubar;                 /* the program's menu items in the menu bar */
static id g_main_menu, g_window_item, g_user_menus, g_app_name, g_app_menu;
static id g_about_item, g_hide_item, g_quit_item;
static int g_quiet;                   /* programmatic changes send no events */
static int g_shown_any;
#ifdef SILICA_GUI_TEST_HOOKS
static int g_urls_opened;             /* the tests open no URL; they count them */
#endif

static rec *lookup(id o) { return o ? (rec *)map_get(&g_objs, (uint64_t)(uintptr_t)o) : 0; }
static rec *find_id(int64_t wid) { return wid > 0 ? (rec *)map_get(&g_ids, (uint64_t)wid) : 0; }

static int is_layout(const rec *c) { return c->kind != K_MENU_ITEM; }

static rec *first_layout(rec *p) {
    rec *c;
    for (c = p->first; c; c = c->next) if (is_layout(c)) return c;
    return 0;
}

static rec *last_layout(rec *p) {
    rec *c;
    for (c = p->last; c; c = c->prev) if (is_layout(c)) return c;
    return 0;
}

static int64_t layout_count(rec *p) {
    rec *c;
    int64_t n = 0;
    for (c = p->first; c; c = c->next) n += is_layout(c);
    return n;
}

static void link_child(rec *p, rec *c) {
    c->parent = p;
    c->prev = p->last;
    c->next = 0;
    if (p->last) p->last->next = c; else p->first = c;
    p->last = c;
}

static void unlink_rec(rec *c) {
    rec *p = c->parent;
    if (p == 0) return;
    if (c->prev) c->prev->next = c->next; else p->first = c->next;
    if (c->next) c->next->prev = c->prev; else p->last = c->prev;
    c->parent = c->prev = c->next = 0;
}

/* A new record; its id is taken at once, so that a later element of the same request with the
   same id is :duplicate_id. A failed creation destroys it, which gives the id back. */
static rec *rec_new(int kind, int64_t wid) {
    rec *r = (rec *)calloc(1, sizeof *r);
    if (r == 0) { fail(E_OUT_OF_MEMORY, "out of memory"); return 0; }
    r->kind = kind;
    r->id = wid;
    r->serial = ++g_serial;
    r->enabled = 1;
    if (wid > 0 && !map_put(&g_ids, (uint64_t)wid, r)) { free(r); fail(E_OUT_OF_MEMORY, "out of memory"); return 0; }
    return r;
}

/* Lets callbacks from o find r. */
static void rec_key(rec *r, id o) {
    if (o == 0 || r->key_count == 4) return;
    if (!map_put(&g_objs, (uint64_t)(uintptr_t)o, r)) { fail(E_OUT_OF_MEMORY, "out of memory"); return; }
    r->keys[r->key_count++] = o;
}

/* Takes the owned view over. */
static void rec_view(rec *r, id view) {
    r->view = view;
    rec_key(r, view);
}

static void set_live(rec *r) {
    rec *c;
    r->live = 1;
    for (c = r->first; c; c = c->next) set_live(c);
}

static void free_ops(dop *ops, size_t n) {
    size_t i;
    for (i = 0; i < n; i++) {
        free(ops[i].points);
        release(ops[i].text);
        if (ops[i].image) CGImageRelease(ops[i].image);
    }
    free(ops);
}

/* Frees r and everything inside it. The caller has taken its view out of its parent's. */
static void rec_destroy(rec *r) {
    int i;
    while (r->first) rec_destroy(r->first);
    switch (r->kind) {
    case K_WINDOW:
        if (r->view) {
            SEND(void, id)(r->view, SEL_("setDelegate:"), nil);
            if (!r->closing) {
                r->closing = 1;
                SEND(void, id)(r->view, SEL_("orderOut:"), nil);
                SEND(void)(r->view, SEL_("close"));
            }
            objc_autorelease(r->view);   /* it may be in the middle of closing */
            r->view = 0;
        }
        break;
    case K_TIMER:
        if (r->inner) SEND(void)(r->inner, SEL_("invalidate"));
        break;
    case K_COLOR:
        if (r->view && SEND(_Bool)(r->view, SEL_("isActive"))) SEND(void)(r->view, SEL_("deactivate"));
        break;
    case K_ALERT: case K_OPEN_PANEL: case K_SAVE_PANEL:
        map_del(&g_serials, r->serial, r);
        if (r->inner) { objc_autorelease(r->inner); r->inner = 0; }   /* it may be calling back */
        break;
    default:
        break;
    }
    for (i = 0; i < r->key_count; i++) map_del(&g_objs, (uint64_t)(uintptr_t)r->keys[i], r);
    if (r->id > 0) map_del(&g_ids, (uint64_t)r->id, r);
    free_ops(r->ops, r->op_count);
    release(r->view); release(r->inner); release(r->body); release(r->data); release(r->extra);
    release(r->menu); release(r->wc); release(r->hc);
    unlink_rec(r);
    free(r);
}

/* ---- events -------------------------------------------------------------------------------- */

/* Queues an event about r (or about the app when r is NULL). Anonymous records, records not yet
   made whole and programmatic changes send nothing. */
static void emit(int kind, rec *r, int64_t value, int64_t x, int64_t y, int64_t key, id text) {
    const char *t;
    int64_t widget = 0;
    if (g_quiet) return;
    if (r) {
        if (!r->live || r->id <= 0) return;
        widget = r->id;
    }
    t = utf8(text);
    push_event(kind, widget, value, x, y, key, t, strlen(t));
}

/* ---- placing children ---------------------------------------------------------------------- */

static int is_stack(int kind) { return kind == K_COLUMN || kind == K_ROW; }

#define NO_CUSTOM_SPACING 3.40282347e+38   /* NSStackViewSpacingUseDefault (FLT_MAX) */

/* Takes the first responder away from inside a view about to leave its window. */
static void resign_inside(id view) {
    id w, fr;
    if (view == 0) return;
    w = SEND(id)(view, SEL_("window"));
    if (w == 0) return;
    fr = SEND(id)(w, SEL_("firstResponder"));
    if (is_kind_of(fr, "NSView") && SEND(_Bool, id)(fr, SEL_("isDescendantOf:"), view))
        SEND(_Bool, id)(w, SEL_("makeFirstResponder:"), nil);
}

static void grid_rebuild(rec *p) {
    id g = p->body, row = mutable_array(), empty = SEND(id)(CLASS("NSGridCell"), SEL_("emptyContentView"));
    long n;
    int64_t k = 0;
    rec *c;
    while ((n = SEND(long)(g, SEL_("numberOfRows"))) > 0) SEND(void, long)(g, SEL_("removeRowAtIndex:"), n - 1);
    while ((n = SEND(long)(g, SEL_("numberOfColumns"))) > 0) SEND(void, long)(g, SEL_("removeColumnAtIndex:"), n - 1);
    for (c = p->first; c; c = c->next) {
        if (!is_layout(c)) continue;
        push(row, c->view);
        if (++k == p->columns) { SEND(id, id)(g, SEL_("addRowWithViews:"), row); row = mutable_array(); k = 0; }
    }
    if (k > 0) {
        for (; k < p->columns; k++) push(row, empty);
        SEND(id, id)(g, SEL_("addRowWithViews:"), row);
    }
}

/* Puts c (made, not yet placed) at the end of p's children. */
static void attach(rec *p, rec *c) {
    rec *before = last_layout(p);
    id cv = c->view;
    link_child(p, c);
    switch (p->kind) {
    case K_COLUMN: case K_ROW: {
        id stack = p->body;
        unsigned long n = count_of(SEND(id)(stack, SEL_("arrangedSubviews")));
        SEND(void, id, long)(stack, SEL_("insertArrangedSubview:atIndex:"), cv, (long)(n ? n - 1 : 0));
        if (before) SEND(void, double, id)(stack, SEL_("setCustomSpacing:afterView:"), NO_CUSTOM_SPACING, before->view);
        SEND(void, double, id)(stack, SEL_("setCustomSpacing:afterView:"), 0.0, cv);
        if (p->kind == K_COLUMN) {
            relate(anchor(cv, "widthAnchor"), REL_LE, anchor(stack, "widthAnchor"), 0, P_REQUIRED);
            relate(anchor(cv, "widthAnchor"), REL_EQ, anchor(stack, "widthAnchor"), 0, P_FILL_ACROSS);
        } else if (c->kind == K_SEPARATOR) {
            relate(anchor(cv, "heightAnchor"), REL_EQ, anchor(stack, "heightAnchor"), 0, P_FILL_ACROSS);
        }
        break;
    }
    case K_GRID:
        if (!p->building) grid_rebuild(p);
        break;
    case K_SCROLL: case K_GROUP: case K_PADDED: case K_TAB: case K_WINDOW:
        SEND(void, id)(p->body, SEL_("addSubview:"), cv);
        pin(cv, p->body, p->kind == K_PADDED ? (double)p->inset : 0.0);
        break;
    case K_TABS:
        SEND(void, id)(p->body, SEL_("addTabViewItem:"), c->inner);
        break;
    case K_SPLIT:
        SEND(void, id)(p->body, SEL_("addArrangedSubview:"), cv);
        break;
    default:
        break;
    }
}

/* Takes c out of its parent and frees it. */
static void remove_child(rec *c) {
    rec *p = c->parent;
    int was_last = p && c == last_layout(p);
    resign_inside(c->kind == K_TAB ? c->body : c->view);
    if (p && p->kind == K_TABS) {
        SEND(void, id)(p->body, SEL_("removeTabViewItem:"), c->inner);
    } else if (c->view) {
        if (p && (is_stack(p->kind) || p->kind == K_SPLIT)) SEND(void, id)(p->body, SEL_("removeArrangedSubview:"), c->view);
        SEND(void)(c->view, SEL_("removeFromSuperview"));
    }
    rec_destroy(c);
    if (p && p->kind == K_GRID) grid_rebuild(p);
    if (p && is_stack(p->kind) && was_last) {
        rec *now = last_layout(p);
        if (now) SEND(void, double, id)(p->body, SEL_("setCustomSpacing:afterView:"), 0.0, now->view);
    }
}

/* ---- parsing helpers that make things ------------------------------------------------------ */

/* An id for something new: 0 (anonymous) or 1..2^62 and not alive. */
static int take_new_id(span *in, int64_t *wid) {
    if (!take_range(in, "id", 0, MAX_ID, wid)) return 0;
    if (*wid > 0 && find_id(*wid)) return fail(E_DUPLICATE_ID, "id %lld is already in use", (long long)*wid);
    return 1;
}

/* A live record named by an id. */
static rec *take_ref(span *in) {
    int64_t wid;
    rec *r;
    if (!take_int(in, &wid)) return 0;
    if (wid < 1 || wid > MAX_ID) { fail(E_OUT_OF_RANGE, "id %lld is outside 1..2^62", (long long)wid); return 0; }
    r = find_id(wid);
    if (r == 0 || !r->live) { fail(E_UNKNOWN_ID, "no such id (%lld)", (long long)wid); return 0; }
    return r;
}

/* Entries separated by sep; a trailing separator is ignored and "" is no entries. An NSArray of
   NSStrings, autoreleased. */
static id split_text(span f, char sep, int64_t limit, const char *what) {
    id out = mutable_array();
    size_t start = 0, i;
    int64_t n = 0;
    if (memchr(f.at, 0, f.len)) { fail(E_BAD_REQUEST, "%s hold a NUL byte", what); return 0; }
    if (f.len == 0) return out;
    for (i = 0; i <= f.len; i++) {
        if (i == f.len || f.at[i] == sep) {
            id s;
            if (i == f.len && start == f.len && f.at[f.len - 1] == sep) break;   /* the trailing separator */
            if (++n > limit) { fail(E_OUT_OF_RANGE, "%s: more than %lld entries", what, (long long)limit); return 0; }
            s = ns_bytes(f.at + start, i - start);
            if (s == 0) { fail(E_BAD_REQUEST, "%s are not UTF-8", what); return 0; }
            push(out, s);
            start = i + 1;
        }
    }
    return out;
}

static id take_items(span *in, const char *what) {
    span f;
    if (!take(in, &f)) return 0;
    return split_text(f, '\n', MAX_ITEMS, what);
}

/* Table rows: an NSArray of NSArrays of columns cells (missing ones ""). */
static id table_rows(span f, unsigned long columns) {
    id lines = split_text(f, '\n', MAX_ITEMS, "rows"), rows = mutable_array();
    unsigned long i, n = count_of(lines);
    if (lines == 0) return 0;
    for (i = 0; i < n; i++) {
        id line = at_index(lines, i), cells = mutable_array();
        const char *t = utf8(line);
        span ls = { t, strlen(t) };
        size_t start = 0, j;
        unsigned long k = 0;
        for (j = 0; j <= ls.len && k < columns; j++) {
            if (j == ls.len || ls.at[j] == '\t') {
                push(cells, ns_bytes(ls.at + start, j - start));
                k++;
                start = j + 1;
            }
        }
        for (; k < columns; k++) push(cells, ns(""));
        push(rows, cells);
    }
    return rows;
}

/* The image in a file, owned, or nil with :not_found. */
static id load_image(id path) {
    struct stat st;
    id img;
    if (stat(utf8(path), &st) != 0) { fail(E_NOT_FOUND, "no file %s", utf8(path)); return 0; }
    if (!S_ISREG(st.st_mode)) { fail(E_NOT_FOUND, "%s is not a file", utf8(path)); return 0; }
    img = SEND(id, id)(SEND(id)(CLASS("NSImage"), SEL_("alloc")), SEL_("initWithContentsOfFile:"), path);
    if (img && count_of(SEND(id)(img, SEL_("representations"))) == 0) { release(img); img = 0; }
    if (img == 0) fail(E_NOT_FOUND, "%s is not an image", utf8(path));
    return img;
}

/* width x height straight-alpha RGBA, row-major from the top, as a CGImage (owned). */
static int check_pixels(int64_t w, int64_t h, size_t len) {
    if (w < 1 || h < 1 || w > MAX_PIXELS || h > MAX_PIXELS || w * h > MAX_PIXELS)
        return fail(E_OUT_OF_RANGE, "a bitmap of %lld x %lld pixels", (long long)w, (long long)h);
    if ((uint64_t)len != (uint64_t)(w * h * 4))
        return fail(E_OUT_OF_RANGE, "a bitmap of %lld x %lld pixels takes %lld bytes, not %zu", (long long)w, (long long)h, (long long)(w * h * 4), len);
    return 1;
}

static CGImageRef make_cgimage(span rgba, int64_t w, int64_t h) {
    CFDataRef data = CFDataCreate(kCFAllocatorDefault, (const UInt8 *)rgba.at, (CFIndex)rgba.len);
    CGDataProviderRef provider;
    CGColorSpaceRef space;
    CGImageRef image = 0;
    if (data == 0) { fail(E_OUT_OF_MEMORY, "out of memory"); return 0; }
    provider = CGDataProviderCreateWithCFData(data);
    space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (provider && space)
        image = CGImageCreate((size_t)w, (size_t)h, 8, 32, (size_t)w * 4, space,
                              (CGBitmapInfo)kCGImageAlphaLast | kCGBitmapByteOrderDefault, provider, 0, false, kCGRenderingIntentDefault);
    if (space) CGColorSpaceRelease(space);
    if (provider) CGDataProviderRelease(provider);
    CFRelease(data);
    if (image == 0) fail(E_OUT_OF_MEMORY, "the bitmap could not be made");
    return image;
}

static id image_of_pixels(span rgba, int64_t w, int64_t h) {
    CGImageRef cg = make_cgimage(rgba, w, h);
    id img;
    if (cg == 0) return 0;
    img = SEND(id, CGImageRef, CGSize)(SEND(id)(CLASS("NSImage"), SEL_("alloc")), SEL_("initWithCGImage:size:"), cg, CGSizeMake((double)w, (double)h));
    CGImageRelease(cg);
    if (img == 0) fail(E_OUT_OF_MEMORY, "the bitmap could not be made");
    return img;   /* owned */
}

static void set_link_title(rec *r) {
    id keys[3], values[3], title;
    keys[0] = NSForegroundColorAttributeName; values[0] = SEND(id)(CLASS("NSColor"), SEL_("linkColor"));
    keys[1] = NSUnderlineStyleAttributeName; values[1] = SEND(id, long)(CLASS("NSNumber"), SEL_("numberWithLong:"), 1L);
    keys[2] = NSFontAttributeName; values[2] = font_of(r->font_size, r->bold);
    title = SEND(id, id, id)(SEND(id)(CLASS("NSAttributedString"), SEL_("alloc")), SEL_("initWithString:attributes:"),
                             r->data ? r->data : ns(""), dictionary(values, keys, 3));
    SEND(void, id)(r->view, SEL_("setAttributedTitle:"), title);
    release(title);
}

static void set_target(id control, const char *action) {
    SEND(void, id)(control, SEL_("setTarget:"), g_target);
    SEND(void, SEL)(control, SEL_("setAction:"), SEL_(action));
}

static id make_stack(int vertical, double spacing, int depth) {
    id s = make("NSStackView"), filler = make_frame("NSView", CGRectZero);
    float strength = P_FILLER + (float)(depth < MAX_DEPTH ? depth : MAX_DEPTH) * 0.25f;
    no_autoresizing(s);
    SEND(void, long)(s, SEL_("setOrientation:"), vertical ? 1L : 0L);
    SEND(void, long)(s, SEL_("setAlignment:"), vertical ? 5L /* leading */ : 10L /* centre Y */);
    SEND(void, long)(s, SEL_("setDistribution:"), 0L /* fill */);
    SEND(void, double)(s, SEL_("setSpacing:"), spacing);
    SEND(void, edge_insets)(s, SEL_("setEdgeInsets:"), (edge_insets){ 0, 0, 0, 0 });
    SEND(void, float, long)(s, SEL_("setHuggingPriority:forOrientation:"), P_STACK_HUG, vertical ? 0L : 1L);
    no_autoresizing(filler);
    SEND(void, id)(s, SEL_("addArrangedSubview:"), filler);
    relate_constant(anchor(filler, vertical ? "heightAnchor" : "widthAnchor"), REL_EQ, 0, strength);
    relate_constant(anchor(filler, vertical ? "heightAnchor" : "widthAnchor"), REL_GE, 0, P_REQUIRED);
    release(filler);
    return s;
}

static id make_scroll(void) {
    id sv = make("NSScrollView");
    no_autoresizing(sv);
    SEND(void, _Bool)(sv, SEL_("setHasVerticalScroller:"), 1);
    SEND(void, _Bool)(sv, SEL_("setAutohidesScrollers:"), 1);
    return sv;
}

static void radio_fill(rec *r, id items) {
    id stack = r->body, views = SEND(id)(stack, SEL_("arrangedSubviews"));
    unsigned long i, n = count_of(items);
    while (count_of(views) > 0) {
        id b = at_index(views, count_of(views) - 1);
        SEND(void, id)(stack, SEL_("removeArrangedSubview:"), b);
        SEND(void)(b, SEL_("removeFromSuperview"));
        views = SEND(id)(stack, SEL_("arrangedSubviews"));
    }
    for (i = 0; i < n; i++) {
        id b = SEND(id, id, id, SEL)(CLASS("NSButton"), SEL_("radioButtonWithTitle:target:action:"), at_index(items, i), g_target, SEL_("act:"));
        SEND(void, long)(b, SEL_("setState:"), (int64_t)i == r->selected ? 1L : 0L);
        SEND(void, _Bool)(b, SEL_("setEnabled:"), r->enabled != 0);
        if (r->font_size > 0 || r->bold) SEND(void, id)(b, SEL_("setFont:"), font_of(r->font_size, r->bold));
        SEND(void, id)(stack, SEL_("addArrangedSubview:"), b);
    }
}

static void radio_select(rec *r, int64_t index) {
    id views = SEND(id)(r->body, SEL_("arrangedSubviews"));
    unsigned long i, n = count_of(views);
    r->selected = index;
    for (i = 0; i < n; i++) SEND(void, long)(at_index(views, i), SEL_("setState:"), (int64_t)i == index ? 1L : 0L);
}

static void popup_fill(id popup, id items) {
    id menu = SEND(id)(popup, SEL_("menu"));
    unsigned long i, n = count_of(items);
    SEND(void)(menu, SEL_("removeAllItems"));
    for (i = 0; i < n; i++) SEND(id, id, SEL, id)(menu, SEL_("addItemWithTitle:action:keyEquivalent:"), at_index(items, i), (SEL)0, ns(""));
}

static void segments_fill(id seg, id items) {
    unsigned long i, n = count_of(items);
    SEND(void, long)(seg, SEL_("setSegmentCount:"), (long)n);
    for (i = 0; i < n; i++) {
        SEND(void, id, long)(seg, SEL_("setLabel:forSegment:"), at_index(items, i), (long)i);
        SEND(void, double, long)(seg, SEL_("setWidth:forSegment:"), 0.0, (long)i);
    }
}

static void segments_select(id seg, int64_t index) {
    long now = SEND(long)(seg, SEL_("selectedSegment"));
    if (index < 0) {
        if (now >= 0) SEND(void, _Bool, long)(seg, SEL_("setSelected:forSegment:"), 0, now);
        SEND(void, long)(seg, SEL_("setSelectedSegment:"), -1L);
    } else SEND(void, long)(seg, SEL_("setSelectedSegment:"), (long)index);
}

static void table_select(id tv, int64_t row) {
    if (row < 0) { SEND(void, id)(tv, SEL_("deselectAll:"), nil); return; }
    SEND(void, id, _Bool)(tv, SEL_("selectRowIndexes:byExtendingSelection:"),
        SEND(id, unsigned long)(CLASS("NSIndexSet"), SEL_("indexSetWithIndex:"), (unsigned long)row), 0);
    SEND(void, long)(tv, SEL_("scrollRowToVisible:"), (long)row);
}

static id date_of(int64_t seconds) {
    return SEND(id, double)(CLASS("NSDate"), SEL_("dateWithTimeIntervalSince1970:"), (double)seconds);
}

/* ---- elements ------------------------------------------------------------------------------ */

static rec *build(span field, int depth, int axis);

/* A run of elements, each built and attached to p in turn. */
static int build_children(rec *p, span list, int depth, int axis) {
    while (list.len > 0) {
        span f;
        rec *c;
        if (!take(&list, &f)) return 0;
        if ((c = build(f, depth, axis)) == 0) return 0;
        if (axis == AX_TABS && c->kind != K_TAB) { rec_destroy(c); return fail(E_BAD_REQUEST, "the pages of tabs must be tab elements"); }
        attach(p, c);
    }
    return 1;
}

static rec *finish(rec *r) {
    if (failed()) { rec_destroy(r); return 0; }
    return r;
}

static rec *b_stack(span *in, int kind, int depth) {
    int64_t wid, spacing;
    span children;
    rec *r;
    if (!take_new_id(in, &wid) || !take_range(in, "spacing", 0, MAX_SPACING, &spacing) || !take(in, &children) || !ends(in)) return 0;
    if ((r = rec_new(kind, wid)) == 0) return 0;
    rec_view(r, make_stack(kind == K_COLUMN, (double)spacing, depth));
    r->body = retain(r->view);
    r->depth = depth;
    build_children(r, children, depth + 1, kind == K_COLUMN ? AX_COLUMN : AX_ROW);
    return finish(r);
}

static rec *b_grid(span *in, int depth) {
    int64_t wid, columns, spacing;
    span children;
    rec *r;
    id g;
    if (!take_new_id(in, &wid) || !take_range(in, "columns", 1, MAX_GRID_COLUMNS, &columns) ||
        !take_range(in, "spacing", 0, MAX_SPACING, &spacing) || !take(in, &children) || !ends(in)) return 0;
    if ((r = rec_new(K_GRID, wid)) == 0) return 0;
    g = retain(SEND(id, long, long)(CLASS("NSGridView"), SEL_("gridViewWithNumberOfColumns:rows:"), 0L, 0L));
    no_autoresizing(g);
    SEND(void, double)(g, SEL_("setRowSpacing:"), (double)spacing);
    SEND(void, double)(g, SEL_("setColumnSpacing:"), (double)spacing);
    rec_view(r, g);
    r->body = retain(g);
    r->columns = columns;
    r->depth = depth;
    r->building = 1;
    build_children(r, children, depth + 1, AX_NONE);
    r->building = 0;
    if (!failed()) grid_rebuild(r);
    return finish(r);
}

/* scroll, group, padded and tab hold one element. */
static rec *b_single(span *in, int kind, int depth) {
    int64_t wid = 0, amount = 0;
    id title = 0;
    span child;
    rec *r, *c;
    if (kind == K_SCROLL || kind == K_GROUP) { if (!take_new_id(in, &wid)) return 0; }
    if (kind == K_GROUP || kind == K_TAB) { if ((title = take_str(in)) == 0) return 0; }
    if (kind == K_PADDED && !take_range(in, "amount", 0, MAX_SIZE, &amount)) return 0;
    if (!take(in, &child) || !ends(in)) return 0;
    if ((r = rec_new(kind, wid)) == 0) return 0;
    r->depth = depth;
    if (kind == K_SCROLL) {
        id sv = make_scroll(), doc = make_frame("SilicaGuiFlipped", CGRectZero), clip;
        no_autoresizing(doc);
        SEND(void, _Bool)(sv, SEL_("setDrawsBackground:"), 0);
        SEND(void, id)(sv, SEL_("setDocumentView:"), doc);
        clip = SEND(id)(sv, SEL_("contentView"));
        relate(anchor(doc, "leadingAnchor"), REL_EQ, anchor(clip, "leadingAnchor"), 0, P_REQUIRED);
        relate(anchor(doc, "topAnchor"), REL_EQ, anchor(clip, "topAnchor"), 0, P_REQUIRED);
        relate(anchor(doc, "widthAnchor"), REL_EQ, anchor(clip, "widthAnchor"), 0, P_REQUIRED);
        prefer_size(sv, 100, 80);
        rec_view(r, sv);
        r->body = doc;
    } else if (kind == K_GROUP) {
        id box = make("NSBox");
        no_autoresizing(box);
        SEND(void, id)(box, SEL_("setTitle:"), title);
        rec_view(r, box);
        r->body = retain(SEND(id)(box, SEL_("contentView")));
    } else if (kind == K_PADDED) {
        id v = make_frame("NSView", CGRectZero);
        no_autoresizing(v);
        rec_view(r, v);
        r->body = retain(v);
        r->inset = amount;
    } else {
        id item = SEND(id, id)(SEND(id)(CLASS("NSTabViewItem"), SEL_("alloc")), SEL_("initWithIdentifier:"), title);
        id v = make_frame("NSView", CGRectMake(0, 0, 100, 100));
        SEND(void, unsigned long)(v, SEL_("setAutoresizingMask:"), 18UL);   /* width and height follow the tab view */
        SEND(void, id)(item, SEL_("setLabel:"), title);
        SEND(void, id)(item, SEL_("setView:"), v);
        r->inner = item;
        r->body = v;
    }
    if (!failed() && (c = build(child, depth + 1, AX_NONE)) != 0) attach(r, c);
    return finish(r);
}

static rec *b_tabs(span *in, int depth) {
    int64_t wid;
    span pages;
    rec *r;
    id tv;
    if (!take_new_id(in, &wid) || !take(in, &pages) || !ends(in)) return 0;
    if ((r = rec_new(K_TABS, wid)) == 0) return 0;
    tv = make("NSTabView");
    no_autoresizing(tv);
    SEND(void, id)(tv, SEL_("setDelegate:"), g_target);
    rec_view(r, tv);
    r->body = retain(tv);
    r->depth = depth;
    build_children(r, pages, depth + 1, AX_TABS);
    return finish(r);
}

static rec *b_split(span *in, int depth) {
    int64_t wid;
    int vertical;
    span children;
    rec *r;
    id sv;
    if (!take_new_id(in, &wid) || !take_bool(in, &vertical) || !take(in, &children) || !ends(in)) return 0;
    if ((r = rec_new(K_SPLIT, wid)) == 0) return 0;
    sv = make("NSSplitView");
    no_autoresizing(sv);
    SEND(void, _Bool)(sv, SEL_("setVertical:"), vertical != 0);
    SEND(void, long)(sv, SEL_("setDividerStyle:"), 2L /* thin */);
    rec_view(r, sv);
    r->body = retain(sv);
    r->depth = depth;
    build_children(r, children, depth + 1, AX_NONE);
    return finish(r);
}

static rec *b_spacer(span *in, int axis) {
    rec *r;
    id v;
    if (!ends(in) || (r = rec_new(K_SPACER, 0)) == 0) return 0;
    v = make_frame("NSView", CGRectZero);
    no_autoresizing(v);
    relate_constant(anchor(v, "widthAnchor"), REL_GE, 0, P_REQUIRED);
    relate_constant(anchor(v, "heightAnchor"), REL_GE, 0, P_REQUIRED);
    relate_constant(anchor(v, "widthAnchor"), REL_EQ, 0, P_SPACER);
    relate_constant(anchor(v, "heightAnchor"), REL_EQ, 0, P_SPACER);
    rec_view(r, v);
    r->axis = axis;
    return finish(r);
}

static rec *b_separator(span *in, int axis) {
    rec *r;
    id v;
    if (!ends(in) || (r = rec_new(K_SEPARATOR, 0)) == 0) return 0;
    v = make_frame("NSBox", axis == AX_ROW ? CGRectMake(0, 0, 1, 100) : CGRectMake(0, 0, 100, 1));
    SEND(void, unsigned long)(v, SEL_("setBoxType:"), 2UL /* separator */);
    no_autoresizing(v);
    rec_view(r, v);
    r->axis = axis;
    return finish(r);
}

/* Elements whose arguments are id and one string. */
static rec *b_text_control(span *in, int kind) {
    int64_t wid;
    id text;
    rec *r;
    id v = 0;
    if (!take_new_id(in, &wid) || (text = take_str(in)) == 0 || !ends(in)) return 0;
    if ((r = rec_new(kind, wid)) == 0) return 0;
    switch (kind) {
    case K_LABEL:
        v = retain(SEND(id, id)(CLASS("NSTextField"), SEL_("wrappingLabelWithString:"), text));
        SEND(void, _Bool)(v, SEL_("setSelectable:"), 0);
        SEND(void, unsigned long)(v, SEL_("setLineBreakMode:"), 0UL /* word wrap */);
        SEND(void, double)(v, SEL_("setPreferredMaxLayoutWidth:"), 0.0);
        hug(v, 250, 250);
        resist(v, 250, 0);
        break;
    case K_BUTTON:
        v = retain(SEND(id, id, id, SEL)(CLASS("NSButton"), SEL_("buttonWithTitle:target:action:"), text, g_target, SEL_("act:")));
        break;
    case K_SECURE: case K_SEARCH:
        v = make(kind == K_SECURE ? "NSSecureTextField" : "NSSearchField");
        SEND(void, id)(v, SEL_("setPlaceholderString:"), text);
        SEND(void, id)(v, SEL_("setDelegate:"), g_target);
        if (kind == K_SEARCH) set_target(v, "act:");
        hug(v, P_GROW, 0);
        r->data = retain(ns(""));
        break;
    case K_TEXT_AREA: {
        id sv = SEND(id)(CLASS("NSTextView"), SEL_("scrollableTextView"));
        id tv = SEND(id)(sv, SEL_("documentView"));
        v = retain(sv);
        SEND(void, unsigned long)(sv, SEL_("setBorderType:"), 2UL /* bezel */);
        SEND(void, _Bool)(tv, SEL_("setRichText:"), 0);
        SEND(void, id)(tv, SEL_("setFont:"), font_of(0, 0));
        SEND(void, id)(tv, SEL_("setString:"), text);
        SEND(void, _Bool)(tv, SEL_("setAllowsUndo:"), 1);
        SEND(void, _Bool)(tv, SEL_("setAutomaticQuoteSubstitutionEnabled:"), 0);
        SEND(void, _Bool)(tv, SEL_("setAutomaticDashSubstitutionEnabled:"), 0);
        SEND(void, id)(tv, SEL_("setDelegate:"), g_target);
        r->inner = retain(tv);
        rec_key(r, tv);
        no_autoresizing(sv);
        prefer_size(sv, 200, 80);
        break;
    }
    case K_IMAGE: {
        id img = load_image(text);
        if (img == 0) return finish(r);
        v = retain(SEND(id, id)(CLASS("NSImageView"), SEL_("imageViewWithImage:"), img));
        release(img);
        SEND(void, unsigned long)(v, SEL_("setImageScaling:"), 0UL /* proportionally down */);
        resist(v, 200, 200);
        break;
    }
    default:
        break;
    }
    if (v) {
        no_autoresizing(v);
        rec_view(r, v);
    }
    return finish(r);
}

static rec *b_text_field(span *in) {
    int64_t wid;
    id text, placeholder, v;
    rec *r;
    if (!take_new_id(in, &wid) || (text = take_str(in)) == 0 || (placeholder = take_str(in)) == 0 || !ends(in)) return 0;
    if ((r = rec_new(K_TEXT_FIELD, wid)) == 0) return 0;
    v = retain(SEND(id, id)(CLASS("NSTextField"), SEL_("textFieldWithString:"), text));
    SEND(void, id)(v, SEL_("setPlaceholderString:"), placeholder);
    SEND(void, id)(v, SEL_("setDelegate:"), g_target);
    no_autoresizing(v);
    hug(v, P_GROW, 0);
    rec_view(r, v);
    return finish(r);
}

static rec *b_checkbox(span *in) {
    int64_t wid;
    id text, v;
    int on;
    rec *r;
    if (!take_new_id(in, &wid) || (text = take_str(in)) == 0 || !take_bool(in, &on) || !ends(in)) return 0;
    if ((r = rec_new(K_CHECKBOX, wid)) == 0) return 0;
    v = retain(SEND(id, id, id, SEL)(CLASS("NSButton"), SEL_("checkboxWithTitle:target:action:"), text, g_target, SEL_("act:")));
    SEND(void, long)(v, SEL_("setState:"), on ? 1L : 0L);
    no_autoresizing(v);
    rec_view(r, v);
    return finish(r);
}

static rec *b_switch(span *in) {
    int64_t wid;
    int on;
    rec *r;
    id v;
    if (!take_new_id(in, &wid) || !take_bool(in, &on) || !ends(in)) return 0;
    if ((r = rec_new(K_SWITCH, wid)) == 0) return 0;
    v = make("NSSwitch");
    SEND(void, long)(v, SEL_("setState:"), on ? 1L : 0L);
    set_target(v, "act:");
    no_autoresizing(v);
    rec_view(r, v);
    return finish(r);
}

/* radio_group, dropdown, segmented: id, items, selected. */
static rec *b_choice(span *in, int kind) {
    int64_t wid, selected;
    id items, v;
    rec *r;
    if (!take_new_id(in, &wid) || (items = take_items(in, "items")) == 0 || !take_int(in, &selected) || !ends(in)) return 0;
    if (selected < -1 || selected >= (int64_t)count_of(items)) { fail(E_OUT_OF_RANGE, "selected %lld of %lu items", (long long)selected, count_of(items)); return 0; }
    if ((r = rec_new(kind, wid)) == 0) return 0;
    if (kind == K_RADIO) {
        v = make("NSStackView");
        SEND(void, long)(v, SEL_("setOrientation:"), 1L);
        SEND(void, long)(v, SEL_("setAlignment:"), 5L);
        SEND(void, double)(v, SEL_("setSpacing:"), 6.0);
        r->body = retain(v);
        r->selected = selected;
        rec_key(r, v);
        r->view = v;
        radio_fill(r, items);
    } else if (kind == K_DROPDOWN) {
        v = SEND(id, CGRect, _Bool)(SEND(id)(CLASS("NSPopUpButton"), SEL_("alloc")), SEL_("initWithFrame:pullsDown:"), CGRectZero, 0);
        popup_fill(v, items);
        SEND(void, long)(v, SEL_("selectItemAtIndex:"), (long)selected);
        set_target(v, "act:");
        rec_view(r, v);
    } else {
        v = retain(SEND(id, id, unsigned long, id, SEL)(CLASS("NSSegmentedControl"), SEL_("segmentedControlWithLabels:trackingMode:target:action:"),
                                                           items, 0UL, g_target, SEL_("act:")));
        segments_select(v, selected);
        rec_view(r, v);
    }
    no_autoresizing(v);
    return finish(r);
}

static rec *b_combo(span *in) {
    int64_t wid;
    id items, text, v;
    rec *r;
    if (!take_new_id(in, &wid) || (items = take_items(in, "items")) == 0 || (text = take_str(in)) == 0 || !ends(in)) return 0;
    if ((r = rec_new(K_COMBO, wid)) == 0) return 0;
    v = make("NSComboBox");
    SEND(void, _Bool)(v, SEL_("setUsesDataSource:"), 0);
    SEND(void, id)(v, SEL_("addItemsWithObjectValues:"), items);
    SEND(void, id)(v, SEL_("setStringValue:"), text);
    SEND(void, _Bool)(v, SEL_("setCompletes:"), 0);
    SEND(void, id)(v, SEL_("setDelegate:"), g_target);
    no_autoresizing(v);
    hug(v, P_GROW, 0);
    rec_view(r, v);
    return finish(r);
}

/* slider, stepper: id, min, max, value. progress: id, max, value. */
static rec *b_number(span *in, int kind) {
    int64_t wid, lo = 0, hi, value;
    rec *r;
    id v;
    if (!take_new_id(in, &wid)) return 0;
    if (kind != K_PROGRESS && !take_range(in, "min", -MAX_NUMBER, MAX_NUMBER, &lo)) return 0;
    if (!take_range(in, "max", kind == K_PROGRESS ? 0 : -MAX_NUMBER, MAX_NUMBER, &hi) || !take_int(in, &value) || !ends(in)) return 0;
    if (hi < lo) { fail(E_OUT_OF_RANGE, "max %lld is below min %lld", (long long)hi, (long long)lo); return 0; }
    if (!((value >= lo && value <= hi) || (kind == K_PROGRESS && value == -1))) {
        fail(E_OUT_OF_RANGE, "value %lld is outside %lld..%lld", (long long)value, (long long)lo, (long long)hi);
        return 0;
    }
    if ((r = rec_new(kind, wid)) == 0) return 0;
    if (kind == K_SLIDER) {
        v = retain(SEND(id, double, double, double, id, SEL)(CLASS("NSSlider"), SEL_("sliderWithValue:minValue:maxValue:target:action:"),
                                                              (double)value, (double)lo, (double)hi, g_target, SEL_("act:")));
        SEND(void, _Bool)(v, SEL_("setContinuous:"), 1);
        no_autoresizing(v);
        prefer_size(v, 160, 0);
    } else if (kind == K_STEPPER) {
        v = make("NSStepper");
        SEND(void, double)(v, SEL_("setMinValue:"), (double)lo);
        SEND(void, double)(v, SEL_("setMaxValue:"), (double)hi);
        SEND(void, double)(v, SEL_("setIncrement:"), 1.0);
        SEND(void, double)(v, SEL_("setDoubleValue:"), (double)value);
        SEND(void, _Bool)(v, SEL_("setValueWraps:"), 0);
        SEND(void, _Bool)(v, SEL_("setAutorepeat:"), 1);
        set_target(v, "act:");
        no_autoresizing(v);
    } else {
        v = make("NSProgressIndicator");
        SEND(void, unsigned long)(v, SEL_("setStyle:"), 0UL /* bar */);
        SEND(void, double)(v, SEL_("setMinValue:"), 0.0);
        SEND(void, double)(v, SEL_("setMaxValue:"), (double)hi);
        SEND(void, _Bool)(v, SEL_("setIndeterminate:"), value < 0);
        if (value >= 0) SEND(void, double)(v, SEL_("setDoubleValue:"), (double)value);
        else SEND(void, id)(v, SEL_("startAnimation:"), nil);
        no_autoresizing(v);
        prefer_size(v, 160, 0);
    }
    rec_view(r, v);
    return finish(r);
}

static rec *b_spinner(span *in) {
    int64_t wid;
    rec *r;
    id v;
    if (!take_new_id(in, &wid) || !ends(in)) return 0;
    if ((r = rec_new(K_SPINNER, wid)) == 0) return 0;
    v = make("NSProgressIndicator");
    SEND(void, unsigned long)(v, SEL_("setStyle:"), 1UL /* spinning */);
    SEND(void, _Bool)(v, SEL_("setIndeterminate:"), 1);
    SEND(void, id)(v, SEL_("startAnimation:"), nil);
    no_autoresizing(v);
    rec_view(r, v);
    return finish(r);
}

static rec *b_date(span *in) {
    int64_t wid, seconds;
    span mode;
    unsigned long elements;
    rec *r;
    id v;
    if (!take_new_id(in, &wid) || !take_range(in, "seconds", MIN_SECONDS, MAX_SECONDS, &seconds) || !take(in, &mode) || !ends(in)) return 0;
    if (is_name(mode, "date")) elements = 0x00e0;
    else if (is_name(mode, "time")) elements = 0x000e;
    else if (is_name(mode, "date_time")) elements = 0x00ee;
    else { fail(E_BAD_REQUEST, "the mode of a date_picker is date, time or date_time"); return 0; }
    if ((r = rec_new(K_DATE, wid)) == 0) return 0;
    v = make("NSDatePicker");
    SEND(void, unsigned long)(v, SEL_("setDatePickerStyle:"), 0UL /* text field and stepper */);
    SEND(void, unsigned long)(v, SEL_("setDatePickerElements:"), elements);
    SEND(void, id)(v, SEL_("setDateValue:"), date_of(seconds));
    SEND(void, _Bool)(v, SEL_("setBezeled:"), 1);
    set_target(v, "act:");
    no_autoresizing(v);
    rec_view(r, v);
    return finish(r);
}

static rec *b_color(span *in) {
    int64_t wid;
    uint32_t color;
    rec *r;
    id v;
    CGSize natural;
    if (!take_new_id(in, &wid) || !take_color(in, &color) || !ends(in)) return 0;
    if ((r = rec_new(K_COLOR, wid)) == 0) return 0;
    if (SEND(_Bool, SEL)(CLASS("NSColorWell"), SEL_("respondsToSelector:"), SEL_("colorWellWithStyle:")))
        v = retain(SEND(id, long)(CLASS("NSColorWell"), SEL_("colorWellWithStyle:"), 0L));
    else
        v = make_frame("NSColorWell", CGRectMake(0, 0, 44, 24));
    SEND(void, id)(v, SEL_("setColor:"), color_of(color));
    set_target(v, "act:");
    no_autoresizing(v);
    natural = SEND(CGSize)(v, SEL_("intrinsicContentSize"));
    if (natural.width <= 0 || natural.height <= 0) {
        relate_constant(anchor(v, "widthAnchor"), REL_EQ, 44, P_MIN);
        relate_constant(anchor(v, "heightAnchor"), REL_EQ, 24, P_MIN);
    }
    rec_view(r, v);
    return finish(r);
}

static rec *b_image_pixels(span *in) {
    int64_t wid, w, h;
    span rgba;
    rec *r;
    id v, img;
    if (!take_new_id(in, &wid) || !take_int(in, &w) || !take_int(in, &h) || !take(in, &rgba) || !ends(in)) return 0;
    if (!check_pixels(w, h, rgba.len)) return 0;
    if ((r = rec_new(K_IMAGE_PIXELS, wid)) == 0) return 0;
    if ((img = image_of_pixels(rgba, w, h)) == 0) return finish(r);
    v = retain(SEND(id, id)(CLASS("NSImageView"), SEL_("imageViewWithImage:"), img));
    release(img);
    SEND(void, unsigned long)(v, SEL_("setImageScaling:"), 0UL);
    no_autoresizing(v);
    resist(v, 200, 200);
    rec_view(r, v);
    return finish(r);
}

static id make_table(rec *r, id columns, int header) {
    id sv = make_scroll(), tv = make("NSTableView");
    unsigned long i, n = count_of(columns);
    for (i = 0; i < n; i++) {
        char name[32];
        id col;
        snprintf(name, sizeof name, "c%lu", i);
        col = SEND(id, id)(SEND(id)(CLASS("NSTableColumn"), SEL_("alloc")), SEL_("initWithIdentifier:"), ns(name));
        SEND(void, _Bool)(col, SEL_("setEditable:"), 0);
        SEND(void, id)(col, SEL_("setTitle:"), at_index(columns, i));
        SEND(void, unsigned long)(col, SEL_("setResizingMask:"), 1UL /* autoresizing */);
        SEND(void, id)(tv, SEL_("addTableColumn:"), col);
        release(col);
    }
    if (!header) SEND(void, id)(tv, SEL_("setHeaderView:"), nil);
    else SEND(void, _Bool)(tv, SEL_("setUsesAlternatingRowBackgroundColors:"), 1);
    SEND(void, _Bool)(tv, SEL_("setAllowsEmptySelection:"), 1);
    SEND(void, _Bool)(tv, SEL_("setAllowsMultipleSelection:"), 0);
    SEND(void, unsigned long)(tv, SEL_("setColumnAutoresizingStyle:"), 1UL /* uniform */);
    SEND(void, id)(tv, SEL_("setDataSource:"), g_target);
    SEND(void, id)(tv, SEL_("setDelegate:"), g_target);
    SEND(void, id)(tv, SEL_("setTarget:"), g_target);
    SEND(void, SEL)(tv, SEL_("setDoubleAction:"), SEL_("dbl:"));
    SEND(void, id)(sv, SEL_("setDocumentView:"), tv);
    SEND(void, unsigned long)(sv, SEL_("setBorderType:"), 2UL);
    prefer_size(sv, 200, 120);
    rec_view(r, sv);
    r->inner = tv;
    rec_key(r, tv);
    return tv;
}

static rec *b_list(span *in) {
    int64_t wid, selected;
    id items, tv;
    rec *r;
    if (!take_new_id(in, &wid) || (items = take_items(in, "items")) == 0 || !take_int(in, &selected) || !ends(in)) return 0;
    if (selected < -1 || selected >= (int64_t)count_of(items)) { fail(E_OUT_OF_RANGE, "selected %lld of %lu items", (long long)selected, count_of(items)); return 0; }
    if ((r = rec_new(K_LIST, wid)) == 0) return 0;
    r->data = retain(items);
    tv = make_table(r, SEND(id, id)(CLASS("NSArray"), SEL_("arrayWithObject:"), ns("")), 0);
    SEND(void)(tv, SEL_("reloadData"));
    table_select(tv, selected);
    return finish(r);
}

static rec *b_table(span *in) {
    int64_t wid;
    id columns, rows, tv;
    span rows_text;
    rec *r;
    if (!take_new_id(in, &wid) || (columns = take_items(in, "columns")) == 0 || !take(in, &rows_text) || !ends(in)) return 0;
    if (count_of(columns) > MAX_TABLE_COLUMNS) { fail(E_OUT_OF_RANGE, "more than %d columns", MAX_TABLE_COLUMNS); return 0; }
    if ((rows = table_rows(rows_text, count_of(columns))) == 0) return 0;
    if ((r = rec_new(K_TABLE, wid)) == 0) return 0;
    r->data = retain(rows);
    tv = make_table(r, columns, 1);
    SEND(void)(tv, SEL_("reloadData"));
    return finish(r);
}

static rec *b_canvas(span *in) {
    int64_t wid, w, h;
    rec *r;
    id v, area;
    if (!take_new_id(in, &wid) || !take_range(in, "width", 1, MAX_SIZE, &w) || !take_range(in, "height", 1, MAX_SIZE, &h) || !ends(in)) return 0;
    if ((r = rec_new(K_CANVAS, wid)) == 0) return 0;
    v = make_frame("SilicaGuiCanvas", CGRectMake(0, 0, (double)w, (double)h));
    no_autoresizing(v);
    r->wc = retain(relate_constant(anchor(v, "widthAnchor"), REL_EQ, (double)w, P_REQUIRED));
    r->hc = retain(relate_constant(anchor(v, "heightAnchor"), REL_EQ, (double)h, P_REQUIRED));
    /* mouse moved, active always, in the visible rect */
    area = SEND(id, CGRect, unsigned long, id, id)(SEND(id)(CLASS("NSTrackingArea"), SEL_("alloc")), SEL_("initWithRect:options:owner:userInfo:"),
                                                    CGRectZero, 0x02UL | 0x80UL | 0x200UL, v, nil);
    SEND(void, id)(v, SEL_("addTrackingArea:"), area);
    release(area);
    rec_view(r, v);
    return finish(r);
}

static rec *b_link(span *in) {
    int64_t wid;
    id text, url, v;
    rec *r;
    if (!take_new_id(in, &wid) || (text = take_str(in)) == 0 || (url = take_str(in)) == 0 || !ends(in)) return 0;
    if ((r = rec_new(K_LINK, wid)) == 0) return 0;
    v = retain(SEND(id, id, id, SEL)(CLASS("NSButton"), SEL_("buttonWithTitle:target:action:"), text, g_target, SEL_("act:")));
    SEND(void, _Bool)(v, SEL_("setBordered:"), 0);
    no_autoresizing(v);
    rec_view(r, v);
    r->data = retain(text);
    r->extra = retain(url);
    set_link_title(r);
    return finish(r);
}

/* One element field: its name, then its arguments. */
static rec *build(span field, int depth, int axis) {
    span name, *in = &field;
    rec *r = 0;
    if (depth > MAX_DEPTH) { fail(E_OUT_OF_RANGE, "elements nested deeper than %d", MAX_DEPTH); return 0; }
    if (!take(in, &name)) return 0;
    if (is_name(name, "tab") != (axis == AX_TABS)) {
        fail(E_BAD_REQUEST, axis == AX_TABS ? "the pages of tabs must be tab elements" : "tab is only for the pages of tabs");
        return 0;
    }
    if (is_name(name, "column")) r = b_stack(in, K_COLUMN, depth);
    else if (is_name(name, "row")) r = b_stack(in, K_ROW, depth);
    else if (is_name(name, "grid")) r = b_grid(in, depth);
    else if (is_name(name, "scroll")) r = b_single(in, K_SCROLL, depth);
    else if (is_name(name, "group")) r = b_single(in, K_GROUP, depth);
    else if (is_name(name, "padded")) r = b_single(in, K_PADDED, depth);
    else if (is_name(name, "tab")) r = b_single(in, K_TAB, depth);
    else if (is_name(name, "tabs")) r = b_tabs(in, depth);
    else if (is_name(name, "split")) r = b_split(in, depth);
    else if (is_name(name, "spacer")) r = b_spacer(in, axis);
    else if (is_name(name, "separator")) r = b_separator(in, axis);
    else if (is_name(name, "label")) r = b_text_control(in, K_LABEL);
    else if (is_name(name, "button")) r = b_text_control(in, K_BUTTON);
    else if (is_name(name, "secure_field")) r = b_text_control(in, K_SECURE);
    else if (is_name(name, "search_field")) r = b_text_control(in, K_SEARCH);
    else if (is_name(name, "text_area")) r = b_text_control(in, K_TEXT_AREA);
    else if (is_name(name, "image")) r = b_text_control(in, K_IMAGE);
    else if (is_name(name, "text_field")) r = b_text_field(in);
    else if (is_name(name, "checkbox")) r = b_checkbox(in);
    else if (is_name(name, "switch")) r = b_switch(in);
    else if (is_name(name, "radio_group")) r = b_choice(in, K_RADIO);
    else if (is_name(name, "dropdown")) r = b_choice(in, K_DROPDOWN);
    else if (is_name(name, "segmented")) r = b_choice(in, K_SEGMENTED);
    else if (is_name(name, "combo_box")) r = b_combo(in);
    else if (is_name(name, "slider")) r = b_number(in, K_SLIDER);
    else if (is_name(name, "stepper")) r = b_number(in, K_STEPPER);
    else if (is_name(name, "progress")) r = b_number(in, K_PROGRESS);
    else if (is_name(name, "spinner")) r = b_spinner(in);
    else if (is_name(name, "date_picker")) r = b_date(in);
    else if (is_name(name, "color_well")) r = b_color(in);
    else if (is_name(name, "image_pixels")) r = b_image_pixels(in);
    else if (is_name(name, "list")) r = b_list(in);
    else if (is_name(name, "table")) r = b_table(in);
    else if (is_name(name, "canvas")) r = b_canvas(in);
    else if (is_name(name, "link")) r = b_link(in);
    else { fail(E_BAD_REQUEST, "no element named %.*s", (int)(name.len > 40 ? 40 : name.len), name.at); return 0; }
    if (r) {
        r->depth = depth;
        if (!r->axis) r->axis = axis;
    }
    return r;
}

static int is_element_name(span name) {
    static const char *const names[] = { "column", "row", "grid", "scroll", "group", "padded", "tab", "tabs", "split", "spacer",
        "separator", "label", "button", "secure_field", "search_field", "text_area", "image", "text_field", "checkbox", "switch",
        "radio_group", "dropdown", "segmented", "combo_box", "slider", "stepper", "progress", "spinner", "date_picker",
        "color_well", "image_pixels", "list", "table", "canvas", "link" };
    size_t i;
    for (i = 0; i < sizeof names / sizeof names[0]; i++) if (is_name(name, names[i])) return 1;
    return 0;
}

/* ---- menus --------------------------------------------------------------------------------- */

static id make_menu(id title) {
    id m = SEND(id, id)(SEND(id)(CLASS("NSMenu"), SEL_("alloc")), SEL_("initWithTitle:"), title);
    SEND(void, _Bool)(m, SEL_("setAutoenablesItems:"), 0);
    return m;   /* owned */
}

/* A run of menu entries added to menu; menu items become children of owner. */
static int build_menu(span entries, id menu, rec *owner, int depth, int menus_only) {
    if (depth > MAX_DEPTH) return fail(E_OUT_OF_RANGE, "menus nested deeper than %d", MAX_DEPTH);
    while (entries.len > 0) {
        span f, name;
        if (!take(&entries, &f) || !take(&f, &name)) return 0;
        if (menus_only && !is_name(name, "menu")) return fail(E_BAD_REQUEST, "the menu bar holds only menu entries");
        if (is_name(name, "menu")) {
            id title, sub, item;
            span inner;
            if ((title = take_str(&f)) == 0 || !take(&f, &inner) || !ends(&f)) return 0;
            sub = make_menu(title);
            item = SEND(id, id, SEL, id)(SEND(id)(CLASS("NSMenuItem"), SEL_("alloc")), SEL_("initWithTitle:action:keyEquivalent:"), title, (SEL)0, ns(""));
            SEND(void, id)(item, SEL_("setSubmenu:"), sub);
            SEND(void, id)(menu, SEL_("addItem:"), item);
            release(item);
            release(sub);
            if (!build_menu(inner, sub, owner, depth + 1, 0)) return 0;
        } else if (is_name(name, "menu_item")) {
            int64_t wid;
            id title, key, item;
            rec *r;
            unsigned long n;
            if (!take_new_id(&f, &wid) || (title = take_str(&f)) == 0 || (key = take_str(&f)) == 0 || !ends(&f)) return 0;
            n = SEND(unsigned long)(key, SEL_("length"));
            if (n > 0) {
                typedef struct { unsigned long location, length; } range;
                range one = SEND(range, unsigned long)(key, SEL_("rangeOfComposedCharacterSequenceAtIndex:"), 0UL);
                if (one.length != n) return fail(E_BAD_REQUEST, "a shortcut is one character");
            }
            if ((r = rec_new(K_MENU_ITEM, wid)) == 0) return 0;
            item = SEND(id, id, SEL, id)(SEND(id)(CLASS("NSMenuItem"), SEL_("alloc")), SEL_("initWithTitle:action:keyEquivalent:"), title, SEL_("act:"), key);
            SEND(void, id)(item, SEL_("setTarget:"), g_target);
            r->inner = item;
            rec_key(r, item);
            link_child(owner, r);
            SEND(void, id)(menu, SEL_("addItem:"), item);
            if (failed()) return 0;
        } else if (is_name(name, "menu_separator")) {
            if (!ends(&f)) return 0;
            SEND(void, id)(menu, SEL_("addItem:"), SEND(id)(CLASS("NSMenuItem"), SEL_("separatorItem")));
        } else {
            return fail(E_BAD_REQUEST, "no menu entry named %.*s", (int)(name.len > 40 ? 40 : name.len), name.at);
        }
    }
    return 1;
}

/* Frees the menu item records under r (its context menu, or the menu bar's). */
static void free_menu_items(rec *r) {
    rec *c = r->first, *next;
    for (; c; c = next) {
        next = c->next;
        if (c->kind == K_MENU_ITEM) rec_destroy(c);
    }
}

/* Moves the children of from (a holder) to the end of to's. */
static void adopt_children(rec *to, rec *from) {
    while (from->first) {
        rec *c = from->first;
        unlink_rec(c);
        link_child(to, c);
    }
}

/* ---- drawing ------------------------------------------------------------------------------- */

static int take_coord(span *in, double *out) {
    int64_t v;
    if (!take_range(in, "a coordinate", -(int64_t)MAX_COORD, (int64_t)MAX_COORD, &v)) return 0;
    *out = (double)v;
    return 1;
}

static int take_extent(span *in, const char *what, int64_t hi, double *out) {
    int64_t v;
    if (!take_range(in, what, 0, hi, &v)) return 0;
    *out = (double)v;
    return 1;
}

static int take_rect(span *in, dop *d) {
    return take_coord(in, &d->v[0]) && take_coord(in, &d->v[1]) &&
           take_extent(in, "a width", (int64_t)MAX_COORD, &d->v[2]) && take_extent(in, "a height", (int64_t)MAX_COORD, &d->v[3]);
}

static int take_points(span *in, dop *d, size_t least) {
    span f;
    size_t n = 0, room = 0;
    if (!take(in, &f)) return 0;
    while (f.len > 0) {
        double v;
        if (!take_coord(&f, &v)) return 0;
        if (n == room) {
            double *grown;
            room = room ? room * 2 : 16;
            grown = (double *)realloc(d->points, room * sizeof *grown);
            if (grown == 0) return fail(E_OUT_OF_MEMORY, "out of memory");
            d->points = grown;
        }
        d->points[n++] = v;
    }
    if (n % 2 != 0) return fail(E_BAD_REQUEST, "points come in x, y pairs");
    if (n / 2 < least) return fail(E_BAD_REQUEST, "%zu points, at least %zu are needed", n / 2, least);
    d->point_count = n / 2;
    return 1;
}

/* Checks the whole list before anything is replaced; *out is owned by the caller on success. */
static int parse_ops(span list, dop **out, size_t *count) {
    dop *ops = 0;
    size_t n = 0, room = 0;
    while (list.len > 0 && !failed()) {
        span f, name;
        dop *d;
        if (!take(&list, &f) || !take(&f, &name)) break;
        if (n == room) {
            dop *grown;
            room = room ? room * 2 : 16;
            grown = (dop *)realloc(ops, room * sizeof *grown);
            if (grown == 0) { fail(E_OUT_OF_MEMORY, "out of memory"); break; }
            ops = grown;
        }
        d = &ops[n++];
        memset(d, 0, sizeof *d);
        if (is_name(name, "clear")) { d->kind = D_CLEAR; take_color(&f, &d->color); }
        else if (is_name(name, "fill_rect")) { d->kind = D_FILL_RECT; take_rect(&f, d) && take_color(&f, &d->color); }
        else if (is_name(name, "stroke_rect")) { d->kind = D_STROKE_RECT; take_rect(&f, d) && take_extent(&f, "a line width", MAX_SIZE, &d->v[4]) && take_color(&f, &d->color); }
        else if (is_name(name, "fill_round_rect")) { d->kind = D_FILL_ROUND; take_rect(&f, d) && take_extent(&f, "a radius", MAX_SIZE, &d->v[4]) && take_color(&f, &d->color); }
        else if (is_name(name, "fill_oval")) { d->kind = D_FILL_OVAL; take_rect(&f, d) && take_color(&f, &d->color); }
        else if (is_name(name, "stroke_oval")) { d->kind = D_STROKE_OVAL; take_rect(&f, d) && take_extent(&f, "a line width", MAX_SIZE, &d->v[4]) && take_color(&f, &d->color); }
        else if (is_name(name, "line")) {
            d->kind = D_LINE;
            take_coord(&f, &d->v[0]) && take_coord(&f, &d->v[1]) && take_coord(&f, &d->v[2]) && take_coord(&f, &d->v[3]) &&
                take_extent(&f, "a line width", MAX_SIZE, &d->v[4]) && take_color(&f, &d->color);
        }
        else if (is_name(name, "polygon")) { d->kind = D_POLYGON; take_points(&f, d, 3) && take_color(&f, &d->color); }
        else if (is_name(name, "polyline")) { d->kind = D_POLYLINE; take_points(&f, d, 2) && take_extent(&f, "a line width", MAX_SIZE, &d->v[4]) && take_color(&f, &d->color); }
        else if (is_name(name, "text")) {
            d->kind = D_TEXT;
            if (take_coord(&f, &d->v[0]) && take_coord(&f, &d->v[1]) && take_extent(&f, "a font size", MAX_FONT, &d->v[4]) && take_color(&f, &d->color)) {
                id s = take_str(&f);
                if (s) d->text = retain(s);
            }
        }
        else if (is_name(name, "pixels")) {
            int64_t sw, sh;
            span rgba;
            d->kind = D_PIXELS;
            if (take_rect(&f, d) && take_int(&f, &sw) && take_int(&f, &sh) && take(&f, &rgba) && check_pixels(sw, sh, rgba.len))
                d->image = make_cgimage(rgba, sw, sh);
        }
        else fail(E_BAD_REQUEST, "no drawing op named %.*s", (int)(name.len > 40 ? 40 : name.len), name.at);
        if (!failed()) ends(&f);
    }
    if (failed()) { free_ops(ops, n); return 0; }
    *out = ops;
    *count = n;
    return 1;
}

static void cg_color(CGContextRef ctx, uint32_t c, int stroke) {
    CGColorRef color = CGColorCreateSRGB((double)(c >> 24 & 255) / 255.0, (double)(c >> 16 & 255) / 255.0,
                                         (double)(c >> 8 & 255) / 255.0, (double)(c & 255) / 255.0);
    if (stroke) CGContextSetStrokeColorWithColor(ctx, color); else CGContextSetFillColorWithColor(ctx, color);
    CGColorRelease(color);
}

static void path_of_points(CGContextRef ctx, const dop *d) {
    size_t i;
    CGContextBeginPath(ctx);
    CGContextMoveToPoint(ctx, d->points[0], d->points[1]);
    for (i = 1; i < d->point_count; i++) CGContextAddLineToPoint(ctx, d->points[2 * i], d->points[2 * i + 1]);
}

static void draw_ops(rec *r, CGContextRef ctx, CGRect bounds) {
    size_t i;
    if (r->has_background) { cg_color(ctx, r->background, 0); CGContextFillRect(ctx, bounds); }
    for (i = 0; i < r->op_count; i++) {
        const dop *d = &r->ops[i];
        CGRect box = CGRectMake(d->v[0], d->v[1], d->v[2], d->v[3]);
        CGContextSaveGState(ctx);
        switch (d->kind) {
        case D_CLEAR:
            CGContextSetBlendMode(ctx, kCGBlendModeCopy);
            cg_color(ctx, d->color, 0);
            CGContextFillRect(ctx, bounds);
            break;
        case D_FILL_RECT: cg_color(ctx, d->color, 0); CGContextFillRect(ctx, box); break;
        case D_STROKE_RECT: cg_color(ctx, d->color, 1); CGContextStrokeRectWithWidth(ctx, box, d->v[4]); break;
        case D_FILL_ROUND: {
            double radius = fmin(d->v[4], fmin(d->v[2], d->v[3]) / 2);
            CGPathRef path = CGPathCreateWithRoundedRect(box, radius, radius, 0);
            cg_color(ctx, d->color, 0);
            CGContextAddPath(ctx, path);
            CGContextFillPath(ctx);
            CGPathRelease(path);
            break;
        }
        case D_FILL_OVAL: cg_color(ctx, d->color, 0); CGContextFillEllipseInRect(ctx, box); break;
        case D_STROKE_OVAL: cg_color(ctx, d->color, 1); CGContextSetLineWidth(ctx, d->v[4]); CGContextStrokeEllipseInRect(ctx, box); break;
        case D_LINE:
            cg_color(ctx, d->color, 1);
            CGContextSetLineWidth(ctx, d->v[4]);
            CGContextSetLineCap(ctx, kCGLineCapRound);
            CGContextBeginPath(ctx);
            CGContextMoveToPoint(ctx, d->v[0], d->v[1]);
            CGContextAddLineToPoint(ctx, d->v[2], d->v[3]);
            CGContextStrokePath(ctx);
            break;
        case D_POLYGON:
            cg_color(ctx, d->color, 0);
            path_of_points(ctx, d);
            CGContextClosePath(ctx);
            CGContextFillPath(ctx);
            break;
        case D_POLYLINE:
            cg_color(ctx, d->color, 1);
            CGContextSetLineWidth(ctx, d->v[4]);
            CGContextSetLineJoin(ctx, kCGLineJoinRound);
            CGContextSetLineCap(ctx, kCGLineCapRound);
            path_of_points(ctx, d);
            CGContextStrokePath(ctx);
            break;
        case D_TEXT: {
            id keys[2], values[2];
            keys[0] = NSFontAttributeName; values[0] = font_of((int64_t)d->v[4], 0);
            keys[1] = NSForegroundColorAttributeName; values[1] = color_of(d->color);
            SEND(void, CGPoint, id)(d->text, SEL_("drawAtPoint:withAttributes:"), CGPointMake(d->v[0], d->v[1]), dictionary(values, keys, 2));
            break;
        }
        case D_PIXELS:
            /* the view is flipped and CGImages are drawn bottom up: flip the box back */
            CGContextSetInterpolationQuality(ctx, kCGInterpolationNone);
            CGContextTranslateCTM(ctx, d->v[0], d->v[1] + d->v[3]);
            CGContextScaleCTM(ctx, 1, -1);
            CGContextDrawImage(ctx, CGRectMake(0, 0, d->v[2], d->v[3]), d->image);
            break;
        default:
            break;
        }
        CGContextRestoreGState(ctx);
    }
}

/* ---- callbacks ----------------------------------------------------------------------------- */

static void open_url_string(id text) {
    id url = text ? SEND(id, id)(CLASS("NSURL"), SEL_("URLWithString:"), text) : 0;
    if (url == 0) return;
#ifdef SILICA_GUI_TEST_HOOKS
    g_urls_opened++;
#else
    SEND(_Bool, id)(SEND(id)(CLASS("NSWorkspace"), SEL_("sharedWorkspace")), SEL_("openURL:"), url);
#endif
}

static int64_t rounded(double v) { return (int64_t)llround(v); }

static id text_of_field(id control) { return SEND(id)(control, SEL_("stringValue")); }

static void t_act(id self, SEL cmd, id sender) {
    rec *r = lookup(sender);
    (void)self; (void)cmd;
    if (r == 0) {
        /* a radio button: its record is the stack around it */
        id views;
        unsigned long i;
        r = is_kind_of(sender, "NSView") ? lookup(SEND(id)(sender, SEL_("superview"))) : 0;
        if (r == 0 || r->kind != K_RADIO) return;
        views = SEND(id)(r->body, SEL_("arrangedSubviews"));
        i = SEND(unsigned long, id)(views, SEL_("indexOfObjectIdenticalTo:"), sender);
        if (i >= count_of(views)) return;
        radio_select(r, (int64_t)i);
        emit(EV_SELECTED, r, (int64_t)i, 0, 0, 0, SEND(id)(sender, SEL_("title")));
        return;
    }
    switch (r->kind) {
    case K_BUTTON: case K_MENU_ITEM:
        emit(EV_CLICKED, r, 0, 0, 0, 0, nil);
        break;
    case K_LINK:
        emit(EV_CLICKED, r, 0, 0, 0, 0, nil);
        open_url_string(r->extra);
        break;
    case K_CHECKBOX: case K_SWITCH:
        emit(EV_TOGGLED, r, SEND(long)(sender, SEL_("state")) != 0, 0, 0, 0, nil);
        break;
    case K_SLIDER: case K_STEPPER:
        emit(EV_CHANGED, r, rounded(SEND(double)(sender, SEL_("doubleValue"))), 0, 0, 0, nil);
        break;
    case K_DROPDOWN:
        emit(EV_SELECTED, r, SEND(long)(sender, SEL_("indexOfSelectedItem")), 0, 0, 0, SEND(id)(sender, SEL_("titleOfSelectedItem")));
        break;
    case K_SEGMENTED: {
        long i = SEND(long)(sender, SEL_("selectedSegment"));
        emit(EV_SELECTED, r, i, 0, 0, 0, i >= 0 ? SEND(id, long)(sender, SEL_("labelForSegment:"), i) : nil);
        break;
    }
    case K_DATE: {
        id date = SEND(id)(sender, SEL_("dateValue"));
        emit(EV_CHANGED, r, date ? (int64_t)floor(SEND(double)(date, SEL_("timeIntervalSince1970"))) : 0, 0, 0, 0, nil);
        break;
    }
    case K_COLOR:
        emit(EV_CHANGED, r, packed_color(SEND(id)(sender, SEL_("color"))), 0, 0, 0, nil);
        break;
    case K_SEARCH: {
        /* the cancel button clears the field without a text change notification */
        id text = text_of_field(sender);
        if (r->data && SEND(_Bool, id)(text, SEL_("isEqualToString:"), r->data)) break;
        release(r->data);
        r->data = SEND(id)(text, SEL_("copy"));
        emit(EV_CHANGED, r, 0, 0, 0, 0, text);
        break;
    }
    default:
        break;
    }
}

static void t_double(id self, SEL cmd, id sender) {
    rec *r = lookup(sender);
    long row;
    (void)self; (void)cmd;
    if (r == 0 || (r->kind != K_LIST && r->kind != K_TABLE)) return;
    row = SEND(long)(sender, SEL_("clickedRow"));
    if (row < 0 || (unsigned long)row >= count_of(r->data)) return;
    emit(EV_ACTIVATED, r, row, 0, 0, 0, r->kind == K_LIST ? at_index(r->data, (unsigned long)row) : (count_of(at_index(r->data, (unsigned long)row)) ? at_index(at_index(r->data, (unsigned long)row), 0) : nil));
}

static void t_tick(id self, SEL cmd, id timer) {
    rec *r = lookup(timer);
    (void)self; (void)cmd;
    if (r == 0 || r->kind != K_TIMER) return;
    r->fires++;
    emit(EV_TIMER, r, r->fires, 0, 0, 0, nil);
    if (!r->repeat) rec_destroy(r);
}

static void t_text_changed(id self, SEL cmd, id note) {
    id o = SEND(id)(note, SEL_("object"));
    rec *r = lookup(o);
    (void)self; (void)cmd;
    if (r == 0) return;
    if (r->kind == K_TEXT_AREA) { emit(EV_CHANGED, r, 0, 0, 0, 0, SEND(id)(r->inner, SEL_("string"))); return; }
    if (r->kind == K_TEXT_FIELD || r->kind == K_SECURE || r->kind == K_SEARCH || r->kind == K_COMBO) {
        id text = text_of_field(o);
        if (r->kind == K_SEARCH) {
            id copy = SEND(id)(text, SEL_("copy"));
            release(r->data);
            r->data = copy;
        }
        emit(EV_CHANGED, r, 0, 0, 0, 0, text);
    }
}

static _Bool t_command(id self, SEL cmd, id control, id text_view, SEL command) {
    rec *r = lookup(control);
    (void)self; (void)cmd;
    if (r && command == SEL_("insertNewline:") && (r->kind == K_TEXT_FIELD || r->kind == K_SECURE || r->kind == K_SEARCH))
        emit(EV_SUBMITTED, r, 0, 0, 0, 0, SEND(id)(text_view, SEL_("string")));
    return 0;
}

static void t_combo_selected(id self, SEL cmd, id note) {
    id o = SEND(id)(note, SEL_("object"));
    rec *r = lookup(o);
    long i;
    id value;
    (void)self; (void)cmd;
    if (r == 0 || r->kind != K_COMBO) return;
    i = SEND(long)(o, SEL_("indexOfSelectedItem"));
    value = i >= 0 ? SEND(id)(o, SEL_("objectValueOfSelectedItem")) : nil;
    emit(EV_SELECTED, r, i, 0, 0, 0, is_kind_of(value, "NSString") ? value : nil);
}

static id row_first_text(rec *r, long row) {
    id cells;
    if (row < 0 || (unsigned long)row >= count_of(r->data)) return nil;
    if (r->kind == K_LIST) return at_index(r->data, (unsigned long)row);
    cells = at_index(r->data, (unsigned long)row);
    return count_of(cells) ? at_index(cells, 0) : nil;
}

static void t_table_selected(id self, SEL cmd, id note) {
    id o = SEND(id)(note, SEL_("object"));
    rec *r = lookup(o);
    long row;
    (void)self; (void)cmd;
    if (r == 0 || (r->kind != K_LIST && r->kind != K_TABLE)) return;
    row = SEND(long)(o, SEL_("selectedRow"));
    emit(EV_SELECTED, r, row, 0, 0, 0, row_first_text(r, row));
}

static long t_rows(id self, SEL cmd, id table) {
    rec *r = lookup(table);
    (void)self; (void)cmd;
    return r && (r->kind == K_LIST || r->kind == K_TABLE) ? (long)count_of(r->data) : 0;
}

static id t_cell(id self, SEL cmd, id table, id column, long row) {
    rec *r = lookup(table);
    unsigned long c;
    id cells;
    (void)self; (void)cmd;
    if (r == 0 || row < 0 || (unsigned long)row >= count_of(r->data)) return nil;
    if (r->kind == K_LIST) return at_index(r->data, (unsigned long)row);
    if (r->kind != K_TABLE) return nil;
    c = SEND(unsigned long, id)(SEND(id)(table, SEL_("tableColumns")), SEL_("indexOfObjectIdenticalTo:"), column);
    cells = at_index(r->data, (unsigned long)row);
    return c < count_of(cells) ? at_index(cells, c) : nil;
}

static void t_tab_selected(id self, SEL cmd, id tab_view, id item) {
    rec *r = lookup(tab_view);
    (void)self; (void)cmd;
    if (r == 0 || r->kind != K_TABS || item == 0) return;
    emit(EV_SELECTED, r, SEND(long, id)(tab_view, SEL_("indexOfTabViewItem:"), item), 0, 0, 0, SEND(id)(item, SEL_("label")));
}

static CGSize content_size(id window) {
    CGRect frame = SEND(CGRect)(window, SEL_("frame"));
    return SEND(CGRect, CGRect)(window, SEL_("contentRectForFrameRect:"), frame).size;
}

static void t_window_closing(id self, SEL cmd, id note) {
    id w = SEND(id)(note, SEL_("object"));
    rec *r = lookup(w);
    (void)self; (void)cmd;
    if (r == 0 || r->kind != K_WINDOW || r->closing) return;
    r->closing = 1;
    emit(EV_CLOSED, r, 0, 0, 0, 0, nil);
    rec_destroy(r);
}

static void t_window_resized(id self, SEL cmd, id note) {
    id w = SEND(id)(note, SEL_("object"));
    rec *r = lookup(w);
    CGSize s;
    (void)self; (void)cmd;
    if (r == 0 || r->kind != K_WINDOW || r->closing) return;
    s = content_size(w);
    emit(EV_RESIZED, r, 0, rounded(s.width), rounded(s.height), 0, nil);
}

static unsigned long t_should_terminate(id self, SEL cmd, id app) {
    (void)self; (void)cmd; (void)app;
    emit(EV_QUIT, 0, 0, 0, 0, 0, nil);
    return 0;   /* NSTerminateCancel: the program decides */
}

static _Bool yes(id self, SEL cmd) { (void)self; (void)cmd; return 1; }
static _Bool yes_for(id self, SEL cmd, id event) { (void)self; (void)cmd; (void)event; return 1; }

/* ---- the canvas view ----------------------------------------------------------------------- */

static void canvas_draw(id self, SEL cmd, CGRect dirty) {
    rec *r = lookup(self);
    id gc = SEND(id)(CLASS("NSGraphicsContext"), SEL_("currentContext"));
    CGContextRef ctx = gc ? SEND(CGContextRef)(gc, SEL_("CGContext")) : 0;
    (void)cmd; (void)dirty;
    if (r == 0 || ctx == 0) return;
    draw_ops(r, ctx, SEND(CGRect)(self, SEL_("bounds")));
}

static void canvas_mouse(id self, id event, int kind, int64_t button) {
    rec *r = lookup(self);
    CGPoint p;
    int64_t value = 0;
    if (r == 0 || event == 0) return;
    p = SEND(CGPoint)(event, SEL_("locationInWindow"));
    p = SEND(CGPoint, CGPoint, id)(self, SEL_("convertPoint:fromView:"), p, nil);
    if (kind == EV_MOUSE_DOWN) {
        id w = SEND(id)(self, SEL_("window"));
        value = SEND(long)(event, SEL_("clickCount"));
        if (w) SEND(_Bool, id)(w, SEL_("makeFirstResponder:"), self);
    }
    emit(kind, r, value, rounded(p.x), rounded(p.y), kind == EV_MOUSE_MOVED ? 0 : button, nil);
}

static void c_mouse_down(id s, SEL c, id e) { (void)c; canvas_mouse(s, e, EV_MOUSE_DOWN, 0); }
static void c_mouse_up(id s, SEL c, id e) { (void)c; canvas_mouse(s, e, EV_MOUSE_UP, 0); }
static void c_right_down(id s, SEL c, id e) {
    rec *r;
    (void)c;
    canvas_mouse(s, e, EV_MOUSE_DOWN, 1);
    r = lookup(s);
    if (r && r->menu) SEND(void, id, id, id)(CLASS("NSMenu"), SEL_("popUpContextMenu:withEvent:forView:"), r->menu, e, s);
}
static void c_right_up(id s, SEL c, id e) { (void)c; canvas_mouse(s, e, EV_MOUSE_UP, 1); }
static void c_other_down(id s, SEL c, id e) { (void)c; canvas_mouse(s, e, EV_MOUSE_DOWN, 2); }
static void c_other_up(id s, SEL c, id e) { (void)c; canvas_mouse(s, e, EV_MOUSE_UP, 2); }
static void c_moved(id s, SEL c, id e) { (void)c; canvas_mouse(s, e, EV_MOUSE_MOVED, 0); }
static void c_dragged(id s, SEL c, id e) { (void)c; canvas_mouse(s, e, EV_MOUSE_DRAGGED, 0); }
static void c_right_dragged(id s, SEL c, id e) { (void)c; canvas_mouse(s, e, EV_MOUSE_DRAGGED, 1); }
static void c_other_dragged(id s, SEL c, id e) { (void)c; canvas_mouse(s, e, EV_MOUSE_DRAGGED, 2); }

static void c_scroll(id self, SEL cmd, id event) {
    rec *r = lookup(self);
    double dx, dy, scale;
    int64_t ix, iy;
    CGPoint p;
    (void)cmd;
    if (r == 0 || event == 0) return;
    scale = SEND(_Bool)(event, SEL_("hasPreciseScrollingDeltas")) ? 1.0 : 10.0;   /* lines to points */
    dx = SEND(double)(event, SEL_("scrollingDeltaX")) * scale;
    dy = SEND(double)(event, SEL_("scrollingDeltaY")) * scale;
    if (!isfinite(dx) || !isfinite(dy)) return;
    r->carry_x += dx;
    r->carry_y += dy;
    ix = (int64_t)trunc(r->carry_x);
    iy = (int64_t)trunc(r->carry_y);
    r->carry_x -= (double)ix;
    r->carry_y -= (double)iy;
    if (ix == 0 && iy == 0) return;
    p = SEND(CGPoint)(event, SEL_("locationInWindow"));
    p = SEND(CGPoint, CGPoint, id)(self, SEL_("convertPoint:fromView:"), p, nil);
    emit(EV_SCROLLED, r, iy, rounded(p.x), rounded(p.y), ix, nil);
}

static void canvas_key(id self, id event, int kind) {
    rec *r = lookup(self);
    if (r == 0 || event == 0) return;
    emit(kind, r, kind == EV_KEY_DOWN ? SEND(_Bool)(event, SEL_("isARepeat")) : 0, 0, 0,
         (int64_t)SEND(unsigned short)(event, SEL_("keyCode")), SEND(id)(event, SEL_("characters")));
}

static void c_key_down(id s, SEL c, id e) { (void)c; canvas_key(s, e, EV_KEY_DOWN); }
static void c_key_up(id s, SEL c, id e) { (void)c; canvas_key(s, e, EV_KEY_UP); }

/* The classes, made once at start. */
static int make_classes(void) {
    Class t = objc_allocateClassPair(objc_getClass("NSObject"), "SilicaGuiTarget", 0);
    Class c = objc_allocateClassPair(objc_getClass("NSView"), "SilicaGuiCanvas", 0);
    Class f = objc_allocateClassPair(objc_getClass("NSView"), "SilicaGuiFlipped", 0);
    if (t == 0 || c == 0 || f == 0) return 0;
    class_addMethod(t, SEL_("act:"), (IMP)t_act, "v@:@");
    class_addMethod(t, SEL_("dbl:"), (IMP)t_double, "v@:@");
    class_addMethod(t, SEL_("tick:"), (IMP)t_tick, "v@:@");
    class_addMethod(t, SEL_("controlTextDidChange:"), (IMP)t_text_changed, "v@:@");
    class_addMethod(t, SEL_("textDidChange:"), (IMP)t_text_changed, "v@:@");
    class_addMethod(t, SEL_("control:textView:doCommandBySelector:"), (IMP)t_command, "B@:@@:");
    class_addMethod(t, SEL_("comboBoxSelectionDidChange:"), (IMP)t_combo_selected, "v@:@");
    class_addMethod(t, SEL_("tableViewSelectionDidChange:"), (IMP)t_table_selected, "v@:@");
    class_addMethod(t, SEL_("numberOfRowsInTableView:"), (IMP)t_rows, "q@:@");
    class_addMethod(t, SEL_("tableView:objectValueForTableColumn:row:"), (IMP)t_cell, "@@:@@q");
    class_addMethod(t, SEL_("tabView:didSelectTabViewItem:"), (IMP)t_tab_selected, "v@:@@");
    class_addMethod(t, SEL_("windowWillClose:"), (IMP)t_window_closing, "v@:@");
    class_addMethod(t, SEL_("windowDidResize:"), (IMP)t_window_resized, "v@:@");
    class_addMethod(t, SEL_("applicationShouldTerminate:"), (IMP)t_should_terminate, "Q@:@");
    objc_registerClassPair(t);

    class_addMethod(c, SEL_("drawRect:"), (IMP)canvas_draw, "v@:{CGRect={CGPoint=dd}{CGSize=dd}}");
    class_addMethod(c, SEL_("isFlipped"), (IMP)yes, "B@:");
    class_addMethod(c, SEL_("acceptsFirstResponder"), (IMP)yes, "B@:");
    class_addMethod(c, SEL_("acceptsFirstMouse:"), (IMP)yes_for, "B@:@");
    class_addMethod(c, SEL_("mouseDown:"), (IMP)c_mouse_down, "v@:@");
    class_addMethod(c, SEL_("mouseUp:"), (IMP)c_mouse_up, "v@:@");
    class_addMethod(c, SEL_("rightMouseDown:"), (IMP)c_right_down, "v@:@");
    class_addMethod(c, SEL_("rightMouseUp:"), (IMP)c_right_up, "v@:@");
    class_addMethod(c, SEL_("otherMouseDown:"), (IMP)c_other_down, "v@:@");
    class_addMethod(c, SEL_("otherMouseUp:"), (IMP)c_other_up, "v@:@");
    class_addMethod(c, SEL_("mouseMoved:"), (IMP)c_moved, "v@:@");
    class_addMethod(c, SEL_("mouseDragged:"), (IMP)c_dragged, "v@:@");
    class_addMethod(c, SEL_("rightMouseDragged:"), (IMP)c_right_dragged, "v@:@");
    class_addMethod(c, SEL_("otherMouseDragged:"), (IMP)c_other_dragged, "v@:@");
    class_addMethod(c, SEL_("scrollWheel:"), (IMP)c_scroll, "v@:@");
    class_addMethod(c, SEL_("keyDown:"), (IMP)c_key_down, "v@:@");
    class_addMethod(c, SEL_("keyUp:"), (IMP)c_key_up, "v@:@");
    objc_registerClassPair(c);

    class_addMethod(f, SEL_("isFlipped"), (IMP)yes, "B@:");
    objc_registerClassPair(f);

    g_target_class = t;
    g_canvas_class = c;
    g_flipped_class = f;
    g_target = make("SilicaGuiTarget");
    return g_target != 0;
}

/* ---- windows ------------------------------------------------------------------------------- */


static void show_window(rec *r) {
    if (!r->shown) {
        SEND(void)(r->view, SEL_("center"));
        r->shown = 1;
    }
    SEND(void, id)(r->view, SEL_("makeKeyAndOrderFront:"), nil);
    if (!g_shown_any) {
        g_shown_any = 1;
        SEND(_Bool, long)(g_app, SEL_("setActivationPolicy:"), 0L /* regular */);
        SEND(void, _Bool)(g_app, SEL_("activateIgnoringOtherApps:"), 1);
    }
}

static int wrong_kind(rec *r) { return fail(E_WRONG_KIND, "not for a %s", kind_names[r->kind]); }

static int c_window(span *in) {
    int64_t wid, w, h;
    id title, win;
    span content;
    rec *r, *c;
    if (!take_new_id(in, &wid) || (title = take_str(in)) == 0 || !take_range(in, "width", 1, MAX_SIZE, &w) ||
        !take_range(in, "height", 1, MAX_SIZE, &h) || !take(in, &content) || !ends(in)) return 0;
    if ((r = rec_new(K_WINDOW, wid)) == 0) return 0;
    if ((c = build(content, 1, AX_NONE)) == 0) { rec_destroy(r); return 0; }
    win = SEND(id, CGRect, unsigned long, unsigned long, _Bool)(SEND(id)(CLASS("NSWindow"), SEL_("alloc")),
        SEL_("initWithContentRect:styleMask:backing:defer:"), CGRectMake(0, 0, (double)w, (double)h),
        15UL /* titled, closable, miniaturizable, resizable */, 2UL /* buffered */, 0);
    if (win == 0) { rec_destroy(c); rec_destroy(r); return fail(E_OUT_OF_MEMORY, "no window could be made"); }
    SEND(void, _Bool)(win, SEL_("setReleasedWhenClosed:"), 0);
    SEND(void, id)(win, SEL_("setTitle:"), title);
    SEND(void, long)(win, SEL_("setTabbingMode:"), 2L /* disallowed */);
    SEND(void, id)(win, SEL_("setDelegate:"), g_target);
    r->view = win;
    rec_key(r, win);
    r->body = retain(SEND(id)(win, SEL_("contentView")));
    attach(r, c);
    link_child(&g_root, r);
    set_live(r);
    show_window(r);
    return !failed();
}

static rec *take_window(span *in) {
    rec *r = take_ref(in);
    if (r && r->kind != K_WINDOW) { wrong_kind(r); return 0; }
    return r;
}

static int c_close(span *in) {
    rec *r = take_window(in);
    if (!r || !ends(in)) return 0;
    rec_destroy(r);
    return 1;
}

static int c_set_min_size(span *in) {
    int64_t w, h;
    rec *r = take_window(in);
    if (!r || !take_range(in, "width", 0, MAX_SIZE, &w) || !take_range(in, "height", 0, MAX_SIZE, &h) || !ends(in)) return 0;
    SEND(void, CGSize)(r->view, SEL_("setContentMinSize:"), CGSizeMake((double)w, (double)h));
    return 1;
}

static int c_set_resizable(span *in) {
    int on;
    unsigned long mask;
    rec *r = take_window(in);
    if (!r || !take_bool(in, &on) || !ends(in)) return 0;
    mask = SEND(unsigned long)(r->view, SEL_("styleMask"));
    mask = on ? (mask | 8UL) : (mask & ~8UL);
    SEND(void, unsigned long)(r->view, SEL_("setStyleMask:"), mask);
    return 1;
}

static int c_center(span *in) {
    rec *r = take_window(in);
    if (!r || !ends(in)) return 0;
    SEND(void)(r->view, SEL_("center"));
    return 1;
}

/* ---- changing widgets ---------------------------------------------------------------------- */

static int is_container(int kind) {
    return kind == K_COLUMN || kind == K_ROW || kind == K_GRID || kind == K_SCROLL || kind == K_GROUP ||
           kind == K_TABS || kind == K_TAB || kind == K_SPLIT || kind == K_PADDED;
}

static int is_widget(int kind) {
    return kind != K_WINDOW && kind != K_MENU_ITEM && kind != K_TIMER && kind != K_ALERT &&
           kind != K_OPEN_PANEL && kind != K_SAVE_PANEL && kind != K_HOLDER && kind != K_TAB;
}

static int is_text_field(int kind) { return kind == K_TEXT_FIELD || kind == K_SECURE || kind == K_SEARCH || kind == K_COMBO; }

static int c_set_text(span *in) {
    rec *r = take_ref(in);
    id text;
    if (!r || (text = take_str(in)) == 0 || !ends(in)) return 0;
    switch (r->kind) {
    case K_LABEL: case K_TEXT_FIELD: case K_SECURE: case K_SEARCH: case K_COMBO:
        SEND(void, id)(r->view, SEL_("setStringValue:"), text);
        if (r->kind == K_SEARCH) { release(r->data); r->data = SEND(id)(text, SEL_("copy")); }
        break;
    case K_BUTTON: case K_CHECKBOX: case K_GROUP: case K_WINDOW:
        SEND(void, id)(r->view, SEL_("setTitle:"), text);
        break;
    case K_TEXT_AREA:
        SEND(void, id)(r->inner, SEL_("setString:"), text);
        break;
    case K_LINK:
        release(r->data);
        r->data = retain(text);
        set_link_title(r);
        break;
    case K_MENU_ITEM:
        SEND(void, id)(r->inner, SEL_("setTitle:"), text);
        break;
    default:
        return wrong_kind(r);
    }
    return 1;
}

static int index_ok(int64_t v, int64_t count, int none_allowed) {
    if ((v >= 0 && v < count) || (none_allowed && v == -1)) return 1;
    return fail(E_OUT_OF_RANGE, "index %lld of %lld entries", (long long)v, (long long)count);
}

static int64_t item_count(rec *r) {
    switch (r->kind) {
    case K_RADIO: return (int64_t)count_of(SEND(id)(r->body, SEL_("arrangedSubviews")));
    case K_DROPDOWN: return SEND(long)(r->view, SEL_("numberOfItems"));
    case K_COMBO: return SEND(long)(r->view, SEL_("numberOfItems"));
    case K_SEGMENTED: return SEND(long)(r->view, SEL_("segmentCount"));
    case K_LIST: case K_TABLE: return (int64_t)count_of(r->data);
    case K_TABS: return SEND(long)(r->body, SEL_("numberOfTabViewItems"));
    case K_CANVAS: return (int64_t)r->op_count;
    default: return is_container(r->kind) || r->kind == K_WINDOW ? layout_count(r) : 0;
    }
}

static int c_set_value(span *in) {
    rec *r = take_ref(in);
    int64_t v;
    if (!r || !take_int(in, &v) || !ends(in)) return 0;
    switch (r->kind) {
    case K_SLIDER: case K_STEPPER: {
        double lo = SEND(double)(r->view, SEL_("minValue")), hi = SEND(double)(r->view, SEL_("maxValue"));
        if ((double)v < lo || (double)v > hi) return fail(E_OUT_OF_RANGE, "value %lld is outside %.0f..%.0f", (long long)v, lo, hi);
        SEND(void, double)(r->view, SEL_("setDoubleValue:"), (double)v);
        break;
    }
    case K_PROGRESS: {
        double hi = SEND(double)(r->view, SEL_("maxValue"));
        if (v == -1) {
            SEND(void, _Bool)(r->view, SEL_("setIndeterminate:"), 1);
            SEND(void, id)(r->view, SEL_("startAnimation:"), nil);
        } else {
            if (v < 0 || (double)v > hi) return fail(E_OUT_OF_RANGE, "value %lld is outside 0..%.0f", (long long)v, hi);
            SEND(void, id)(r->view, SEL_("stopAnimation:"), nil);
            SEND(void, _Bool)(r->view, SEL_("setIndeterminate:"), 0);
            SEND(void, double)(r->view, SEL_("setDoubleValue:"), (double)v);
        }
        break;
    }
    case K_CHECKBOX: case K_SWITCH:
        if (v != 0 && v != 1) return fail(E_OUT_OF_RANGE, "value %lld is not 0 or 1", (long long)v);
        SEND(void, long)(r->view, SEL_("setState:"), (long)v);
        break;
    case K_RADIO:
        if (!index_ok(v, item_count(r), 1)) return 0;
        radio_select(r, v);
        break;
    case K_DROPDOWN:
        if (!index_ok(v, item_count(r), 1)) return 0;
        SEND(void, long)(r->view, SEL_("selectItemAtIndex:"), (long)v);
        break;
    case K_SEGMENTED:
        if (!index_ok(v, item_count(r), 1)) return 0;
        segments_select(r->view, v);
        break;
    case K_LIST: case K_TABLE:
        if (!index_ok(v, item_count(r), 1)) return 0;
        table_select(r->inner, v);
        break;
    case K_TABS:
        if (!index_ok(v, item_count(r), item_count(r) == 0)) return 0;
        if (v >= 0) SEND(void, long)(r->body, SEL_("selectTabViewItemAtIndex:"), (long)v);
        break;
    case K_DATE:
        if (v < MIN_SECONDS || v > MAX_SECONDS) return fail(E_OUT_OF_RANGE, "seconds %lld are outside years 1 to 9999", (long long)v);
        SEND(void, id)(r->view, SEL_("setDateValue:"), date_of(v));
        break;
    case K_COLOR:
        if (v < 0 || v > 0xFFFFFFFFLL) return fail(E_OUT_OF_RANGE, "colour %lld is outside 0..4294967295", (long long)v);
        SEND(void, id)(r->view, SEL_("setColor:"), color_of((uint32_t)v));
        break;
    default:
        return wrong_kind(r);
    }
    return 1;
}

static int c_set_items(span *in) {
    rec *r = take_ref(in);
    span f;
    id items = 0;
    if (!r || !take(in, &f) || !ends(in)) return 0;
    if (r->kind == K_TABLE) {
        id rows = table_rows(f, count_of(SEND(id)(r->inner, SEL_("tableColumns"))));
        if (rows == 0) return 0;
        release(r->data);
        r->data = retain(rows);
        SEND(void)(r->inner, SEL_("reloadData"));
        table_select(r->inner, -1);
        return 1;
    }
    if (r->kind != K_RADIO && r->kind != K_DROPDOWN && r->kind != K_COMBO && r->kind != K_SEGMENTED && r->kind != K_LIST) return wrong_kind(r);
    if ((items = split_text(f, '\n', MAX_ITEMS, "items")) == 0) return 0;
    switch (r->kind) {
    case K_RADIO:
        r->selected = count_of(items) ? 0 : -1;
        radio_fill(r, items);
        break;
    case K_DROPDOWN:
        popup_fill(r->view, items);
        SEND(void, long)(r->view, SEL_("selectItemAtIndex:"), count_of(items) ? 0L : -1L);
        break;
    case K_COMBO: {
        long now = SEND(long)(r->view, SEL_("indexOfSelectedItem"));
        if (now >= 0) SEND(void, long)(r->view, SEL_("deselectItemAtIndex:"), now);
        SEND(void)(r->view, SEL_("removeAllItems"));
        SEND(void, id)(r->view, SEL_("addItemsWithObjectValues:"), items);
        break;
    }
    case K_SEGMENTED:
        segments_fill(r->view, items);
        segments_select(r->view, count_of(items) ? 0 : -1);
        break;
    default:   /* K_LIST */
        release(r->data);
        r->data = retain(items);
        SEND(void)(r->inner, SEL_("reloadData"));
        table_select(r->inner, -1);
        break;
    }
    return 1;
}

static void enable(rec *r, int on) {
    rec *c;
    r->enabled = on;
    switch (r->kind) {
    case K_MENU_ITEM: SEND(void, _Bool)(r->inner, SEL_("setEnabled:"), on != 0); break;
    case K_TEXT_AREA: SEND(void, _Bool)(r->inner, SEL_("setEditable:"), on != 0); break;
    case K_LIST: case K_TABLE: SEND(void, _Bool)(r->inner, SEL_("setEnabled:"), on != 0); break;
    case K_RADIO: {
        id views = SEND(id)(r->body, SEL_("arrangedSubviews"));
        unsigned long i, n = count_of(views);
        for (i = 0; i < n; i++) SEND(void, _Bool)(at_index(views, i), SEL_("setEnabled:"), on != 0);
        break;
    }
    default:
        if (is_container(r->kind)) { for (c = r->first; c; c = c->next) if (is_layout(c)) enable(c, on); }
        else if (is_kind_of(r->view, "NSControl")) SEND(void, _Bool)(r->view, SEL_("setEnabled:"), on != 0);
        break;
    }
}

static int c_set_enabled(span *in) {
    rec *r = take_ref(in);
    int on;
    if (!r || !take_bool(in, &on) || !ends(in)) return 0;
    if (!is_widget(r->kind) && r->kind != K_MENU_ITEM) return wrong_kind(r);
    enable(r, on);
    return 1;
}

static int c_set_visible(span *in) {
    rec *r = take_ref(in);
    int on;
    if (!r || !take_bool(in, &on) || !ends(in)) return 0;
    if (r->kind == K_WINDOW) {
        if (on) show_window(r); else SEND(void, id)(r->view, SEL_("orderOut:"), nil);
    } else if (r->kind == K_MENU_ITEM) {
        SEND(void, _Bool)(r->inner, SEL_("setHidden:"), !on);
    } else if (is_widget(r->kind)) {
        if (!on) resign_inside(r->view);
        SEND(void, _Bool)(r->view, SEL_("setHidden:"), !on);
    } else {
        return wrong_kind(r);
    }
    return 1;
}

static int c_set_tooltip(span *in) {
    rec *r = take_ref(in);
    id text;
    if (!r || (text = take_str(in)) == 0 || !ends(in)) return 0;
    if (SEND(unsigned long)(text, SEL_("length")) == 0) text = nil;
    if (r->kind == K_MENU_ITEM) SEND(void, id)(r->inner, SEL_("setToolTip:"), text);
    else if (is_widget(r->kind)) {
        SEND(void, id)(r->view, SEL_("setToolTip:"), text);
        if (r->inner) SEND(void, id)(r->inner, SEL_("setToolTip:"), text);
    } else return wrong_kind(r);
    return 1;
}

static void replace_size(id *slot, id view, const char *dimension, int64_t v) {
    if (*slot) { SEND(void, _Bool)(*slot, SEL_("setActive:"), 0); release(*slot); *slot = 0; }
    if (v >= 0) *slot = retain(relate_constant(anchor(view, dimension), REL_EQ, (double)v, P_REQUIRED));
}

static int c_set_size(span *in) {
    rec *r = take_ref(in);
    int64_t w, h;
    if (!r || !take_range(in, "width", -1, MAX_SIZE, &w) || !take_range(in, "height", -1, MAX_SIZE, &h) || !ends(in)) return 0;
    if (r->kind == K_WINDOW) {
        CGSize now = content_size(r->view);
        if (w == 0 || h == 0) return fail(E_OUT_OF_RANGE, "a window is at least 1 x 1");
        SEND(void, CGSize)(r->view, SEL_("setContentSize:"), CGSizeMake(w < 0 ? now.width : (double)w, h < 0 ? now.height : (double)h));
        return 1;
    }
    if (!is_widget(r->kind)) return wrong_kind(r);
    replace_size(&r->wc, r->view, "widthAnchor", w);
    replace_size(&r->hc, r->view, "heightAnchor", h);
    return 1;
}

static int c_set_font(span *in) {
    rec *r = take_ref(in);
    int64_t size;
    int bold;
    id font;
    if (!r || !take_range(in, "font size", 0, MAX_FONT, &size) || !take_bool(in, &bold) || !ends(in)) return 0;
    font = font_of(size, bold);
    switch (r->kind) {
    case K_LABEL: case K_BUTTON: case K_CHECKBOX: case K_TEXT_FIELD: case K_SECURE: case K_SEARCH: case K_COMBO:
    case K_DROPDOWN: case K_SEGMENTED: case K_DATE:
        SEND(void, id)(r->view, SEL_("setFont:"), font);
        break;
    case K_TEXT_AREA: case K_LIST: case K_TABLE:
        SEND(void, id)(r->inner, SEL_("setFont:"), font);
        break;
    case K_RADIO: {
        id views = SEND(id)(r->body, SEL_("arrangedSubviews"));
        unsigned long i, n = count_of(views);
        for (i = 0; i < n; i++) SEND(void, id)(at_index(views, i), SEL_("setFont:"), font);
        break;
    }
    case K_LINK:
        r->font_size = size;
        r->bold = bold;
        set_link_title(r);
        break;
    default:
        return wrong_kind(r);
    }
    r->font_size = size;
    r->bold = bold;
    return 1;
}

static int c_set_color(span *in) {
    rec *r = take_ref(in);
    uint32_t c;
    if (!r || !take_color(in, &c) || !ends(in)) return 0;
    switch (r->kind) {
    case K_LABEL: case K_TEXT_FIELD: case K_SECURE: case K_SEARCH: case K_COMBO:
        SEND(void, id)(r->view, SEL_("setTextColor:"), color_of(c));
        break;
    case K_TEXT_AREA:
        SEND(void, id)(r->inner, SEL_("setTextColor:"), color_of(c));
        break;
    case K_CANVAS:
        r->background = c;
        r->has_background = 1;
        SEND(void, _Bool)(r->view, SEL_("setNeedsDisplay:"), 1);
        break;
    case K_COLUMN: case K_ROW: case K_PADDED: case K_GROUP: {
        id v = r->kind == K_GROUP ? r->body : r->view, layer;
        SEND(void, _Bool)(v, SEL_("setWantsLayer:"), 1);
        layer = SEND(id)(v, SEL_("layer"));
        if (layer) SEND(void, CGColorRef)(layer, SEL_("setBackgroundColor:"), SEND(CGColorRef)(color_of(c), SEL_("CGColor")));
        break;
    }
    default:
        return wrong_kind(r);
    }
    return 1;
}

static int c_set_editable(span *in) {
    rec *r = take_ref(in);
    int on;
    if (!r || !take_bool(in, &on) || !ends(in)) return 0;
    if (is_text_field(r->kind)) SEND(void, _Bool)(r->view, SEL_("setEditable:"), on != 0);
    else if (r->kind == K_TEXT_AREA) SEND(void, _Bool)(r->inner, SEL_("setEditable:"), on != 0);
    else return wrong_kind(r);
    return 1;
}

static int c_set_image(span *in) {
    rec *r = take_ref(in);
    id path, img;
    if (!r || (path = take_str(in)) == 0 || !ends(in)) return 0;
    if (r->kind != K_IMAGE) return wrong_kind(r);
    if ((img = load_image(path)) == 0) return 0;
    SEND(void, id)(r->view, SEL_("setImage:"), img);
    release(img);
    return 1;
}

static int c_set_pixels(span *in) {
    rec *r = take_ref(in);
    int64_t w, h;
    span rgba;
    id img;
    if (!r || !take_int(in, &w) || !take_int(in, &h) || !take(in, &rgba) || !ends(in)) return 0;
    if (r->kind != K_IMAGE_PIXELS) return wrong_kind(r);
    if (!check_pixels(w, h, rgba.len) || (img = image_of_pixels(rgba, w, h)) == 0) return 0;
    SEND(void, id)(r->view, SEL_("setImage:"), img);
    release(img);
    return 1;
}

static int c_focus(span *in) {
    rec *r = take_ref(in);
    id target, w;
    if (!r || !ends(in)) return 0;
    if (r->kind == K_WINDOW) { show_window(r); return 1; }
    if (!is_widget(r->kind) || is_container(r->kind) || r->kind == K_SPACER || r->kind == K_SEPARATOR) return wrong_kind(r);
    target = r->inner ? r->inner : r->view;
    if (r->kind == K_RADIO) {
        id views = SEND(id)(r->body, SEL_("arrangedSubviews"));
        if (count_of(views) == 0) return 1;
        target = at_index(views, r->selected > 0 ? (unsigned long)r->selected : 0);
    }
    w = SEND(id)(target, SEL_("window"));
    if (w) SEND(_Bool, id)(w, SEL_("makeFirstResponder:"), target);
    return 1;
}

static int c_append(span *in) {
    rec *p = take_ref(in), *c, *old;
    span f;
    int axis = AX_NONE;
    if (!p || !take(in, &f) || !ends(in)) return 0;
    switch (p->kind) {
    case K_COLUMN: axis = AX_COLUMN; break;
    case K_ROW: axis = AX_ROW; break;
    case K_TABS: axis = AX_TABS; break;
    case K_GRID: case K_SPLIT: case K_SCROLL: case K_GROUP: case K_WINDOW: break;
    default: return wrong_kind(p);
    }
    if ((c = build(f, p->kind == K_WINDOW ? 1 : p->depth + 1, axis)) == 0) return 0;
    if (p->kind == K_SCROLL || p->kind == K_GROUP || p->kind == K_WINDOW) {
        if ((old = first_layout(p)) != 0) remove_child(old);
    }
    attach(p, c);
    set_live(c);
    return 1;
}

static void end_dialog(rec *r) {
    id dialog = retain(r->inner), parent = retain(r->extra);
    int modal = r->modal;
    rec_destroy(r);   /* first: its answer, if any comes, finds nothing */
    if (dialog == 0) return;
    if (SEND(_Bool, id)(dialog, SEL_("isKindOfClass:"), CLASS("NSAlert"))) {
        id sheet = SEND(id)(dialog, SEL_("window"));
        if (parent) SEND(void, id)(parent, SEL_("endSheet:"), sheet);
        else if (modal && SEND(id)(g_app, SEL_("modalWindow")) == sheet) {
            id wake = SEND(id, unsigned long, CGPoint, unsigned long, double, long, id, short, long, long)(CLASS("NSEvent"),
                SEL_("otherEventWithType:location:modifierFlags:timestamp:windowNumber:context:subtype:data1:data2:"),
                15UL /* application defined */, CGPointZero, 0UL, 0.0, 0L, nil, (short)0, 0L, 0L);
            SEND(void, long)(g_app, SEL_("stopModalWithCode:"), -1L);
            if (wake) SEND(void, id, _Bool)(g_app, SEL_("postEvent:atStart:"), wake, 0);
        }
    } else {
        SEND(void, id)(dialog, SEL_("cancel:"), nil);
    }
    release(dialog);
    release(parent);
}

static int c_remove(span *in) {
    rec *r = take_ref(in);
    if (!r || !ends(in)) return 0;
    switch (r->kind) {
    case K_WINDOW: case K_TIMER:
        rec_destroy(r);
        break;
    case K_MENU_ITEM: {
        id menu = SEND(id)(r->inner, SEL_("menu"));
        if (menu) SEND(void, id)(menu, SEL_("removeItem:"), r->inner);
        rec_destroy(r);
        break;
    }
    case K_ALERT: case K_OPEN_PANEL: case K_SAVE_PANEL:
        end_dialog(r);
        break;
    default:
        remove_child(r);
        break;
    }
    return 1;
}

static int c_clear(span *in) {
    rec *r = take_ref(in), *c, *next;
    if (!r || !ends(in)) return 0;
    if (!is_container(r->kind) || r->kind == K_PADDED) return wrong_kind(r);
    if (r->kind == K_GRID) r->building = 1;   /* one rebuild at the end */
    for (c = r->first; c; c = next) {
        next = c->next;
        if (!is_layout(c)) continue;
        resign_inside(c->view);
        if (r->kind == K_TABS) SEND(void, id)(r->body, SEL_("removeTabViewItem:"), c->inner);
        else if (c->view) {
            if (is_stack(r->kind) || r->kind == K_SPLIT) SEND(void, id)(r->body, SEL_("removeArrangedSubview:"), c->view);
            SEND(void)(c->view, SEL_("removeFromSuperview"));
        }
        rec_destroy(c);
    }
    if (r->kind == K_GRID) { r->building = 0; grid_rebuild(r); }
    return 1;
}

static int c_draw(span *in) {
    rec *r = take_ref(in);
    span f;
    dop *ops;
    size_t n;
    if (!r || !take(in, &f) || !ends(in)) return 0;
    if (r->kind != K_CANVAS) return wrong_kind(r);
    if (!parse_ops(f, &ops, &n)) return 0;
    free_ops(r->ops, r->op_count);
    r->ops = ops;
    r->op_count = n;
    SEND(void, _Bool)(r->view, SEL_("setNeedsDisplay:"), 1);
    return 1;
}

static int c_click(span *in) {
    rec *r = take_ref(in);
    int quiet = g_quiet;
    if (!r || !ends(in)) return 0;
    g_quiet = 0;   /* a click sends its event, as the user's would */
    switch (r->kind) {
    case K_BUTTON: case K_CHECKBOX: case K_LINK:
        SEND(void, id)(r->view, SEL_("performClick:"), nil);
        break;
    case K_SWITCH:
        if (SEND(_Bool)(r->view, SEL_("isEnabled"))) {
            SEND(void, long)(r->view, SEL_("setState:"), SEND(long)(r->view, SEL_("state")) ? 0L : 1L);
            t_act(g_target, SEL_("act:"), r->view);
        }
        break;
    case K_MENU_ITEM: {
        id menu = SEND(id)(r->inner, SEL_("menu"));
        if (menu && SEND(_Bool)(r->inner, SEL_("isEnabled"))) {
            long i = SEND(long, id)(menu, SEL_("indexOfItem:"), r->inner);
            if (i >= 0) SEND(void, long)(menu, SEL_("performActionForItemAtIndex:"), i);
        }
        break;
    }
    default:
        g_quiet = quiet;
        return wrong_kind(r);
    }
    g_quiet = quiet;
    return 1;
}

/* ---- app-level commands -------------------------------------------------------------------- */

static int c_menu_bar(span *in) {
    span f;
    rec holder;
    id tmp;
    long at;
    if (!take(in, &f) || !ends(in)) return 0;
    memset(&holder, 0, sizeof holder);
    holder.kind = K_HOLDER;
    tmp = make_menu(ns(""));
    if (!build_menu(f, tmp, &holder, 1, 1)) {
        free_menu_items(&holder);
        release(tmp);
        return 0;
    }
    while (count_of(g_user_menus) > 0) {
        id item = at_index(g_user_menus, 0);
        if (SEND(id)(item, SEL_("menu")) == g_main_menu) SEND(void, id)(g_main_menu, SEL_("removeItem:"), item);
        SEND(void, unsigned long)(g_user_menus, SEL_("removeObjectAtIndex:"), 0UL);
    }
    free_menu_items(&g_menubar);
    at = SEND(long, id)(g_main_menu, SEL_("indexOfItem:"), g_window_item);
    if (at < 0) at = SEND(long)(g_main_menu, SEL_("numberOfItems"));
    while (SEND(long)(tmp, SEL_("numberOfItems")) > 0) {
        id item = retain(SEND(id, long)(tmp, SEL_("itemAtIndex:"), 0L));
        SEND(void, long)(tmp, SEL_("removeItemAtIndex:"), 0L);
        SEND(void, id, long)(g_main_menu, SEL_("insertItem:atIndex:"), item, at++);
        push(g_user_menus, item);
        release(item);
    }
    release(tmp);
    adopt_children(&g_menubar, &holder);
    set_live(&g_menubar);
    return 1;
}

static int c_context_menu(span *in) {
    rec *r = take_ref(in), holder;
    span f;
    id menu;
    if (!r || !take(in, &f) || !ends(in)) return 0;
    if (!is_widget(r->kind)) return wrong_kind(r);
    memset(&holder, 0, sizeof holder);
    holder.kind = K_HOLDER;
    menu = make_menu(ns(""));
    if (!build_menu(f, menu, &holder, 1, 0)) { free_menu_items(&holder); release(menu); return 0; }
    free_menu_items(r);
    release(r->menu);
    r->menu = 0;
    if (f.len == 0) release(menu); else r->menu = menu;
    SEND(void, id)(r->view, SEL_("setMenu:"), r->menu);
    if (r->inner && is_kind_of(r->inner, "NSView")) SEND(void, id)(r->inner, SEL_("setMenu:"), r->menu);
    adopt_children(r, &holder);
    set_live(r);
    return 1;
}

static void dialog_done(uint64_t serial, int kind, int64_t value, id text) {
    rec *r = (rec *)map_get(&g_serials, serial);
    if (r == 0) return;
    emit(kind, r, value, 0, 0, 0, text);
    map_del(&g_serials, serial, r);
    rec_destroy(r);
}

static void alert_done(uint64_t serial, long code) {
    rec *r = (rec *)map_get(&g_serials, serial);
    int64_t i = (int64_t)code - 1000;   /* NSAlertFirstButtonReturn */
    if (r == 0) return;
    if (i < 0 || i >= (int64_t)count_of(r->data)) i = -1;
    dialog_done(serial, EV_ANSWERED, i, i >= 0 ? at_index(r->data, (unsigned long)i) : nil);
}

static rec *dialog_record(int kind, int64_t wid, id object) {
    rec *r = rec_new(kind, wid);
    if (r == 0) { release(object); return 0; }
    r->inner = object;
    if (!map_put(&g_serials, r->serial, r)) { rec_destroy(r); fail(E_OUT_OF_MEMORY, "out of memory"); return 0; }
    link_child(&g_root, r);
    set_live(r);
    return r;
}

static int c_alert(span *in) {
    int64_t wid, window_id;
    span style;
    id title, message, buttons, alert;
    rec *r, *w = 0;
    unsigned long i, n;
    long alert_style;
    uint64_t serial;
    if (!take_new_id(in, &wid) || !take(in, &style) || (title = take_str(in)) == 0 || (message = take_str(in)) == 0 ||
        (buttons = take_items(in, "buttons")) == 0 || !take_int(in, &window_id) || !ends(in)) return 0;
    if (is_name(style, "warning")) alert_style = 0;
    else if (is_name(style, "info")) alert_style = 1;
    else if (is_name(style, "critical")) alert_style = 2;
    else return fail(E_BAD_REQUEST, "the style of an alert is info, warning or critical");
    if (window_id != 0) {
        if (window_id < 1 || window_id > MAX_ID) return fail(E_OUT_OF_RANGE, "window %lld is outside 1..2^62", (long long)window_id);
        w = find_id(window_id);
        if (w == 0 || !w->live) return fail(E_UNKNOWN_ID, "no such window (%lld)", (long long)window_id);
        if (w->kind != K_WINDOW) return fail(E_WRONG_KIND, "%lld is a %s, not a window", (long long)window_id, kind_names[w->kind]);
    }
    if (count_of(buttons) == 0) push(buttons, ns("OK"));
    alert = make("NSAlert");
    SEND(void, unsigned long)(alert, SEL_("setAlertStyle:"), (unsigned long)alert_style);
    SEND(void, id)(alert, SEL_("setMessageText:"), title);
    SEND(void, id)(alert, SEL_("setInformativeText:"), message);
    for (i = 0, n = count_of(buttons); i < n; i++) SEND(id, id)(alert, SEL_("addButtonWithTitle:"), at_index(buttons, i));
    if ((r = dialog_record(K_ALERT, wid, alert)) == 0) return 0;
    r->data = retain(buttons);
    serial = r->serial;
    if (w) {
        r->extra = retain(w->view);
        SEND(void, id, void (^)(long))(alert, SEL_("beginSheetModalForWindow:completionHandler:"), w->view, ^(long code) { alert_done(serial, code); });
    } else {
        /* Run from the event loop, not from inside this dispatch block, so that the main queue
           (and so every other operation) keeps being served while the alert is up. */
        CFRunLoopPerformBlock(CFRunLoopGetMain(), kCFRunLoopDefaultMode, ^{
            rec *a = (rec *)map_get(&g_serials, serial);
            id kept;
            long code;
            void *pool = objc_autoreleasePoolPush();
            if (a && a->inner) {
                kept = retain(a->inner);
                a->modal = 1;
                code = SEND(long)(kept, SEL_("runModal"));
                alert_done(serial, code);
                release(kept);
            }
            objc_autoreleasePoolPop(pool);
        });
        CFRunLoopWakeUp(CFRunLoopGetMain());
    }
    return 1;
}

static void panel_done(uint64_t serial, long response) {
    rec *r = (rec *)map_get(&g_serials, serial);
    id panel, paths = 0;
    int64_t count = 0;
    if (r == 0) return;
    panel = r->inner;
    if (response == 1 /* NSModalResponseOK */ && panel) {
        if (r->kind == K_OPEN_PANEL) {
            id urls = SEND(id)(panel, SEL_("URLs")), list = mutable_array();
            unsigned long i, n = count_of(urls);
            for (i = 0; i < n; i++) {
                id p = SEND(id)(at_index(urls, i), SEL_("path"));
                if (p) push(list, p);
            }
            count = (int64_t)count_of(list);
            paths = SEND(id, id)(list, SEL_("componentsJoinedByString:"), ns("\n"));
        } else {
            id url = SEND(id)(panel, SEL_("URL"));
            paths = url ? SEND(id)(url, SEL_("path")) : 0;
            count = paths ? 1 : 0;
        }
    }
    dialog_done(serial, EV_CHOSEN, count, paths);
}

static int c_open_panel(span *in) {
    int64_t wid;
    id title, extensions, panel, uttype = CLASS("UTType");
    int multiple, directories;
    rec *r;
    unsigned long i, n;
    uint64_t serial;
    if (!take_new_id(in, &wid) || (title = take_str(in)) == 0 || (extensions = take_items(in, "extensions")) == 0 ||
        !take_bool(in, &multiple) || !take_bool(in, &directories) || !ends(in)) return 0;
    panel = retain(SEND(id)(CLASS("NSOpenPanel"), SEL_("openPanel")));
    SEND(void, id)(panel, SEL_("setTitle:"), title);
    SEND(void, id)(panel, SEL_("setMessage:"), title);
    SEND(void, _Bool)(panel, SEL_("setAllowsMultipleSelection:"), multiple != 0);
    SEND(void, _Bool)(panel, SEL_("setCanChooseDirectories:"), directories != 0);
    SEND(void, _Bool)(panel, SEL_("setCanChooseFiles:"), directories == 0);
    n = count_of(extensions);
    if (n > 0) {
        id types = mutable_array();
        for (i = 0; i < n; i++) {
            id ext = at_index(extensions, i), t;
            if (SEND(_Bool, id)(ext, SEL_("hasPrefix:"), ns("."))) ext = SEND(id, unsigned long)(ext, SEL_("substringFromIndex:"), 1UL);
            if (SEND(unsigned long)(ext, SEL_("length")) == 0) continue;
            if (uttype) { t = SEND(id, id)(uttype, SEL_("typeWithFilenameExtension:"), ext); if (t) push(types, t); }
            else push(types, ext);
        }
        if (count_of(types) > 0) SEND(void, id)(panel, SEL_(uttype ? "setAllowedContentTypes:" : "setAllowedFileTypes:"), types);
    }
    if ((r = dialog_record(K_OPEN_PANEL, wid, panel)) == 0) return 0;
    serial = r->serial;
    SEND(void, void (^)(long))(panel, SEL_("beginWithCompletionHandler:"), ^(long response) { panel_done(serial, response); });
    return 1;
}

static int c_save_panel(span *in) {
    int64_t wid;
    id title, name, panel;
    rec *r;
    uint64_t serial;
    if (!take_new_id(in, &wid) || (title = take_str(in)) == 0 || (name = take_str(in)) == 0 || !ends(in)) return 0;
    panel = retain(SEND(id)(CLASS("NSSavePanel"), SEL_("savePanel")));
    SEND(void, id)(panel, SEL_("setTitle:"), title);
    SEND(void, id)(panel, SEL_("setMessage:"), title);
    SEND(void, id)(panel, SEL_("setNameFieldStringValue:"), name);
    if ((r = dialog_record(K_SAVE_PANEL, wid, panel)) == 0) return 0;
    serial = r->serial;
    SEND(void, void (^)(long))(panel, SEL_("beginWithCompletionHandler:"), ^(long response) { panel_done(serial, response); });
    return 1;
}

static int c_timer(span *in) {
    int64_t wid, ms;
    int repeat;
    rec *r;
    id t;
    if (!take_new_id(in, &wid) || !take_range(in, "interval_ms", 1, MAX_INTERVAL, &ms) || !take_bool(in, &repeat) || !ends(in)) return 0;
    if ((r = rec_new(K_TIMER, wid)) == 0) return 0;
    t = SEND(id, double, id, SEL, id, _Bool)(CLASS("NSTimer"), SEL_("timerWithTimeInterval:target:selector:userInfo:repeats:"),
                                             (double)ms / 1000.0, g_target, SEL_("tick:"), nil, repeat != 0);
    r->inner = retain(t);
    r->repeat = repeat;
    rec_key(r, t);
    if (failed()) { rec_destroy(r); return 0; }
    SEND(void, id, id)(SEND(id)(CLASS("NSRunLoop"), SEL_("mainRunLoop")), SEL_("addTimer:forMode:"), t, NSRunLoopCommonModes);
    link_child(&g_root, r);
    set_live(r);
    return 1;
}

static int c_set_clipboard(span *in) {
    id text, pb;
    if ((text = take_str(in)) == 0 || !ends(in)) return 0;
    pb = SEND(id)(CLASS("NSPasteboard"), SEL_("generalPasteboard"));
    SEND(long)(pb, SEL_("clearContents"));
    SEND(_Bool, id, id)(pb, SEL_("setString:forType:"), text, NSPasteboardTypeString);
    return 1;
}

static int c_open_url(span *in) {
    id text, url;
    if ((text = take_str(in)) == 0 || !ends(in)) return 0;
    url = SEND(id, id)(CLASS("NSURL"), SEL_("URLWithString:"), text);
    if (url == 0 || SEND(id)(url, SEL_("scheme")) == 0) return fail(E_BAD_REQUEST, "not a URL");
#ifdef SILICA_GUI_TEST_HOOKS
    g_urls_opened++;
#else
    if (!SEND(_Bool, id)(SEND(id)(CLASS("NSWorkspace"), SEL_("sharedWorkspace")), SEL_("openURL:"), url))
        return fail(E_IO, "no application opens it");
#endif
    return 1;
}

static int c_beep(span *in) {
    if (!ends(in)) return 0;
    NSBeep();
    return 1;
}

static id with_name(const char *prefix) { return SEND(id, id)(ns(prefix), SEL_("stringByAppendingString:"), g_app_name); }

static void title_app_menu(void) {
    SEND(void, id)(g_about_item, SEL_("setTitle:"), with_name("About "));
    SEND(void, id)(g_hide_item, SEL_("setTitle:"), with_name("Hide "));
    SEND(void, id)(g_quit_item, SEL_("setTitle:"), with_name("Quit "));
    SEND(void, id)(g_app_menu, SEL_("setTitle:"), g_app_name);
}

static int c_set_app_name(span *in) {
    id name;
    if ((name = take_str(in)) == 0 || !ends(in)) return 0;
    release(g_app_name);
    g_app_name = SEND(id)(name, SEL_("copy"));
    title_app_menu();
    return 1;
}

static id view_of(rec *r) {
    if (r->kind == K_WINDOW) return SEND(id)(r->view, SEL_("contentView"));
    return is_widget(r->kind) ? r->view : 0;
}

static void lay_out(id view) {
    id w = SEND(id)(view, SEL_("window"));
    if (w) SEND(void)(w, SEL_("layoutIfNeeded"));
    else SEND(void)(view, SEL_("layoutSubtreeIfNeeded"));
}

static int c_snapshot(span *in) {
    rec *r = take_ref(in);
    id path, view, rep, data;
    span f;
    CGRect b;
    if (!r || !take(in, &f) || !ends(in)) return 0;
    if (f.len == 0) return fail(E_BAD_REQUEST, "an empty path");
    if ((path = ns_checked(f)) == 0) return 0;
    if ((view = view_of(r)) == 0) return wrong_kind(r);
    lay_out(view);
    b = SEND(CGRect)(view, SEL_("bounds"));
    if (b.size.width < 1 || b.size.height < 1) return fail(E_OUT_OF_RANGE, "nothing to snapshot (%.0f x %.0f)", b.size.width, b.size.height);
    rep = SEND(id, CGRect)(view, SEL_("bitmapImageRepForCachingDisplayInRect:"), b);
    if (rep == 0) return fail(E_OUT_OF_MEMORY, "no bitmap for the snapshot");
    SEND(void, CGRect, id)(view, SEL_("cacheDisplayInRect:toBitmapImageRep:"), b, rep);
    /* Views draw over their window's background, which is not part of them: composite onto it,
       in the view's own appearance (light or dark), so that the picture looks like the screen. */
    {
        CGImageRef drawn = SEND(CGImageRef)(rep, SEL_("CGImage"));
        size_t pw = drawn ? CGImageGetWidth(drawn) : 0, ph = drawn ? CGImageGetHeight(drawn) : 0;
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef ctx = pw && ph && space ? CGBitmapContextCreate(0, pw, ph, 8, 0, space, (CGBitmapInfo)kCGImageAlphaPremultipliedLast) : 0;
        if (ctx) {
            __block CGColorRef back = 0;
            id appearance = SEND(id)(view, SEL_("effectiveAppearance"));
            void (^resolve)(void) = ^{ back = CGColorRetain(SEND(CGColorRef)(SEND(id)(CLASS("NSColor"), SEL_("windowBackgroundColor")), SEL_("CGColor"))); };
            if (appearance) SEND(void, void (^)(void))(appearance, SEL_("performAsCurrentDrawingAppearance:"), resolve);
            else resolve();
            if (back) { CGContextSetFillColorWithColor(ctx, back); CGContextFillRect(ctx, CGRectMake(0, 0, (double)pw, (double)ph)); CGColorRelease(back); }
            CGContextDrawImage(ctx, CGRectMake(0, 0, (double)pw, (double)ph), drawn);
            {
                CGImageRef whole = CGBitmapContextCreateImage(ctx);
                if (whole) {
                    id made = SEND(id, CGImageRef)(SEND(id)(CLASS("NSBitmapImageRep"), SEL_("alloc")), SEL_("initWithCGImage:"), whole);
                    CGImageRelease(whole);
                    if (made) rep = objc_autorelease(made);
                }
            }
            CGContextRelease(ctx);
        }
        if (space) CGColorSpaceRelease(space);
    }
    data = SEND(id, unsigned long, id)(rep, SEL_("representationUsingType:properties:"), 4UL /* PNG */, SEND(id)(CLASS("NSDictionary"), SEL_("dictionary")));
    if (data == 0) return fail(E_IO, "the snapshot could not be encoded");
    if (!SEND(_Bool, id, _Bool)(data, SEL_("writeToFile:atomically:"), path, 1)) return fail(E_IO, "could not write %s", utf8(path));
    return 1;
}

/* answer: id, button. Dismisses an open alert as if that button were pressed (for tests). */
static int c_answer(span *in) {
    rec *r = take_ref(in);
    int64_t button;
    uint64_t serial;
    id sheet;
    if (!r || !take_int(in, &button) || !ends(in)) return 0;
    if (r->kind != K_ALERT) return wrong_kind(r);
    if (button < 0 || button >= (int64_t)count_of(r->data)) return fail(E_OUT_OF_RANGE, "button %lld of %lu", (long long)button, count_of(r->data));
    serial = r->serial;
    sheet = SEND(id)(r->inner, SEL_("window"));
    g_quiet = 0;
    if (r->extra) {
        /* the completion handler answers; if AppKit calls it later, it still finds the record */
        SEND(void, id, long)(r->extra, SEL_("endSheet:returnCode:"), sheet, 1000L + (long)button);
    } else if (r->modal && SEND(id)(g_app, SEL_("modalWindow")) == sheet) {
        id wake = SEND(id, unsigned long, CGPoint, unsigned long, double, long, id, short, long, long)(CLASS("NSEvent"),
            SEL_("otherEventWithType:location:modifierFlags:timestamp:windowNumber:context:subtype:data1:data2:"),
            15UL, CGPointZero, 0UL, 0.0, 0L, nil, (short)0, 0L, 0L);
        SEND(void, long)(g_app, SEL_("stopModalWithCode:"), 1000L + (long)button);
        if (wake) SEND(void, id, _Bool)(g_app, SEL_("postEvent:atStart:"), wake, 0);
    } else {
        /* not shown yet (or under another modal alert): answer now; the pending run finds nothing */
        if (r->modal) SEND(void, id)(sheet, SEL_("orderOut:"), nil);
        alert_done(serial, 1000L + (long)button);
    }
    g_quiet = 1;
    return 1;
}

/* choose: id, paths. Dismisses an open panel as if those paths were chosen ("" cancels). */
static int c_choose(span *in) {
    rec *r = take_ref(in);
    id paths;
    unsigned long n;
    if (!r || (paths = take_items(in, "paths")) == 0 || !ends(in)) return 0;
    if (r->kind != K_OPEN_PANEL && r->kind != K_SAVE_PANEL) return wrong_kind(r);
    n = count_of(paths);
    if (r->kind == K_SAVE_PANEL && n > 1) return fail(E_OUT_OF_RANGE, "a save panel chooses one path, not %lu", n);
    if (r->kind == K_OPEN_PANEL && n > 1 && !SEND(_Bool)(r->inner, SEL_("allowsMultipleSelection")))
        return fail(E_OUT_OF_RANGE, "this open panel chooses one path, not %lu", n);
    g_quiet = 0;
    emit(EV_CHOSEN, r, (int64_t)n, 0, 0, 0, SEND(id, id)(paths, SEL_("componentsJoinedByString:"), ns("\n")));
    g_quiet = 1;
    end_dialog(r);
    return 1;
}

/* ---- apply --------------------------------------------------------------------------------- */

typedef int (*command_fn)(span *in);
static const struct { const char *name; command_fn fn; } commands[] = {
    { "window", c_window }, { "close", c_close }, { "set_min_size", c_set_min_size }, { "set_resizable", c_set_resizable },
    { "center", c_center }, { "set_text", c_set_text }, { "set_value", c_set_value }, { "set_items", c_set_items },
    { "set_enabled", c_set_enabled }, { "set_visible", c_set_visible }, { "set_tooltip", c_set_tooltip },
    { "set_size", c_set_size }, { "set_font", c_set_font }, { "set_color", c_set_color }, { "set_editable", c_set_editable },
    { "set_image", c_set_image }, { "set_pixels", c_set_pixels }, { "focus", c_focus }, { "append", c_append },
    { "remove", c_remove }, { "clear", c_clear }, { "draw", c_draw }, { "click", c_click }, { "menu_bar", c_menu_bar },
    { "context_menu", c_context_menu }, { "alert", c_alert }, { "open_panel", c_open_panel }, { "save_panel", c_save_panel },
    { "timer", c_timer }, { "set_clipboard", c_set_clipboard }, { "open_url", c_open_url }, { "beep", c_beep },
    { "set_app_name", c_set_app_name }, { "snapshot", c_snapshot }, { "answer", c_answer }, { "choose", c_choose },
};

static void run_command(span name, span *body) {
    size_t i;
    for (i = 0; i < sizeof commands / sizeof commands[0]; i++) {
        if (is_name(name, commands[i].name)) { commands[i].fn(body); return; }
    }
    if (is_element_name(name)) fail(E_BAD_REQUEST, "an element goes in a window or through append, not alone");
    else fail(E_BAD_REQUEST, "no command named %.*s", (int)(name.len > 40 ? 40 : name.len), name.at);
}

/* Each command in turn, stopping at the first that fails (SPEC.md §3.13). */
static void do_apply(span *in) {
    int64_t ran = 0, position = 0;
    span command = { 0, 0 }, name = { 0, 0 };
    int named = 0;
    while (in->len > 0) {
        span body;
        position++;
        named = 0;
        if (!take(in, &command)) break;
        body = command;
        if (!take(&body, &name)) break;
        named = 1;
        run_command(name, &body);
        if (failed()) break;
        ran++;
    }
    S->value = ran;
    if (failed()) {
        /* name the command: "set_value 7: <reason>" */
        buffer why = S->text, text = { 0 };
        char head[96];
        int64_t first = 0;
        span rest = command, f;
        int has_id = 0;
        if (named && take(&rest, &f) && take(&rest, &f) && parse_int(f, &first)) has_id = 1;
        if (named) snprintf(head, sizeof head, has_id ? "%.*s %lld: " : "%.*s: ", (int)(name.len > 40 ? 40 : name.len), name.at, (long long)first);
        else snprintf(head, sizeof head, "command %lld: ", (long long)position);
        put(&text, head, strlen(head));
        put(&text, why.at, why.len);
        if (!text.failed) { free(why.at); S->text = text; } else free(text.at);
        put_int(&S->info, position);
    }
}

/* ---- queries ------------------------------------------------------------------------------- */

static id text_of(rec *r) {
    switch (r->kind) {
    case K_LABEL: case K_TEXT_FIELD: case K_SECURE: case K_SEARCH: case K_COMBO:
        return SEND(id)(r->view, SEL_("stringValue"));
    case K_BUTTON: case K_CHECKBOX: case K_GROUP: case K_WINDOW:
        return SEND(id)(r->view, SEL_("title"));
    case K_LINK: return r->data;
    case K_TEXT_AREA: return SEND(id)(r->inner, SEL_("string"));
    case K_MENU_ITEM: return SEND(id)(r->inner, SEL_("title"));
    case K_DROPDOWN: return SEND(id)(r->view, SEL_("titleOfSelectedItem"));
    case K_SEGMENTED: {
        long i = SEND(long)(r->view, SEL_("selectedSegment"));
        return i >= 0 ? SEND(id, long)(r->view, SEL_("labelForSegment:"), i) : nil;
    }
    case K_RADIO: {
        id views = SEND(id)(r->body, SEL_("arrangedSubviews"));
        return r->selected >= 0 && (unsigned long)r->selected < count_of(views) ? SEND(id)(at_index(views, (unsigned long)r->selected), SEL_("title")) : nil;
    }
    case K_LIST: case K_TABLE: return row_first_text(r, SEND(long)(r->inner, SEL_("selectedRow")));
    case K_TABS: {
        id item = SEND(id)(r->body, SEL_("selectedTabViewItem"));
        return item ? SEND(id)(item, SEL_("label")) : nil;
    }
    default: return nil;
    }
}

static int64_t value_of(rec *r) {
    switch (r->kind) {
    case K_SLIDER: case K_STEPPER: return rounded(SEND(double)(r->view, SEL_("doubleValue")));
    case K_PROGRESS: return SEND(_Bool)(r->view, SEL_("isIndeterminate")) ? -1 : rounded(SEND(double)(r->view, SEL_("doubleValue")));
    case K_CHECKBOX: case K_SWITCH: return SEND(long)(r->view, SEL_("state")) != 0;
    case K_RADIO: return r->selected;
    case K_DROPDOWN: return SEND(long)(r->view, SEL_("indexOfSelectedItem"));
    case K_COMBO: return SEND(long)(r->view, SEL_("indexOfSelectedItem"));
    case K_SEGMENTED: return SEND(long)(r->view, SEL_("selectedSegment"));
    case K_LIST: case K_TABLE: return SEND(long)(r->inner, SEL_("selectedRow"));
    case K_TABS: {
        id item = SEND(id)(r->body, SEL_("selectedTabViewItem"));
        return item ? SEND(long, id)(r->body, SEL_("indexOfTabViewItem:"), item) : -1;
    }
    case K_DATE: {
        id d = SEND(id)(r->view, SEL_("dateValue"));
        return d ? (int64_t)floor(SEND(double)(d, SEL_("timeIntervalSince1970"))) : 0;
    }
    case K_COLOR: return packed_color(SEND(id)(r->view, SEL_("color")));
    case K_TIMER: return r->fires;
    default: return 0;
    }
}

static double primary_screen_height(void) {
    id screens = SEND(id)(CLASS("NSScreen"), SEL_("screens"));
    return count_of(screens) ? SEND(CGRect)(at_index(screens, 0), SEL_("frame")).size.height : 0;
}

static void frame_of(rec *r, int64_t out[4]) {
    memset(out, 0, 4 * sizeof out[0]);
    if (r->kind == K_WINDOW) {
        CGRect f = SEND(CGRect)(r->view, SEL_("frame"));
        CGSize s = content_size(r->view);
        out[0] = rounded(f.origin.x);
        out[1] = rounded(primary_screen_height() - (f.origin.y + f.size.height));
        out[2] = rounded(s.width);
        out[3] = rounded(s.height);
    } else if (is_widget(r->kind) && r->view) {
        id v = r->view, w = SEND(id)(v, SEL_("window"));
        CGRect f;
        lay_out(v);
        if (w) {
            double h = SEND(CGRect)(SEND(id)(w, SEL_("contentView")), SEL_("frame")).size.height;
            f = SEND(CGRect, CGRect, id)(v, SEL_("convertRect:toView:"), SEND(CGRect)(v, SEL_("bounds")), nil);
            f.origin.y = h - (f.origin.y + f.size.height);
        } else {
            f = SEND(CGRect)(v, SEL_("frame"));
        }
        out[0] = rounded(f.origin.x); out[1] = rounded(f.origin.y); out[2] = rounded(f.size.width); out[3] = rounded(f.size.height);
    }
}

static void do_get(span *in) {
    rec *r = take_ref(in);
    const char *t;
    int64_t frame[4], visible = 1;
    if (!r || !ends(in)) return;
    frame_of(r, frame);
    if (r->kind == K_WINDOW) visible = SEND(_Bool)(r->view, SEL_("isVisible"));
    else if (r->kind == K_MENU_ITEM) visible = !SEND(_Bool)(r->inner, SEL_("isHidden"));
    else if (is_widget(r->kind) && r->view) visible = !SEND(_Bool)(r->view, SEL_("isHidden"));
    put_field(&S->info, kind_names[r->kind], strlen(kind_names[r->kind]));
    t = utf8(text_of(r));
    put_field(&S->info, t, strlen(t));
    put_int(&S->info, value_of(r));
    put_int(&S->info, r->kind == K_MENU_ITEM ? SEND(_Bool)(r->inner, SEL_("isEnabled")) : r->enabled);
    put_int(&S->info, visible);
    put_int(&S->info, frame[0]);
    put_int(&S->info, frame[1]);
    put_int(&S->info, frame[2]);
    put_int(&S->info, frame[3]);
    put_int(&S->info, item_count(r));
}

static void do_screen(span *in) {
    id screen, appearance, best, names[2];
    CGRect f = CGRectZero;
    double scale = 1;
    int dark = 0;
    if (!ends(in)) return;
    screen = SEND(id)(CLASS("NSScreen"), SEL_("mainScreen"));
    if (screen) {
        f = SEND(CGRect)(screen, SEL_("frame"));
        scale = SEND(double)(screen, SEL_("backingScaleFactor"));
    }
    appearance = SEND(id)(g_app, SEL_("effectiveAppearance"));
    names[0] = NSAppearanceNameAqua;
    names[1] = NSAppearanceNameDarkAqua;
    best = appearance ? SEND(id, id)(appearance, SEL_("bestMatchFromAppearancesWithNames:"),
                                     SEND(id, id *, unsigned long)(CLASS("NSArray"), SEL_("arrayWithObjects:count:"), names, 2UL)) : 0;
    dark = best && SEND(_Bool, id)(best, SEL_("isEqualToString:"), NSAppearanceNameDarkAqua);
    put_int(&S->info, rounded(f.size.width));
    put_int(&S->info, rounded(f.size.height));
    put_int(&S->info, rounded(scale * 100));
    put_int(&S->info, dark);
    put_int(&S->info, q_dropped_count());
}

static void do_clipboard(span *in) {
    id pb, text;
    const char *t;
    if (!ends(in)) return;
    pb = SEND(id)(CLASS("NSPasteboard"), SEL_("generalPasteboard"));
    text = SEND(id, id)(pb, SEL_("stringForType:"), NSPasteboardTypeString);
    t = utf8(text);
    put(&S->data, t, strlen(t));
}

/* Off the main thread: only the queue. */
static void do_wait_event(span *in) {
    int64_t ms;
    event e;
    if (!take_range(in, "timeout_ms", -1, INT64_MAX / 2000000, &ms) || !ends(in)) return;
    if (!q_pop(&e, ms)) { fail(E_TIMEOUT, "no event within %lld ms", (long long)ms); return; }
    S->value = e.f[0];
    put_int(&S->info, e.f[0]);
    put_int(&S->info, e.f[1]);
    put_int(&S->info, e.f[2]);
    put_int(&S->info, e.f[3]);
    put_int(&S->info, e.f[4]);
    put_int(&S->info, e.f[5]);
    put_int(&S->info, e.f[6]);
    put_field(&S->info, e.text ? e.text : "", e.len);
    free(e.text);
}

static void do_post_event(span *in) {
    int64_t value;
    span text;
    if (!take_int(in, &value) || !take(in, &text) || !ends(in)) return;
    push_event(EV_USER, 0, value, 0, 0, 0, text.at, text.len);
}

/* ---- the one way in ------------------------------------------------------------------------ */

silica_gui_bytes silica_gui_op(int64_t op, int64_t id_number, const uint8_t *args_ptr, uint64_t args_len);

silica_gui_bytes silica_gui_op(int64_t op, int64_t id_number, const uint8_t *args_ptr, uint64_t args_len) {
    silica_gui_bytes out = { 0, 0, 0, 0 };
    span in = { (const char *)args_ptr, args_ptr ? (size_t)args_len : 0 };
    buffer reply = { 0 };
    op_state st, *mine = &st, *saved = S;
    memset(&st, 0, sizeof st);
    reserve(&reply, 256);
    reserve(&st.text, 256);
    reserve(&st.info, 256);
    if (reply.failed || st.text.failed || st.info.failed) { free(reply.at); free(st.text.at); free(st.info.at); return out; }
    S = mine;
    if (!atomic_load(&g_display)) fail(E_NO_DISPLAY, "no window server, or the main thread could not be taken");
    else if (args_len > MAX_REQUEST) fail(E_OUT_OF_RANGE, "a request of over 256 MB");
    else switch (op) {
    case OP_WAIT_EVENT: do_wait_event(&in); break;
    case OP_POST_EVENT: do_post_event(&in); break;
    case OP_APPLY: case OP_GET: case OP_SCREEN: case OP_CLIPBOARD:
        dispatch_sync(dispatch_get_main_queue(), ^{
            void *pool = objc_autoreleasePoolPush();
            op_state *outer = S;
            span req = in;
            S = mine;
            g_quiet = 1;
            if (op == OP_APPLY) do_apply(&req);
            else if (op == OP_GET) do_get(&req);
            else if (op == OP_SCREEN) do_screen(&req);
            else do_clipboard(&req);
            g_quiet = 0;
            S = outer;
            objc_autoreleasePoolPop(pool);
        });
        break;
    default:
        fail(E_BAD_REQUEST, "no operation %lld", (long long)op);
        break;
    }
    S = saved;
    if (st.error != E_NONE && op != OP_APPLY) st.value = 0;
    if (st.error != E_NONE) clear(&st.data);
    put_int(&reply, id_number);
    put_int(&reply, op);
    put_int(&reply, st.error);
    put_int(&reply, st.value);
    put_field(&reply, st.text.at, st.text.len);
    put_field(&reply, st.info.at, st.info.len);
    put(&reply, st.data.at, st.data.len);
    free(st.text.at);
    free(st.info.at);
    free(st.data.at);
    if (reply.failed) { free(reply.at); return out; }
    out.text_ptr = (const uint8_t *)reply.at;
    out.text_len = reply.len;
    return out;
}

/* ---- taking the main thread over ----------------------------------------------------------- */

static id add_item(id menu, id title, const char *action, const char *key, unsigned long mask) {
    id item = SEND(id, id, SEL, id)(SEND(id)(CLASS("NSMenuItem"), SEL_("alloc")), SEL_("initWithTitle:action:keyEquivalent:"),
                                    title, action ? SEL_(action) : (SEL)0, ns(key));
    if (mask) SEND(void, unsigned long)(item, SEL_("setKeyEquivalentModifierMask:"), mask);
    SEND(void, id)(menu, SEL_("addItem:"), item);
    release(item);
    return item;
}

static id add_submenu(id bar, const char *title) {
    id menu = SEND(id, id)(SEND(id)(CLASS("NSMenu"), SEL_("alloc")), SEL_("initWithTitle:"), ns(title));
    id item = add_item(bar, ns(title), 0, "", 0);
    SEND(void, id)(item, SEL_("setSubmenu:"), menu);
    release(menu);
    return item;
}

/* SPEC.md §3.12: the application menu, Edit and Window; menu_bar puts the program's between the last two. */
static void setup_menus(void) {
    const char *prog = getprogname();
    id app_item, edit, window;
    g_app_name = retain(ns(prog && *prog ? prog : "Silica"));
    if (g_app_name == 0) g_app_name = retain(ns("Silica"));
    g_main_menu = SEND(id, id)(SEND(id)(CLASS("NSMenu"), SEL_("alloc")), SEL_("initWithTitle:"), ns(""));
    app_item = add_submenu(g_main_menu, "");
    g_app_menu = SEND(id)(app_item, SEL_("submenu"));
    g_about_item = add_item(g_app_menu, ns("About"), "orderFrontStandardAboutPanel:", "", 0);
    SEND(void, id)(g_app_menu, SEL_("addItem:"), SEND(id)(CLASS("NSMenuItem"), SEL_("separatorItem")));
    g_hide_item = add_item(g_app_menu, ns("Hide"), "hide:", "h", 0);
    add_item(g_app_menu, ns("Hide Others"), "hideOtherApplications:", "h", (1UL << 19) | (1UL << 20));
    add_item(g_app_menu, ns("Show All"), "unhideAllApplications:", "", 0);
    SEND(void, id)(g_app_menu, SEL_("addItem:"), SEND(id)(CLASS("NSMenuItem"), SEL_("separatorItem")));
    g_quit_item = add_item(g_app_menu, ns("Quit"), "terminate:", "q", 0);
    title_app_menu();
    edit = SEND(id)(add_submenu(g_main_menu, "Edit"), SEL_("submenu"));
    add_item(edit, ns("Undo"), "undo:", "z", 0);
    add_item(edit, ns("Redo"), "redo:", "Z", 0);
    SEND(void, id)(edit, SEL_("addItem:"), SEND(id)(CLASS("NSMenuItem"), SEL_("separatorItem")));
    add_item(edit, ns("Cut"), "cut:", "x", 0);
    add_item(edit, ns("Copy"), "copy:", "c", 0);
    add_item(edit, ns("Paste"), "paste:", "v", 0);
    add_item(edit, ns("Select All"), "selectAll:", "a", 0);
    g_window_item = add_submenu(g_main_menu, "Window");
    window = SEND(id)(g_window_item, SEL_("submenu"));
    add_item(window, ns("Minimize"), "performMiniaturize:", "m", 0);
    add_item(window, ns("Close"), "performClose:", "w", 0);
    SEND(void, id)(g_app, SEL_("setMainMenu:"), g_main_menu);
    SEND(void, id)(g_app, SEL_("setWindowsMenu:"), window);
    g_user_menus = retain(mutable_array());
}

static int g_argc;
static char **g_argv;

static void *run_program(void *unused) {
    (void)unused;
    exit(silica_entry(g_argc, g_argv));
    return 0;
}

/* Runs before the program's main (SPEC.md §1.5). Without a display it does nothing, and every operation
   answers :no_display. */
__attribute__((constructor)) static void silica_gui_start(int argc, char **argv) {
    CFDictionaryRef session;
    pthread_attr_t attr;
    pthread_t thread;
    id future;
    void *pool;
    g_root.kind = K_HOLDER;
    g_menubar.kind = K_HOLDER;
    if (!pthread_main_np() || getenv("SILICA_GUI_NO_DISPLAY")) return;
    session = CGSessionCopyCurrentDictionary();
    if (session == 0) return;
    CFRelease(session);
    pool = objc_autoreleasePoolPush();
    if (!NSApplicationLoad() || (g_app = SEND(id)(CLASS("NSApplication"), SEL_("sharedApplication"))) == 0 || !make_classes()) {
        objc_autoreleasePoolPop(pool);
        return;
    }
    SEND(void, id)(g_app, SEL_("setDelegate:"), g_target);
    SEND(_Bool, long)(g_app, SEL_("setActivationPolicy:"), 1L /* accessory, until a window is shown */);
    setup_menus();
    SEND(void)(g_app, SEL_("finishLaunching"));
    g_argc = argc;
    g_argv = argv;
    atomic_store(&g_display, 1);
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 0x10000000);   /* what the CLI gives main */
    if (pthread_create(&thread, &attr, run_program, 0) != 0) {
        atomic_store(&g_display, 0);
        pthread_attr_destroy(&attr);
        objc_autoreleasePoolPop(pool);
        return;
    }
    pthread_attr_destroy(&attr);
    pthread_detach(thread);
    future = retain(SEND(id)(CLASS("NSDate"), SEL_("distantFuture")));
    objc_autoreleasePoolPop(pool);
    for (;;) {
        id event;
        pool = objc_autoreleasePoolPush();
        event = SEND(id, unsigned long long, id, id, _Bool)(g_app, SEL_("nextEventMatchingMask:untilDate:inMode:dequeue:"),
                                                            ~0ULL, future, NSDefaultRunLoopMode, 1);
        if (event) SEND(void, id)(g_app, SEL_("sendEvent:"), event);
        objc_autoreleasePoolPop(pool);
    }
}
