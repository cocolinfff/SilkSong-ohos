/*
 * input_bridge.c — HarmonyOS XComponent input -> Unity Android InputEvent
 * ---------------------------------------------------------------------------
 * See input_bridge.h for the API overview and docs/M3_INPUT_DESIGN.md for the
 * JNI contract recovered from libunity.so (6000.0.61f1) and integration steps.
 *
 * Ownership: native/host/ (Worker 15).
 */

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "input_bridge.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ========================================================================= */
/* Small helpers                                                             */
/* ========================================================================= */

static bool class_name_eq(const char *a, const char *b)
{
    if (!a || !b) return false;
    while (*a && *b) {
        char ca = (*a == '.') ? '/' : *a;
        char cb = (*b == '.') ? '/' : *b;
        if (ca != cb) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

static bool method_name_eq(const char *a, const char *b)
{
    return a && b && strcmp(a, b) == 0;
}

static int64_t monotonic_now_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
    }
    return 0;
}

static int64_t timestamp_to_ms(int64_t timestamp_ns)
{
    if (timestamp_ns > 0) return timestamp_ns / 1000000;
    return monotonic_now_ms();
}

static void base_init(input_bridge_object *base, uint32_t class_id,
                      const char *class_name, int32_t refs, uint32_t flags)
{
    base->magic = INPUT_BRIDGE_OBJECT_MAGIC;
    base->class_id = class_id;
    base->refs = refs;
    base->flags = flags;
    base->reserved = 0;
    base->class_name = class_name;
}

static bool object_check(const void *obj)
{
    if (!obj) return false;
    const input_bridge_object *base = (const input_bridge_object *)obj;
    if (base->magic != INPUT_BRIDGE_OBJECT_MAGIC) return false;
    if (base->class_id < INPUT_BRIDGE_CLASS_KEY_EVENT ||
        base->class_id > INPUT_BRIDGE_CLASS_MOTION_RANGE_ITERATOR) {
        return false;
    }
    return base->class_name != NULL;
}

static input_bridge_object *object_mut(void *obj)
{
    return object_check(obj) ? (input_bridge_object *)obj : NULL;
}

bool input_bridge_is_object(const void *obj)
{
    return object_check(obj);
}

const char *input_bridge_class_name(const void *obj)
{
    if (!object_check(obj)) return "java/lang/Object";
    return ((const input_bridge_object *)obj)->class_name;
}

bool input_bridge_object_isa(const void *obj, const char *class_name)
{
    if (!object_check(obj) || !class_name) return false;
    const input_bridge_object *base = (const input_bridge_object *)obj;
    if (class_name_eq(class_name, "java/lang/Object")) return true;

    switch ((input_bridge_class_id)base->class_id) {
    case INPUT_BRIDGE_CLASS_KEY_EVENT:
        return class_name_eq(class_name, "android/view/KeyEvent") ||
               class_name_eq(class_name, "android/view/InputEvent");
    case INPUT_BRIDGE_CLASS_MOTION_EVENT:
        return class_name_eq(class_name, "android/view/MotionEvent") ||
               class_name_eq(class_name, "android/view/InputEvent");
    case INPUT_BRIDGE_CLASS_INPUT_DEVICE:
        return class_name_eq(class_name, "android/view/InputDevice");
    case INPUT_BRIDGE_CLASS_MOTION_RANGE:
        return class_name_eq(class_name, "android/view/InputDevice$MotionRange");
    case INPUT_BRIDGE_CLASS_KEY_CHARACTER_MAP:
        return class_name_eq(class_name, "android/view/KeyCharacterMap");
    case INPUT_BRIDGE_CLASS_MOTION_RANGE_LIST:
        return class_name_eq(class_name, "java/util/List") ||
               class_name_eq(class_name, "java/util/Collection");
    case INPUT_BRIDGE_CLASS_MOTION_RANGE_ITERATOR:
        return class_name_eq(class_name, "java/util/Iterator");
    default:
        return false;
    }
}

void *input_bridge_retain(void *obj)
{
    input_bridge_object *base = object_mut(obj);
    if (!base) return obj;
    if (base->flags & INPUT_BRIDGE_FLAG_IMMORTAL) return obj;
    for (;;) {
        int32_t r = __atomic_load_n(&base->refs, __ATOMIC_RELAXED);
        if (r < 0 || r == INT32_MAX) return obj;
        if (__atomic_compare_exchange_n(&base->refs, &r, r + 1, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            return obj;
        }
    }
}

void input_bridge_release(void *obj)
{
    input_bridge_object *base = object_mut(obj);
    if (!base) return;
    if (base->flags & INPUT_BRIDGE_FLAG_IMMORTAL) return;
    for (;;) {
        int32_t r = __atomic_load_n(&base->refs, __ATOMIC_RELAXED);
        if (r <= 0) return;
        if (r == 1) {
            if (__atomic_compare_exchange_n(&base->refs, &r, 0, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                free(base);
                return;
            }
        } else {
            if (__atomic_compare_exchange_n(&base->refs, &r, r - 1, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                return;
            }
        }
    }
}

int32_t input_bridge_object_refcount(const void *obj)
{
    if (!object_check(obj)) return -1;
    const input_bridge_object *base = (const input_bridge_object *)obj;
    if (base->flags & INPUT_BRIDGE_FLAG_IMMORTAL) return INT32_MAX;
    return __atomic_load_n(&base->refs, __ATOMIC_RELAXED);
}

input_bridge_key_event *input_bridge_new_key_event(void)
{
    input_bridge_key_event *ev =
        (input_bridge_key_event *)calloc(1, sizeof(*ev));
    if (!ev) return NULL;
    base_init(&ev->base, INPUT_BRIDGE_CLASS_KEY_EVENT,
              "android/view/KeyEvent", 1, 0);
    return ev;
}

input_bridge_motion_event *input_bridge_new_motion_event(void)
{
    input_bridge_motion_event *ev =
        (input_bridge_motion_event *)calloc(1, sizeof(*ev));
    if (!ev) return NULL;
    base_init(&ev->base, INPUT_BRIDGE_CLASS_MOTION_EVENT,
              "android/view/MotionEvent", 1, 0);
    return ev;
}

/* ========================================================================= */
/* OHOS keycode -> Android AKEYCODE_*                                        */
/* ========================================================================= */

int32_t input_bridge_ohos_keycode_to_android(int32_t ohos_keycode)
{
    const int32_t c = ohos_keycode;

    /* OHOS digit block 2000..2009 -> Android 7..16 */
    if (c >= 2000 && c <= 2009) return AKEYCODE_0 + (c - 2000);
    /* OHOS DPAD block 2012..2016 -> Android 19..23 */
    if (c >= 2012 && c <= 2016) return AKEYCODE_DPAD_UP + (c - 2012);
    /* OHOS A..Z 2017..2042 -> Android 29..54 */
    if (c >= 2017 && c <= 2042) return AKEYCODE_A + (c - 2017);
    /* OHOS COMMA..SLASH 2043..2064 -> Android 55..76 */
    if (c >= 2043 && c <= 2064) return AKEYCODE_COMMA + (c - 2043);
    /* OHOS ESCAPE (2070) .. NUMPAD_RIGHT_PAREN (2122) -> Android 111..163 */
    if (c >= 2070 && c <= 2122) return AKEYCODE_ESCAPE + (c - 2070);

    switch (c) {
    case -1: return AKEYCODE_UNKNOWN;
    case 0: return AKEYCODE_FUNCTION; /* OHOS KEYCODE_FN */
    case 1: return AKEYCODE_HOME;
    case 2: return AKEYCODE_BACK;
    case 9: return AKEYCODE_SEARCH;
    case 10: return AKEYCODE_MEDIA_PLAY_PAUSE;
    case 11: return AKEYCODE_MEDIA_STOP;
    case 12: return AKEYCODE_MEDIA_NEXT;
    case 13: return AKEYCODE_MEDIA_PREVIOUS;
    case 14: return AKEYCODE_MEDIA_REWIND;
    case 15: return AKEYCODE_MEDIA_FAST_FORWARD;
    case 16: return AKEYCODE_VOLUME_UP;
    case 17: return AKEYCODE_VOLUME_DOWN;
    case 18: return AKEYCODE_POWER;
    case 19: return AKEYCODE_CAMERA;
    case 22: return AKEYCODE_VOLUME_MUTE;
    case 23: return AKEYCODE_MUTE;
    case 40: return AKEYCODE_BRIGHTNESS_UP;
    case 41: return AKEYCODE_BRIGHTNESS_DOWN;
    case 2010: return AKEYCODE_STAR;
    case 2011: return AKEYCODE_POUND;
    case 2065: return AKEYCODE_AT;
    case 2066: return AKEYCODE_PLUS;
    case 2067: return AKEYCODE_MENU;
    case 2068: return AKEYCODE_PAGE_UP;
    case 2069: return AKEYCODE_PAGE_DOWN;
    case 2301: return AKEYCODE_BUTTON_A;
    case 2302: return AKEYCODE_BUTTON_B;
    case 2303: return AKEYCODE_BUTTON_C;
    case 2304: return AKEYCODE_BUTTON_X;
    case 2305: return AKEYCODE_BUTTON_Y;
    case 2306: return AKEYCODE_BUTTON_Z;
    case 2307: return AKEYCODE_BUTTON_L1;
    case 2308: return AKEYCODE_BUTTON_R1;
    case 2309: return AKEYCODE_BUTTON_L2;
    case 2310: return AKEYCODE_BUTTON_R2;
    case 2311: return AKEYCODE_BUTTON_SELECT;
    case 2312: return AKEYCODE_BUTTON_START;
    case 2313: return AKEYCODE_BUTTON_MODE;
    case 2314: return AKEYCODE_BUTTON_THUMBL;
    case 2315: return AKEYCODE_BUTTON_THUMBR;
    case 2600: return AKEYCODE_SLEEP;
    case 2698: return AKEYCODE_ZOOM_IN;
    case 2699: return AKEYCODE_ZOOM_OUT;
    default: return AKEYCODE_UNKNOWN;
    }
}

/* ========================================================================= */
/* Android keycode -> US-QWERTY unicode character                            */
/* ========================================================================= */

int32_t input_bridge_android_keycode_to_unicode(int32_t key_code,
                                                int32_t meta_state)
{
    const bool shift =
        (meta_state & (AMETA_SHIFT_ON | AMETA_SHIFT_LEFT_ON |
                       AMETA_SHIFT_RIGHT_ON)) != 0;
    const bool caps = (meta_state & AMETA_CAPS_LOCK_ON) != 0;

    if (key_code >= AKEYCODE_A && key_code <= AKEYCODE_Z) {
        const int32_t idx = key_code - AKEYCODE_A;
        const bool upper = shift ^ caps;
        return (upper ? 'A' : 'a') + idx;
    }
    if (key_code >= AKEYCODE_0 && key_code <= AKEYCODE_9) {
        static const char shifted_digits[] = ")!@#$%^&*(";
        const int32_t idx = key_code - AKEYCODE_0;
        return shift ? (int32_t)(unsigned char)shifted_digits[idx]
                     : (int32_t)('0' + idx);
    }
    if (key_code >= AKEYCODE_NUMPAD_0 && key_code <= AKEYCODE_NUMPAD_9) {
        return (int32_t)('0' + (key_code - AKEYCODE_NUMPAD_0));
    }

    switch (key_code) {
    case AKEYCODE_STAR: return shift ? '+' : '*';
    case AKEYCODE_POUND: return '#';
    case AKEYCODE_COMMA: return shift ? '<' : ',';
    case AKEYCODE_PERIOD: return shift ? '>' : '.';
    case AKEYCODE_TAB: return '\t';
    case AKEYCODE_SPACE: return ' ';
    case AKEYCODE_ENTER: return '\n';
    case AKEYCODE_GRAVE: return shift ? '~' : '`';
    case AKEYCODE_MINUS: return shift ? '_' : '-';
    case AKEYCODE_EQUALS: return shift ? '+' : '=';
    case AKEYCODE_LEFT_BRACKET: return shift ? '{' : '[';
    case AKEYCODE_RIGHT_BRACKET: return shift ? '}' : ']';
    case AKEYCODE_BACKSLASH: return shift ? '|' : '\\';
    case AKEYCODE_SEMICOLON: return shift ? ':' : ';';
    case AKEYCODE_APOSTROPHE: return shift ? '"' : '\'';
    case AKEYCODE_SLASH: return shift ? '?' : '/';
    case AKEYCODE_AT: return '@';
    case AKEYCODE_PLUS: return '+';
    case AKEYCODE_NUMPAD_DIVIDE: return '/';
    case AKEYCODE_NUMPAD_MULTIPLY: return '*';
    case AKEYCODE_NUMPAD_SUBTRACT: return '-';
    case AKEYCODE_NUMPAD_ADD: return '+';
    case AKEYCODE_NUMPAD_DOT: return '.';
    case AKEYCODE_NUMPAD_COMMA: return ',';
    case AKEYCODE_NUMPAD_ENTER: return '\n';
    case AKEYCODE_NUMPAD_EQUALS: return '=';
    case AKEYCODE_NUMPAD_LEFT_PAREN: return '(';
    case AKEYCODE_NUMPAD_RIGHT_PAREN: return ')';
    default: return 0;
    }
}

/* ========================================================================= */
/* Default InputDevice registry                                              */
/* ========================================================================= */

static pthread_once_t g_devices_once = PTHREAD_ONCE_INIT;
static input_bridge_input_device g_devices[3];
static int32_t g_device_ids[3] = {1, 2, 3};

static void range_init(input_bridge_motion_range *range, int32_t axis,
                       float min, float max, float flat, float fuzz,
                       float resolution, int32_t source)
{
    memset(range, 0, sizeof(*range));
    base_init(&range->base, INPUT_BRIDGE_CLASS_MOTION_RANGE,
              "android/view/InputDevice$MotionRange", INT32_MAX,
              INPUT_BRIDGE_FLAG_IMMORTAL);
    range->axis = axis;
    range->source = source;
    range->min = min;
    range->max = max;
    range->flat = flat;
    range->fuzz = fuzz;
    range->resolution = resolution;
}

static void device_add_range(input_bridge_input_device *dev, int32_t axis,
                             float min, float max, float flat, float fuzz,
                             int32_t source)
{
    if (dev->motion_range_count >= INPUT_BRIDGE_MAX_MOTION_RANGES) return;
    range_init(&dev->motion_ranges[dev->motion_range_count++], axis, min, max,
               flat, fuzz, 0.0f, source);
}

static void device_init_common(input_bridge_input_device *dev, int32_t id,
                               int32_t vendor, int32_t product, int32_t sources,
                               int32_t keyboard_type, const char *name,
                               const char *descriptor)
{
    base_init(&dev->base, INPUT_BRIDGE_CLASS_INPUT_DEVICE,
              "android/view/InputDevice", INT32_MAX,
              INPUT_BRIDGE_FLAG_IMMORTAL);
    dev->device_id = id;
    dev->vendor_id = vendor;
    dev->product_id = product;
    dev->sources = sources;
    dev->keyboard_type = keyboard_type;
    dev->is_virtual = 0;
    dev->name = name;
    dev->descriptor = descriptor;
    base_init(&dev->key_character_map.base, INPUT_BRIDGE_CLASS_KEY_CHARACTER_MAP,
              "android/view/KeyCharacterMap", INT32_MAX,
              INPUT_BRIDGE_FLAG_IMMORTAL);
    base_init(&dev->motion_ranges_list.base,
              INPUT_BRIDGE_CLASS_MOTION_RANGE_LIST, "java/util/List",
              INT32_MAX, INPUT_BRIDGE_FLAG_IMMORTAL);
    dev->motion_ranges_list.device = dev;
    base_init(&dev->motion_ranges_iterator.base,
              INPUT_BRIDGE_CLASS_MOTION_RANGE_ITERATOR, "java/util/Iterator",
              INT32_MAX, INPUT_BRIDGE_FLAG_IMMORTAL);
    dev->motion_ranges_iterator.device = dev;
    dev->motion_ranges_iterator.index = 0;
    dev->motion_range_count = 0;
}

static void init_devices_impl(void)
{
    memset(g_devices, 0, sizeof(g_devices));

    input_bridge_input_device *keyboard = &g_devices[0];
    device_init_common(keyboard, 1, 0x0001, 0x0001, AINPUT_SOURCE_KEYBOARD,
                       1 /* KEYBOARD_TYPE_ALPHABETIC */, "HarmonyOS Keyboard",
                       "harmonyos-keyboard");

    input_bridge_input_device *mouse = &g_devices[1];
    device_init_common(mouse, 2, 0x0002, 0x0002, AINPUT_SOURCE_MOUSE, 0,
                       "HarmonyOS Mouse", "harmonyos-mouse");
    device_add_range(mouse, AMOTION_EVENT_AXIS_X, 0.0f, 100000.0f, 0.0f, 0.0f,
                     AINPUT_SOURCE_MOUSE);
    device_add_range(mouse, AMOTION_EVENT_AXIS_Y, 0.0f, 100000.0f, 0.0f, 0.0f,
                     AINPUT_SOURCE_MOUSE);
    device_add_range(mouse, AMOTION_EVENT_AXIS_VSCROLL, -10.0f, 10.0f, 0.0f,
                     0.0f, AINPUT_SOURCE_MOUSE);
    device_add_range(mouse, AMOTION_EVENT_AXIS_HSCROLL, -10.0f, 10.0f, 0.0f,
                     0.0f, AINPUT_SOURCE_MOUSE);

    input_bridge_input_device *gamepad = &g_devices[2];
    const int32_t gamepad_source = AINPUT_SOURCE_GAMEPAD | AINPUT_SOURCE_JOYSTICK;
    device_init_common(gamepad, 3, 0x0000, 0x0000, gamepad_source, 0,
                       "HarmonyOS Gamepad", "harmonyos-gamepad");
    device_add_range(gamepad, AMOTION_EVENT_AXIS_X, -1.0f, 1.0f, 0.05f, 0.01f,
                     gamepad_source);
    device_add_range(gamepad, AMOTION_EVENT_AXIS_Y, -1.0f, 1.0f, 0.05f, 0.01f,
                     gamepad_source);
    device_add_range(gamepad, AMOTION_EVENT_AXIS_Z, -1.0f, 1.0f, 0.05f, 0.01f,
                     gamepad_source);
    device_add_range(gamepad, AMOTION_EVENT_AXIS_RZ, -1.0f, 1.0f, 0.05f, 0.01f,
                     gamepad_source);
    device_add_range(gamepad, AMOTION_EVENT_AXIS_HAT_X, -1.0f, 1.0f, 0.0f,
                     0.01f, gamepad_source);
    device_add_range(gamepad, AMOTION_EVENT_AXIS_HAT_Y, -1.0f, 1.0f, 0.0f,
                     0.01f, gamepad_source);
    device_add_range(gamepad, AMOTION_EVENT_AXIS_BRAKE, 0.0f, 1.0f, 0.0f, 0.01f,
                     gamepad_source);
    device_add_range(gamepad, AMOTION_EVENT_AXIS_GAS, 0.0f, 1.0f, 0.0f, 0.01f,
                     gamepad_source);
    device_add_range(gamepad, AMOTION_EVENT_AXIS_LTRIGGER, 0.0f, 1.0f, 0.0f,
                     0.01f, gamepad_source);
    device_add_range(gamepad, AMOTION_EVENT_AXIS_RTRIGGER, 0.0f, 1.0f, 0.0f,
                     0.01f, gamepad_source);
}

static void ensure_devices(void)
{
    pthread_once(&g_devices_once, init_devices_impl);
}

input_bridge_input_device *input_bridge_get_default_input_device(int32_t device_id)
{
    ensure_devices();
    for (int i = 0; i < 3; ++i) {
        if (g_devices[i].device_id == device_id) return &g_devices[i];
    }
    return NULL;
}

static input_bridge_input_device *device_find_by_id(int32_t device_id)
{
    ensure_devices();
    if (device_id == 0) return NULL;
    for (int i = 0; i < 3; ++i) {
        if (g_devices[i].device_id == device_id) return &g_devices[i];
    }
    return NULL;
}

static bool source_is_gamepad(int32_t source)
{
    return ((source & AINPUT_SOURCE_JOYSTICK) == AINPUT_SOURCE_JOYSTICK) ||
           ((source & AINPUT_SOURCE_GAMEPAD) == AINPUT_SOURCE_GAMEPAD);
}

static bool source_is_mouse(int32_t source)
{
    if (source == AINPUT_SOURCE_MOUSE || source == AINPUT_SOURCE_STYLUS ||
        source == AINPUT_SOURCE_TOUCHSCREEN || source == AINPUT_SOURCE_TOUCHPAD ||
        source == AINPUT_SOURCE_TRACKBALL) {
        return true;
    }
    return false;
}

static input_bridge_input_device *resolve_device(int32_t source,
                                                 int32_t device_id)
{
    ensure_devices();
    if (device_id != 0) {
        input_bridge_input_device *dev = device_find_by_id(device_id);
        if (dev) return dev;
    }
    if (source_is_gamepad(source)) return &g_devices[2];
    if (source_is_mouse(source)) return &g_devices[1];
    if (source == AINPUT_SOURCE_KEYBOARD || source == AINPUT_SOURCE_DPAD) {
        return &g_devices[0];
    }
    return NULL;
}

/* ========================================================================= */
/* Thread-safe event queue + state tracking                                  */
/* ========================================================================= */

#define INPUT_BRIDGE_QUEUE_CAPACITY 256
#define INPUT_BRIDGE_TRACKED_KEYS 32

typedef struct input_bridge_queued_key {
    int32_t action;
    int32_t key_code;
    int32_t scan_code;
    int32_t meta_state;
    int32_t repeat_count;
    int32_t device_id;
    int32_t source;
    int32_t flags;
    int32_t unicode_char;
    int64_t down_time_ms;
    int64_t event_time_ms;
    char characters[8];
} input_bridge_queued_key;

typedef struct input_bridge_queued_motion {
    int32_t action;
    int32_t action_button;
    int32_t button_state;
    int32_t meta_state;
    int32_t device_id;
    int32_t source;
    int32_t edge_flags;
    int32_t flags;
    int64_t down_time_ms;
    int64_t event_time_ms;
    int32_t pointer_count;
    int32_t pointer_id;
    int32_t tool_type;
    float x;
    float y;
    float pressure;
    float size;
    float touch_major;
    float touch_minor;
    float orientation;
    float x_precision;
    float y_precision;
    float axes[INPUT_BRIDGE_MAX_AXES];
} input_bridge_queued_motion;

typedef struct input_bridge_queued_event {
    int32_t kind; /* 1 = key, 2 = motion */
    union {
        input_bridge_queued_key key;
        input_bridge_queued_motion motion;
    } u;
} input_bridge_queued_event;

typedef struct input_bridge_key_track {
    int32_t key_code;
    int32_t pressed;
    int32_t repeat_count;
    int64_t down_time_ms;
} input_bridge_key_track;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static input_bridge_queued_event g_queue[INPUT_BRIDGE_QUEUE_CAPACITY];
static size_t g_queue_head = 0;
static size_t g_queue_tail = 0;
static size_t g_queue_count = 0;
static int32_t g_meta_state = 0;
static int32_t g_mouse_buttons = 0;
static int64_t g_mouse_down_time_ms = 0;
static input_bridge_key_track g_key_tracks[INPUT_BRIDGE_TRACKED_KEYS];

static bool queue_push_locked(const input_bridge_queued_event *ev)
{
    if (g_queue_count >= INPUT_BRIDGE_QUEUE_CAPACITY) return false;
    g_queue[g_queue_tail] = *ev;
    g_queue_tail = (g_queue_tail + 1) % INPUT_BRIDGE_QUEUE_CAPACITY;
    g_queue_count++;
    return true;
}

static void update_meta_locked(int32_t key_code, bool down)
{
    switch (key_code) {
    case AKEYCODE_SHIFT_LEFT:
        if (down) {
            g_meta_state |= AMETA_SHIFT_LEFT_ON | AMETA_SHIFT_ON;
        } else {
            g_meta_state &= ~AMETA_SHIFT_LEFT_ON;
            if (!(g_meta_state & AMETA_SHIFT_RIGHT_ON)) {
                g_meta_state &= ~AMETA_SHIFT_ON;
            }
        }
        break;
    case AKEYCODE_SHIFT_RIGHT:
        if (down) {
            g_meta_state |= AMETA_SHIFT_RIGHT_ON | AMETA_SHIFT_ON;
        } else {
            g_meta_state &= ~AMETA_SHIFT_RIGHT_ON;
            if (!(g_meta_state & AMETA_SHIFT_LEFT_ON)) {
                g_meta_state &= ~AMETA_SHIFT_ON;
            }
        }
        break;
    case AKEYCODE_ALT_LEFT:
        if (down) {
            g_meta_state |= AMETA_ALT_LEFT_ON | AMETA_ALT_ON;
        } else {
            g_meta_state &= ~AMETA_ALT_LEFT_ON;
            if (!(g_meta_state & AMETA_ALT_RIGHT_ON)) {
                g_meta_state &= ~AMETA_ALT_ON;
            }
        }
        break;
    case AKEYCODE_ALT_RIGHT:
        if (down) {
            g_meta_state |= AMETA_ALT_RIGHT_ON | AMETA_ALT_ON;
        } else {
            g_meta_state &= ~AMETA_ALT_RIGHT_ON;
            if (!(g_meta_state & AMETA_ALT_LEFT_ON)) {
                g_meta_state &= ~AMETA_ALT_ON;
            }
        }
        break;
    case AKEYCODE_CTRL_LEFT:
        if (down) {
            g_meta_state |= AMETA_CTRL_LEFT_ON | AMETA_CTRL_ON;
        } else {
            g_meta_state &= ~AMETA_CTRL_LEFT_ON;
            if (!(g_meta_state & AMETA_CTRL_RIGHT_ON)) {
                g_meta_state &= ~AMETA_CTRL_ON;
            }
        }
        break;
    case AKEYCODE_CTRL_RIGHT:
        if (down) {
            g_meta_state |= AMETA_CTRL_RIGHT_ON | AMETA_CTRL_ON;
        } else {
            g_meta_state &= ~AMETA_CTRL_RIGHT_ON;
            if (!(g_meta_state & AMETA_CTRL_LEFT_ON)) {
                g_meta_state &= ~AMETA_CTRL_ON;
            }
        }
        break;
    case AKEYCODE_META_LEFT:
        if (down) {
            g_meta_state |= AMETA_META_LEFT_ON | AMETA_META_ON;
        } else {
            g_meta_state &= ~AMETA_META_LEFT_ON;
            if (!(g_meta_state & AMETA_META_RIGHT_ON)) {
                g_meta_state &= ~AMETA_META_ON;
            }
        }
        break;
    case AKEYCODE_META_RIGHT:
        if (down) {
            g_meta_state |= AMETA_META_RIGHT_ON | AMETA_META_ON;
        } else {
            g_meta_state &= ~AMETA_META_RIGHT_ON;
            if (!(g_meta_state & AMETA_META_LEFT_ON)) {
                g_meta_state &= ~AMETA_META_ON;
            }
        }
        break;
    case AKEYCODE_CAPS_LOCK:
        if (down) g_meta_state ^= AMETA_CAPS_LOCK_ON;
        break;
    case AKEYCODE_NUM_LOCK:
        if (down) g_meta_state ^= AMETA_NUM_LOCK_ON;
        break;
    case AKEYCODE_SCROLL_LOCK:
        if (down) g_meta_state ^= AMETA_SCROLL_LOCK_ON;
        break;
    default:
        break;
    }
}

static input_bridge_key_track *key_track_find_or_alloc_locked(int32_t key_code)
{
    input_bridge_key_track *free_slot = NULL;
    for (int i = 0; i < INPUT_BRIDGE_TRACKED_KEYS; ++i) {
        if (g_key_tracks[i].key_code == key_code) return &g_key_tracks[i];
        if (!free_slot && g_key_tracks[i].key_code == 0) {
            free_slot = &g_key_tracks[i];
        }
    }
    if (free_slot) {
        free_slot->key_code = key_code;
        free_slot->pressed = 0;
        free_slot->repeat_count = 0;
        free_slot->down_time_ms = 0;
    }
    return free_slot;
}

static void encode_char_utf8(int32_t cp, char out[8])
{
    memset(out, 0, 8);
    if (cp < 0x20 || cp == 0x7F || cp > 0x10FFFF) return;
    if (cp >= 0xD800 && cp <= 0xDFFF) return;
    size_t n = 0;
    if (cp < 0x80) {
        out[n++] = (char)cp;
    } else if (cp < 0x800) {
        out[n++] = (char)(0xC0 | (cp >> 6));
        out[n++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out[n++] = (char)(0xE0 | (cp >> 12));
        out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[n++] = (char)(0x80 | (cp & 0x3F));
    } else {
        out[n++] = (char)(0xF0 | (cp >> 18));
        out[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[n++] = (char)(0x80 | (cp & 0x3F));
    }
    out[n] = '\0';
}

static bool keycode_is_gamepad_ohos(int32_t ohos_keycode, int32_t android_keycode)
{
    if (ohos_keycode >= 2301 && ohos_keycode <= 2315) return true;
    if (android_keycode >= AKEYCODE_BUTTON_A &&
        android_keycode <= AKEYCODE_BUTTON_MODE) {
        return true;
    }
    return false;
}

bool input_bridge_push_key(int32_t ohos_keycode, int32_t ohos_action,
                           int64_t timestamp_ns, int32_t ohos_source_type)
{
    const int32_t android_keycode =
        input_bridge_ohos_keycode_to_android(ohos_keycode);
    if (android_keycode == AKEYCODE_UNKNOWN) return false;
    if (ohos_action != INPUT_BRIDGE_KEY_DOWN &&
        ohos_action != INPUT_BRIDGE_KEY_UP) {
        return false;
    }
    const bool down = (ohos_action == INPUT_BRIDGE_KEY_DOWN);
    const bool gamepad =
        (ohos_source_type == INPUT_BRIDGE_OHOS_SOURCE_JOYSTICK) ||
        keycode_is_gamepad_ohos(ohos_keycode, android_keycode);
    const int32_t source =
        gamepad ? (AINPUT_SOURCE_GAMEPAD | AINPUT_SOURCE_JOYSTICK)
                : AINPUT_SOURCE_KEYBOARD;
    const int32_t device_id = gamepad ? 3 : 1;
    const int64_t ts_ms = timestamp_to_ms(timestamp_ns);

    input_bridge_queued_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = 1;
    ev.u.key.action = down ? AKEY_EVENT_ACTION_DOWN : AKEY_EVENT_ACTION_UP;
    ev.u.key.key_code = android_keycode;
    ev.u.key.scan_code = ohos_keycode;
    ev.u.key.device_id = device_id;
    ev.u.key.source = source;
    ev.u.key.event_time_ms = ts_ms;

    pthread_mutex_lock(&g_lock);
    update_meta_locked(android_keycode, down);
    const int32_t meta = g_meta_state;
    input_bridge_key_track *track =
        key_track_find_or_alloc_locked(android_keycode);
    int64_t down_ms = ts_ms;
    int32_t repeat = 0;
    if (down) {
        if (track && track->pressed) {
            track->repeat_count++;
            repeat = track->repeat_count;
            down_ms = track->down_time_ms;
        } else if (track) {
            track->pressed = 1;
            track->repeat_count = 0;
            track->down_time_ms = ts_ms;
            down_ms = ts_ms;
        }
    } else if (track) {
        down_ms = track->down_time_ms ? track->down_time_ms : ts_ms;
        track->pressed = 0;
        track->repeat_count = 0;
    }
    ev.u.key.meta_state = meta;
    ev.u.key.repeat_count = repeat;
    ev.u.key.down_time_ms = down_ms;
    ev.u.key.unicode_char =
        input_bridge_android_keycode_to_unicode(android_keycode, meta);
    encode_char_utf8(ev.u.key.unicode_char, ev.u.key.characters);
    const bool ok = queue_push_locked(&ev);
    pthread_mutex_unlock(&g_lock);
    return ok;
}

bool input_bridge_push_key_android(int32_t android_keycode, int32_t android_action,
                                   int32_t meta_state, int32_t repeat_count,
                                   int64_t timestamp_ns, int32_t source,
                                   int32_t device_id)
{
    if (android_keycode <= 0) return false;
    if (android_action < AKEY_EVENT_ACTION_DOWN ||
        android_action > AKEY_EVENT_ACTION_MULTIPLE) {
        return false;
    }
    if (source == 0) source = AINPUT_SOURCE_KEYBOARD;
    if (device_id == 0) device_id = source_is_gamepad(source) ? 3 : 1;
    const int64_t ts_ms = timestamp_to_ms(timestamp_ns);

    input_bridge_queued_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.kind = 1;
    ev.u.key.action = android_action;
    ev.u.key.key_code = android_keycode;
    ev.u.key.scan_code = 0;
    ev.u.key.meta_state = meta_state;
    ev.u.key.repeat_count = repeat_count;
    ev.u.key.device_id = device_id;
    ev.u.key.source = source;
    ev.u.key.flags = 0;
    ev.u.key.unicode_char =
        input_bridge_android_keycode_to_unicode(android_keycode, meta_state);
    encode_char_utf8(ev.u.key.unicode_char, ev.u.key.characters);
    ev.u.key.down_time_ms = ts_ms;
    ev.u.key.event_time_ms = ts_ms;

    pthread_mutex_lock(&g_lock);
    const bool ok = queue_push_locked(&ev);
    pthread_mutex_unlock(&g_lock);
    return ok;
}

bool input_bridge_push_mouse(const input_bridge_mouse_input *ev)
{
    if (!ev) return false;
    const int64_t ts_ms = timestamp_to_ms(ev->timestamp_ns);
    const int32_t source = ev->source ? ev->source : AINPUT_SOURCE_MOUSE;
    const int32_t device_id = ev->device_id ? ev->device_id : 2;

    input_bridge_queued_event q;
    memset(&q, 0, sizeof(q));
    q.kind = 2;

    int32_t button = ev->button;
    int32_t action = AMOTION_EVENT_ACTION_HOVER_MOVE;
    int32_t action_button = 0;
    int64_t down_ms = ts_ms;

    pthread_mutex_lock(&g_lock);
    const int32_t old_buttons = g_mouse_buttons;
    switch (ev->action) {
    case INPUT_BRIDGE_MOUSE_MOVE:
        action = old_buttons ? AMOTION_EVENT_ACTION_MOVE
                             : AMOTION_EVENT_ACTION_HOVER_MOVE;
        down_ms = (old_buttons && g_mouse_down_time_ms) ? g_mouse_down_time_ms
                                                        : ts_ms;
        break;
    case INPUT_BRIDGE_MOUSE_HOVER_MOVE:
        action = AMOTION_EVENT_ACTION_HOVER_MOVE;
        down_ms = ts_ms;
        break;
    case INPUT_BRIDGE_MOUSE_DRAG_MOVE:
        action = AMOTION_EVENT_ACTION_MOVE;
        down_ms = (old_buttons && g_mouse_down_time_ms) ? g_mouse_down_time_ms
                                                        : ts_ms;
        break;
    case INPUT_BRIDGE_MOUSE_DOWN:
        if (button == 0) button = AMOTION_EVENT_BUTTON_PRIMARY;
        if (old_buttons == 0) g_mouse_down_time_ms = ts_ms;
        g_mouse_buttons |= button;
        action = AMOTION_EVENT_ACTION_DOWN;
        action_button = button;
        down_ms = g_mouse_down_time_ms;
        break;
    case INPUT_BRIDGE_MOUSE_UP:
        if (button == 0) button = AMOTION_EVENT_BUTTON_PRIMARY;
        g_mouse_buttons &= ~button;
        action = AMOTION_EVENT_ACTION_UP;
        action_button = button;
        down_ms = g_mouse_down_time_ms ? g_mouse_down_time_ms : ts_ms;
        break;
    case INPUT_BRIDGE_MOUSE_SCROLL:
        action = AMOTION_EVENT_ACTION_SCROLL;
        down_ms = old_buttons ? g_mouse_down_time_ms : ts_ms;
        break;
    case INPUT_BRIDGE_MOUSE_CANCEL:
        g_mouse_buttons = 0;
        action = AMOTION_EVENT_ACTION_CANCEL;
        down_ms = g_mouse_down_time_ms ? g_mouse_down_time_ms : ts_ms;
        break;
    default:
        pthread_mutex_unlock(&g_lock);
        return false;
    }

    q.u.motion.action = action;
    q.u.motion.action_button = action_button;
    q.u.motion.button_state = g_mouse_buttons;
    q.u.motion.meta_state = g_meta_state;
    q.u.motion.device_id = device_id;
    q.u.motion.source = source;
    q.u.motion.edge_flags = 0;
    q.u.motion.flags = 0;
    q.u.motion.down_time_ms = down_ms;
    q.u.motion.event_time_ms = ts_ms;
    q.u.motion.pointer_count = 1;
    q.u.motion.pointer_id = 0;
    q.u.motion.tool_type = AMOTION_EVENT_TOOL_TYPE_MOUSE;
    q.u.motion.x = ev->x;
    q.u.motion.y = ev->y;
    q.u.motion.pressure = g_mouse_buttons ? 1.0f : 0.0f;
    q.u.motion.size = 0.0f;
    q.u.motion.touch_major = 0.0f;
    q.u.motion.touch_minor = 0.0f;
    q.u.motion.orientation = 0.0f;
    q.u.motion.x_precision = 1.0f;
    q.u.motion.y_precision = 1.0f;
    q.u.motion.axes[AMOTION_EVENT_AXIS_X] = ev->x;
    q.u.motion.axes[AMOTION_EVENT_AXIS_Y] = ev->y;
    q.u.motion.axes[AMOTION_EVENT_AXIS_VSCROLL] = ev->vscroll;
    q.u.motion.axes[AMOTION_EVENT_AXIS_HSCROLL] = ev->hscroll;

    const bool ok = queue_push_locked(&q);
    pthread_mutex_unlock(&g_lock);
    return ok;
}

bool input_bridge_push_gamepad(const input_bridge_gamepad_state *state)
{
    if (!state) return false;
    const int64_t ts_ms = timestamp_to_ms(state->timestamp_ns);

    input_bridge_queued_event q;
    memset(&q, 0, sizeof(q));
    q.kind = 2;

    pthread_mutex_lock(&g_lock);
    q.u.motion.action = AMOTION_EVENT_ACTION_MOVE;
    q.u.motion.action_button = 0;
    q.u.motion.button_state = state->button_state;
    q.u.motion.meta_state = g_meta_state;
    q.u.motion.device_id = state->device_id ? state->device_id : 3;
    q.u.motion.source = AINPUT_SOURCE_GAMEPAD | AINPUT_SOURCE_JOYSTICK;
    q.u.motion.edge_flags = 0;
    q.u.motion.flags = 0;
    q.u.motion.down_time_ms = ts_ms;
    q.u.motion.event_time_ms = ts_ms;
    q.u.motion.pointer_count = 1;
    q.u.motion.pointer_id = 0;
    q.u.motion.tool_type = AMOTION_EVENT_TOOL_TYPE_UNKNOWN;
    q.u.motion.x = state->left_x;
    q.u.motion.y = state->left_y;
    q.u.motion.pressure = 0.0f;
    q.u.motion.size = 0.0f;
    q.u.motion.touch_major = 0.0f;
    q.u.motion.touch_minor = 0.0f;
    q.u.motion.orientation = 0.0f;
    q.u.motion.x_precision = 1.0f;
    q.u.motion.y_precision = 1.0f;
    q.u.motion.axes[AMOTION_EVENT_AXIS_X] = state->left_x;
    q.u.motion.axes[AMOTION_EVENT_AXIS_Y] = state->left_y;
    q.u.motion.axes[AMOTION_EVENT_AXIS_Z] = state->right_x;
    q.u.motion.axes[AMOTION_EVENT_AXIS_RZ] = state->right_y;
    q.u.motion.axes[AMOTION_EVENT_AXIS_HAT_X] = state->hat_x;
    q.u.motion.axes[AMOTION_EVENT_AXIS_HAT_Y] = state->hat_y;
    q.u.motion.axes[AMOTION_EVENT_AXIS_BRAKE] = state->left_trigger;
    q.u.motion.axes[AMOTION_EVENT_AXIS_GAS] = state->right_trigger;
    q.u.motion.axes[AMOTION_EVENT_AXIS_LTRIGGER] = state->ltrigger;
    q.u.motion.axes[AMOTION_EVENT_AXIS_RTRIGGER] = state->rtrigger;

    const bool ok = queue_push_locked(&q);
    pthread_mutex_unlock(&g_lock);
    return ok;
}

size_t input_bridge_pending(void)
{
    pthread_mutex_lock(&g_lock);
    const size_t n = g_queue_count;
    pthread_mutex_unlock(&g_lock);
    return n;
}

void *input_bridge_pop_jobject(void)
{
    input_bridge_queued_event ev;
    pthread_mutex_lock(&g_lock);
    if (g_queue_count == 0) {
        pthread_mutex_unlock(&g_lock);
        return NULL;
    }
    ev = g_queue[g_queue_head];
    g_queue_head = (g_queue_head + 1) % INPUT_BRIDGE_QUEUE_CAPACITY;
    g_queue_count--;
    pthread_mutex_unlock(&g_lock);

    if (ev.kind == 1) {
        input_bridge_key_event *k =
            (input_bridge_key_event *)calloc(1, sizeof(*k));
        if (!k) return NULL;
        base_init(&k->base, INPUT_BRIDGE_CLASS_KEY_EVENT,
                  "android/view/KeyEvent", 1, 0);
        k->action = ev.u.key.action;
        k->key_code = ev.u.key.key_code;
        k->scan_code = ev.u.key.scan_code;
        k->meta_state = ev.u.key.meta_state;
        k->repeat_count = ev.u.key.repeat_count;
        k->device_id = ev.u.key.device_id;
        k->source = ev.u.key.source;
        k->flags = ev.u.key.flags;
        k->unicode_char = ev.u.key.unicode_char;
        k->down_time_ms = ev.u.key.down_time_ms;
        k->event_time_ms = ev.u.key.event_time_ms;
        memcpy(k->characters, ev.u.key.characters, sizeof(k->characters));
        k->characters[sizeof(k->characters) - 1] = '\0';
        return k;
    }

    input_bridge_motion_event *m =
        (input_bridge_motion_event *)calloc(1, sizeof(*m));
    if (!m) return NULL;
    base_init(&m->base, INPUT_BRIDGE_CLASS_MOTION_EVENT,
              "android/view/MotionEvent", 1, 0);
    m->action = ev.u.motion.action;
    m->action_button = ev.u.motion.action_button;
    m->button_state = ev.u.motion.button_state;
    m->meta_state = ev.u.motion.meta_state;
    m->device_id = ev.u.motion.device_id;
    m->source = ev.u.motion.source;
    m->edge_flags = ev.u.motion.edge_flags;
    m->flags = ev.u.motion.flags;
    m->classification = 0;
    m->pointer_count = ev.u.motion.pointer_count;
    m->down_time_ms = ev.u.motion.down_time_ms;
    m->event_time_ms = ev.u.motion.event_time_ms;
    m->x_precision = ev.u.motion.x_precision;
    m->y_precision = ev.u.motion.y_precision;
    memcpy(m->axes, ev.u.motion.axes, sizeof(m->axes));
    if (m->pointer_count > INPUT_BRIDGE_MAX_POINTERS) {
        m->pointer_count = INPUT_BRIDGE_MAX_POINTERS;
    }
    if (m->pointer_count < 1) m->pointer_count = 1;
    input_bridge_motion_pointer *p = &m->pointers[0];
    p->id = ev.u.motion.pointer_id;
    p->tool_type = ev.u.motion.tool_type;
    p->x = ev.u.motion.x;
    p->y = ev.u.motion.y;
    p->pressure = ev.u.motion.pressure;
    p->size = ev.u.motion.size;
    p->touch_major = ev.u.motion.touch_major;
    p->touch_minor = ev.u.motion.touch_minor;
    p->orientation = ev.u.motion.orientation;
    m->history_count = 0;
    return m;
}

size_t input_bridge_drain(input_bridge_event_callback cb, void *user_ctx)
{
    size_t count = 0;
    for (;;) {
        void *obj = input_bridge_pop_jobject();
        if (!obj) break;
        if (cb) cb(user_ctx, obj);
        input_bridge_release(obj);
        count++;
    }
    return count;
}

void input_bridge_reset(void)
{
    pthread_mutex_lock(&g_lock);
    g_queue_head = 0;
    g_queue_tail = 0;
    g_queue_count = 0;
    g_meta_state = 0;
    g_mouse_buttons = 0;
    g_mouse_down_time_ms = 0;
    memset(g_key_tracks, 0, sizeof(g_key_tracks));
    pthread_mutex_unlock(&g_lock);
}

void input_bridge_set_meta_state(int32_t meta_state)
{
    pthread_mutex_lock(&g_lock);
    g_meta_state = meta_state;
    pthread_mutex_unlock(&g_lock);
}

int32_t input_bridge_get_meta_state(void)
{
    pthread_mutex_lock(&g_lock);
    const int32_t meta = g_meta_state;
    pthread_mutex_unlock(&g_lock);
    return meta;
}

/* ========================================================================= */
/* JNI dispatch helpers                                                      */
/* ========================================================================= */

static const input_bridge_key_event *key_cast(void *self)
{
    if (!object_check(self)) return NULL;
    const input_bridge_object *base = (const input_bridge_object *)self;
    return base->class_id == INPUT_BRIDGE_CLASS_KEY_EVENT
               ? (const input_bridge_key_event *)self
               : NULL;
}

static const input_bridge_motion_event *motion_cast(void *self)
{
    if (!object_check(self)) return NULL;
    const input_bridge_object *base = (const input_bridge_object *)self;
    return base->class_id == INPUT_BRIDGE_CLASS_MOTION_EVENT
               ? (const input_bridge_motion_event *)self
               : NULL;
}

static input_bridge_input_device *device_cast(void *self)
{
    if (!object_check(self)) return NULL;
    const input_bridge_object *base = (const input_bridge_object *)self;
    return base->class_id == INPUT_BRIDGE_CLASS_INPUT_DEVICE
               ? (input_bridge_input_device *)self
               : NULL;
}

static input_bridge_motion_range *range_cast(void *self)
{
    if (!object_check(self)) return NULL;
    const input_bridge_object *base = (const input_bridge_object *)self;
    return base->class_id == INPUT_BRIDGE_CLASS_MOTION_RANGE
               ? (input_bridge_motion_range *)self
               : NULL;
}

static input_bridge_motion_range_list *list_cast(void *self)
{
    if (!object_check(self)) return NULL;
    const input_bridge_object *base = (const input_bridge_object *)self;
    return base->class_id == INPUT_BRIDGE_CLASS_MOTION_RANGE_LIST
               ? (input_bridge_motion_range_list *)self
               : NULL;
}

static input_bridge_motion_range_iterator *iterator_cast(void *self)
{
    if (!object_check(self)) return NULL;
    const input_bridge_object *base = (const input_bridge_object *)self;
    return base->class_id == INPUT_BRIDGE_CLASS_MOTION_RANGE_ITERATOR
               ? (input_bridge_motion_range_iterator *)self
               : NULL;
}

static bool arg_int(const input_bridge_jvalue *args, int32_t argc, int32_t index,
                    int32_t *out)
{
    if (!args || index < 0 || index >= argc) return false;
    *out = args[index].i;
    return true;
}

static float motion_pointer_x(const input_bridge_motion_event *m, int32_t index)
{
    if (m->pointer_count > 0 && index >= 0 && index < m->pointer_count) {
        return m->pointers[index].x;
    }
    if (index == 0) return m->axes[AMOTION_EVENT_AXIS_X];
    return 0.0f;
}

static float motion_pointer_y(const input_bridge_motion_event *m, int32_t index)
{
    if (m->pointer_count > 0 && index >= 0 && index < m->pointer_count) {
        return m->pointers[index].y;
    }
    if (index == 0) return m->axes[AMOTION_EVENT_AXIS_Y];
    return 0.0f;
}

static const input_bridge_motion_pointer *motion_pointer(
    const input_bridge_motion_event *m, int32_t index)
{
    if (m->pointer_count <= 0 || index < 0 || index >= m->pointer_count) {
        return NULL;
    }
    return &m->pointers[index];
}

static const input_bridge_motion_history *motion_history(
    const input_bridge_motion_event *m, int32_t pos)
{
    if (pos < 0 || pos >= m->history_count || pos >= INPUT_BRIDGE_MAX_HISTORY) {
        return NULL;
    }
    return &m->history[pos];
}

static float motion_axis_value(const input_bridge_motion_event *m, int32_t axis,
                               int32_t pointer_index)
{
    if (axis < 0 || axis >= INPUT_BRIDGE_MAX_AXES) return 0.0f;
    if (pointer_index != 0) return 0.0f;
    return m->axes[axis];
}

static bool event_common_int(void *self, const char *name, int32_t *out)
{
    if (method_name_eq(name, "getDeviceId")) {
        if (key_cast(self)) {
            *out = key_cast(self)->device_id;
            return true;
        }
        if (motion_cast(self)) {
            *out = motion_cast(self)->device_id;
            return true;
        }
        return false;
    }
    if (method_name_eq(name, "getSource")) {
        if (key_cast(self)) {
            *out = key_cast(self)->source;
            return true;
        }
        if (motion_cast(self)) {
            *out = motion_cast(self)->source;
            return true;
        }
        return false;
    }
    return false;
}

static bool event_common_long(void *self, const char *name, int64_t *out)
{
    if (method_name_eq(name, "getEventTime")) {
        if (key_cast(self)) {
            *out = key_cast(self)->event_time_ms;
            return true;
        }
        if (motion_cast(self)) {
            *out = motion_cast(self)->event_time_ms;
            return true;
        }
        return false;
    }
    return false;
}

static bool event_common_obj(void *self, const char *name,
                             input_bridge_obj_result *out)
{
    if (!method_name_eq(name, "getDevice")) return false;
    int32_t source = 0;
    int32_t device_id = 0;
    if (key_cast(self)) {
        source = key_cast(self)->source;
        device_id = key_cast(self)->device_id;
    } else if (motion_cast(self)) {
        source = motion_cast(self)->source;
        device_id = motion_cast(self)->device_id;
    } else {
        return false;
    }
    input_bridge_input_device *dev = resolve_device(source, device_id);
    if (dev) {
        out->kind = INPUT_BRIDGE_OBJ_OBJECT;
        out->object = dev;
    } else {
        out->kind = INPUT_BRIDGE_OBJ_NONE;
    }
    return true;
}

bool input_bridge_handle_jni_int(const char *owner, const char *name,
                                 const char *sig, void *self,
                                 const input_bridge_jvalue *args, int32_t argc,
                                 int32_t *out)
{
    (void)sig;
    if (!owner || !name || !out) return false;

    if (class_name_eq(owner, "android/view/KeyEvent")) {
        const input_bridge_key_event *k = key_cast(self);
        if (!k) return false;
        if (method_name_eq(name, "getAction")) { *out = k->action; return true; }
        if (method_name_eq(name, "getKeyCode")) { *out = k->key_code; return true; }
        if (method_name_eq(name, "getScanCode")) { *out = k->scan_code; return true; }
        if (method_name_eq(name, "getMetaState")) { *out = k->meta_state; return true; }
        if (method_name_eq(name, "getModifiers")) {
            *out = k->meta_state & AMETA_MODIFIER_MASK;
            return true;
        }
        if (method_name_eq(name, "getRepeatCount")) { *out = k->repeat_count; return true; }
        if (method_name_eq(name, "getFlags")) { *out = k->flags; return true; }
        if (method_name_eq(name, "getDeviceId")) { *out = k->device_id; return true; }
        if (method_name_eq(name, "getSource")) { *out = k->source; return true; }
        if (method_name_eq(name, "getUnicodeChar")) {
            int32_t meta = k->meta_state;
            int32_t arg = 0;
            if (arg_int(args, argc, 0, &arg)) meta = arg;
            int32_t uc = k->unicode_char;
            if (uc == 0) {
                uc = input_bridge_android_keycode_to_unicode(k->key_code, meta);
            }
            *out = uc;
            return true;
        }
        return false;
    }

    if (class_name_eq(owner, "android/view/MotionEvent")) {
        const input_bridge_motion_event *m = motion_cast(self);
        if (!m) return false;
        if (method_name_eq(name, "getAction")) { *out = m->action; return true; }
        if (method_name_eq(name, "getActionMasked")) {
            *out = m->action & AMOTION_EVENT_ACTION_MASK;
            return true;
        }
        if (method_name_eq(name, "getActionIndex")) {
            *out = (m->action & AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
                   AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
            return true;
        }
        if (method_name_eq(name, "getActionButton")) { *out = m->action_button; return true; }
        if (method_name_eq(name, "getButtonState")) { *out = m->button_state; return true; }
        if (method_name_eq(name, "getMetaState")) { *out = m->meta_state; return true; }
        if (method_name_eq(name, "getDeviceId")) { *out = m->device_id; return true; }
        if (method_name_eq(name, "getSource")) { *out = m->source; return true; }
        if (method_name_eq(name, "getEdgeFlags")) { *out = m->edge_flags; return true; }
        if (method_name_eq(name, "getFlags")) { *out = m->flags; return true; }
        if (method_name_eq(name, "getClassification")) { *out = m->classification; return true; }
        if (method_name_eq(name, "getPointerCount")) { *out = m->pointer_count; return true; }
        if (method_name_eq(name, "getHistorySize")) { *out = m->history_count; return true; }
        if (method_name_eq(name, "getPointerId")) {
            int32_t idx = 0;
            if (!arg_int(args, argc, 0, &idx)) return true;
            const input_bridge_motion_pointer *p = motion_pointer(m, idx);
            *out = p ? p->id : 0;
            return true;
        }
        if (method_name_eq(name, "getToolType")) {
            int32_t idx = 0;
            if (!arg_int(args, argc, 0, &idx)) return true;
            const input_bridge_motion_pointer *p = motion_pointer(m, idx);
            *out = p ? p->tool_type : AMOTION_EVENT_TOOL_TYPE_UNKNOWN;
            return true;
        }
        return false;
    }

    if (class_name_eq(owner, "android/view/InputEvent")) {
        return event_common_int(self, name, out);
    }

    if (class_name_eq(owner, "android/view/InputDevice")) {
        input_bridge_input_device *dev = device_cast(self);
        if (!dev) return false;
        if (method_name_eq(name, "getId")) { *out = dev->device_id; return true; }
        if (method_name_eq(name, "getProductId")) { *out = dev->product_id; return true; }
        if (method_name_eq(name, "getVendorId")) { *out = dev->vendor_id; return true; }
        if (method_name_eq(name, "getSources")) { *out = dev->sources; return true; }
        if (method_name_eq(name, "getKeyboardType")) { *out = dev->keyboard_type; return true; }
        return false;
    }

    if (class_name_eq(owner, "android/view/InputDevice$MotionRange")) {
        input_bridge_motion_range *range = range_cast(self);
        if (!range) return false;
        if (method_name_eq(name, "getAxis")) { *out = range->axis; return true; }
        if (method_name_eq(name, "getSource")) { *out = range->source; return true; }
        return false;
    }

    if (class_name_eq(owner, "android/view/KeyCharacterMap")) {
        int32_t key_code = 0;
        int32_t meta = 0;
        if (!method_name_eq(name, "get")) return false;
        if (!arg_int(args, argc, 0, &key_code)) key_code = AKEYCODE_UNKNOWN;
        if (!arg_int(args, argc, 1, &meta)) meta = 0;
        *out = input_bridge_android_keycode_to_unicode(key_code, meta);
        return true;
    }

    if (class_name_eq(owner, "java/util/List")) {
        input_bridge_motion_range_list *list = list_cast(self);
        if (!list || !list->device) return false;
        if (method_name_eq(name, "size")) {
            *out = list->device->motion_range_count;
            return true;
        }
        return false;
    }

    return false;
}

bool input_bridge_handle_jni_long(const char *owner, const char *name,
                                  const char *sig, void *self,
                                  const input_bridge_jvalue *args, int32_t argc,
                                  int64_t *out)
{
    (void)sig;
    if (!owner || !name || !out) return false;

    if (class_name_eq(owner, "android/view/KeyEvent")) {
        const input_bridge_key_event *k = key_cast(self);
        if (!k) return false;
        if (method_name_eq(name, "getDownTime")) { *out = k->down_time_ms; return true; }
        if (method_name_eq(name, "getEventTime")) { *out = k->event_time_ms; return true; }
        return false;
    }

    if (class_name_eq(owner, "android/view/MotionEvent")) {
        const input_bridge_motion_event *m = motion_cast(self);
        if (!m) return false;
        if (method_name_eq(name, "getDownTime")) { *out = m->down_time_ms; return true; }
        if (method_name_eq(name, "getEventTime")) { *out = m->event_time_ms; return true; }
        if (method_name_eq(name, "getHistoricalEventTime")) {
            int32_t pos = 0;
            arg_int(args, argc, 0, &pos);
            const input_bridge_motion_history *h = motion_history(m, pos);
            *out = h ? h->event_time_ms : m->event_time_ms;
            return true;
        }
        return false;
    }

    if (class_name_eq(owner, "android/view/InputEvent")) {
        return event_common_long(self, name, out);
    }

    return false;
}

bool input_bridge_handle_jni_float(const char *owner, const char *name,
                                   const char *sig, void *self,
                                   const input_bridge_jvalue *args, int32_t argc,
                                   float *out)
{
    (void)sig;
    if (!owner || !name || !out) return false;

    if (class_name_eq(owner, "android/view/MotionEvent")) {
        const input_bridge_motion_event *m = motion_cast(self);
        if (!m) return false;
        int32_t a0 = 0;
        int32_t a1 = 0;
        int32_t a2 = 0;
        arg_int(args, argc, 0, &a0);
        arg_int(args, argc, 1, &a1);
        arg_int(args, argc, 2, &a2);

        if (method_name_eq(name, "getX")) {
            *out = motion_pointer_x(m, a0);
            return true;
        }
        if (method_name_eq(name, "getY")) {
            *out = motion_pointer_y(m, a0);
            return true;
        }
        if (method_name_eq(name, "getAxisValue")) {
            const int32_t axis = a0;
            const int32_t pointer_index = argc >= 2 ? a1 : 0;
            *out = motion_axis_value(m, axis, pointer_index);
            return true;
        }
        if (method_name_eq(name, "getPressure")) {
            const input_bridge_motion_pointer *p = motion_pointer(m, a0);
            *out = p ? p->pressure : 0.0f;
            return true;
        }
        if (method_name_eq(name, "getSize")) {
            const input_bridge_motion_pointer *p = motion_pointer(m, a0);
            *out = p ? p->size : 0.0f;
            return true;
        }
        if (method_name_eq(name, "getTouchMajor")) {
            const input_bridge_motion_pointer *p = motion_pointer(m, 0);
            *out = p ? p->touch_major : 0.0f;
            return true;
        }
        if (method_name_eq(name, "getTouchMinor")) {
            const input_bridge_motion_pointer *p = motion_pointer(m, 0);
            *out = p ? p->touch_minor : 0.0f;
            return true;
        }
        if (method_name_eq(name, "getOrientation")) {
            const input_bridge_motion_pointer *p = motion_pointer(m, a0);
            *out = p ? p->orientation : 0.0f;
            return true;
        }
        if (method_name_eq(name, "getXPrecision")) {
            *out = m->x_precision;
            return true;
        }
        if (method_name_eq(name, "getYPrecision")) {
            *out = m->y_precision;
            return true;
        }
        if (method_name_eq(name, "getHistoricalX") ||
            method_name_eq(name, "getHistoricalY") ||
            method_name_eq(name, "getHistoricalPressure") ||
            method_name_eq(name, "getHistoricalSize") ||
            method_name_eq(name, "getHistoricalTouchMajor") ||
            method_name_eq(name, "getHistoricalTouchMinor")) {
            const input_bridge_motion_history *h = motion_history(m, a1);
            float value = 0.0f;
            if (h) {
                if (method_name_eq(name, "getHistoricalX")) value = h->x;
                else if (method_name_eq(name, "getHistoricalY")) value = h->y;
                else if (method_name_eq(name, "getHistoricalPressure")) value = h->pressure;
                else if (method_name_eq(name, "getHistoricalSize")) value = h->size;
                else if (method_name_eq(name, "getHistoricalTouchMajor")) value = h->touch_major;
                else value = h->touch_minor;
            }
            *out = value;
            return true;
        }
        if (method_name_eq(name, "getHistoricalAxisValue")) {
            const input_bridge_motion_history *h = motion_history(m, a2);
            if (h && a0 >= 0 && a0 < INPUT_BRIDGE_MAX_AXES) {
                *out = h->axes[a0];
            } else {
                *out = 0.0f;
            }
            return true;
        }
        return false;
    }

    if (class_name_eq(owner, "android/view/InputDevice$MotionRange")) {
        input_bridge_motion_range *range = range_cast(self);
        if (!range) return false;
        if (method_name_eq(name, "getRange")) { *out = range->max - range->min; return true; }
        if (method_name_eq(name, "getFlat")) { *out = range->flat; return true; }
        if (method_name_eq(name, "getMin")) { *out = range->min; return true; }
        if (method_name_eq(name, "getMax")) { *out = range->max; return true; }
        if (method_name_eq(name, "getFuzz")) { *out = range->fuzz; return true; }
        if (method_name_eq(name, "getResolution")) { *out = range->resolution; return true; }
        return false;
    }

    return false;
}

bool input_bridge_handle_jni_boolean(const char *owner, const char *name,
                                     const char *sig, void *self,
                                     const input_bridge_jvalue *args, int32_t argc,
                                     bool *out)
{
    (void)sig;
    (void)args;
    (void)argc;
    if (!owner || !name || !out) return false;

    if (class_name_eq(owner, "android/view/KeyEvent")) {
        const input_bridge_key_event *k = key_cast(self);
        if (!k) return false;
        if (method_name_eq(name, "isAltPressed")) {
            *out = (k->meta_state &
                    (AMETA_ALT_ON | AMETA_ALT_LEFT_ON | AMETA_ALT_RIGHT_ON)) != 0;
            return true;
        }
        if (method_name_eq(name, "isCtrlPressed")) {
            *out = (k->meta_state &
                    (AMETA_CTRL_ON | AMETA_CTRL_LEFT_ON | AMETA_CTRL_RIGHT_ON)) != 0;
            return true;
        }
        if (method_name_eq(name, "isShiftPressed")) {
            *out = (k->meta_state &
                    (AMETA_SHIFT_ON | AMETA_SHIFT_LEFT_ON | AMETA_SHIFT_RIGHT_ON)) != 0;
            return true;
        }
        if (method_name_eq(name, "isMetaPressed")) {
            *out = (k->meta_state &
                    (AMETA_META_ON | AMETA_META_LEFT_ON | AMETA_META_RIGHT_ON)) != 0;
            return true;
        }
        return false;
    }

    if (class_name_eq(owner, "android/view/InputDevice")) {
        input_bridge_input_device *dev = device_cast(self);
        if (!dev) return false;
        if (method_name_eq(name, "isVirtual")) {
            *out = dev->is_virtual != 0;
            return true;
        }
        return false;
    }

    if (class_name_eq(owner, "java/util/List")) {
        input_bridge_motion_range_list *list = list_cast(self);
        if (!list || !list->device) return false;
        if (method_name_eq(name, "isEmpty")) {
            *out = list->device->motion_range_count == 0;
            return true;
        }
        return false;
    }

    if (class_name_eq(owner, "java/util/Iterator")) {
        input_bridge_motion_range_iterator *it = iterator_cast(self);
        if (!it || !it->device) return false;
        if (method_name_eq(name, "hasNext")) {
            *out = it->index < it->device->motion_range_count;
            return true;
        }
        return false;
    }

    return false;
}

static const char *axis_to_string(int32_t axis)
{
    static const char *const names[29] = {
        "AXIS_X", "AXIS_Y", "AXIS_PRESSURE", "AXIS_SIZE", "AXIS_TOUCH_MAJOR",
        "AXIS_TOUCH_MINOR", "AXIS_TOOL_MAJOR", "AXIS_TOOL_MINOR",
        "AXIS_ORIENTATION", "AXIS_VSCROLL", "AXIS_HSCROLL", "AXIS_Z",
        "AXIS_RX", "AXIS_RY", "AXIS_RZ", "AXIS_HAT_X", "AXIS_HAT_Y",
        "AXIS_LTRIGGER", "AXIS_RTRIGGER", "AXIS_THROTTLE", "AXIS_RUDDER",
        "AXIS_WHEEL", "AXIS_GAS", "AXIS_BRAKE", "AXIS_DISTANCE", "AXIS_TILT",
        "AXIS_SCROLL", "AXIS_RELATIVE_X", "AXIS_RELATIVE_Y"
    };
    static const char *const generic[16] = {
        "AXIS_GENERIC_1", "AXIS_GENERIC_2", "AXIS_GENERIC_3", "AXIS_GENERIC_4",
        "AXIS_GENERIC_5", "AXIS_GENERIC_6", "AXIS_GENERIC_7", "AXIS_GENERIC_8",
        "AXIS_GENERIC_9", "AXIS_GENERIC_10", "AXIS_GENERIC_11",
        "AXIS_GENERIC_12", "AXIS_GENERIC_13", "AXIS_GENERIC_14",
        "AXIS_GENERIC_15", "AXIS_GENERIC_16"
    };
    if (axis >= 0 && axis < 29) return names[axis];
    if (axis >= 32 && axis < 48) return generic[axis - 32];
    return "AXIS_UNKNOWN";
}

bool input_bridge_handle_jni_obj(const char *owner, const char *name,
                                 const char *sig, void *self,
                                 const input_bridge_jvalue *args, int32_t argc,
                                 input_bridge_obj_result *out)
{
    (void)sig;
    if (!owner || !name || !out) return false;
    memset(out, 0, sizeof(*out));
    out->kind = INPUT_BRIDGE_OBJ_NONE;

    if (class_name_eq(owner, "android/view/KeyEvent")) {
        const input_bridge_key_event *k = key_cast(self);
        if (!k) return false;
        if (method_name_eq(name, "getCharacters")) {
            out->kind = INPUT_BRIDGE_OBJ_STRING;
            out->string = k->characters;
            return true;
        }
        if (event_common_obj(self, name, out)) return true;
        return false;
    }

    if (class_name_eq(owner, "android/view/MotionEvent")) {
        /* Static methods: fake_jni passes the jclass as 'self'. */
        if (method_name_eq(name, "axisToString")) {
            int32_t axis = 0;
            arg_int(args, argc, 0, &axis);
            out->kind = INPUT_BRIDGE_OBJ_STRING;
            out->string = axis_to_string(axis);
            return true;
        }
        if (method_name_eq(name, "obtain")) {
            if (argc >= 1 && args && object_check(args[0].l)) {
                const input_bridge_object *base =
                    (const input_bridge_object *)args[0].l;
                if (base->class_id == INPUT_BRIDGE_CLASS_MOTION_EVENT) {
                    input_bridge_motion_event *copy =
                        (input_bridge_motion_event *)calloc(1, sizeof(*copy));
                    if (copy) {
                        memcpy(copy, args[0].l, sizeof(*copy));
                        base_init(&copy->base, INPUT_BRIDGE_CLASS_MOTION_EVENT,
                                  "android/view/MotionEvent", 0, 0);
                        out->kind = INPUT_BRIDGE_OBJ_OBJECT;
                        out->object = copy;
                    }
                }
            }
            return true;
        }
        const input_bridge_motion_event *m = motion_cast(self);
        if (!m) return false;
        if (event_common_obj(self, name, out)) return true;
        return false;
    }

    if (class_name_eq(owner, "android/view/InputEvent")) {
        return event_common_obj(self, name, out);
    }

    if (class_name_eq(owner, "android/view/InputDevice")) {
        /* Static methods: fake_jni passes the jclass as 'self'. */
        if (method_name_eq(name, "getDevice")) {
            ensure_devices();
            int32_t id = 0;
            arg_int(args, argc, 0, &id);
            input_bridge_input_device *found = device_find_by_id(id);
            if (found) {
                out->kind = INPUT_BRIDGE_OBJ_OBJECT;
                out->object = found;
            }
            return true;
        }
        if (method_name_eq(name, "getDeviceIds")) {
            ensure_devices();
            out->kind = INPUT_BRIDGE_OBJ_INT_ARRAY;
            out->ints = g_device_ids;
            out->int_count = 3;
            return true;
        }
        input_bridge_input_device *dev = device_cast(self);
        if (!dev) return false;
        if (method_name_eq(name, "getKeyCharacterMap")) {
            out->kind = INPUT_BRIDGE_OBJ_OBJECT;
            out->object = &dev->key_character_map;
            return true;
        }
        if (method_name_eq(name, "getMotionRange")) {
            int32_t axis = 0;
            arg_int(args, argc, 0, &axis);
            for (int32_t i = 0; i < dev->motion_range_count; ++i) {
                if (dev->motion_ranges[i].axis == axis) {
                    out->kind = INPUT_BRIDGE_OBJ_OBJECT;
                    out->object = &dev->motion_ranges[i];
                    return true;
                }
            }
            return true;
        }
        if (method_name_eq(name, "getMotionRanges")) {
            out->kind = INPUT_BRIDGE_OBJ_OBJECT;
            out->object = &dev->motion_ranges_list;
            return true;
        }
        if (method_name_eq(name, "getName")) {
            out->kind = INPUT_BRIDGE_OBJ_STRING;
            out->string = dev->name ? dev->name : "";
            return true;
        }
        if (method_name_eq(name, "getDescriptor")) {
            out->kind = INPUT_BRIDGE_OBJ_STRING;
            out->string = dev->descriptor ? dev->descriptor : "";
            return true;
        }
        return false;
    }

    if (class_name_eq(owner, "java/util/List")) {
        input_bridge_motion_range_list *list = list_cast(self);
        if (!list || !list->device) return false;
        if (method_name_eq(name, "iterator")) {
            input_bridge_input_device *dev = list->device;
            dev->motion_ranges_iterator.device = dev;
            dev->motion_ranges_iterator.index = 0;
            out->kind = INPUT_BRIDGE_OBJ_OBJECT;
            out->object = &dev->motion_ranges_iterator;
            return true;
        }
        return false;
    }

    if (class_name_eq(owner, "java/util/Iterator")) {
        input_bridge_motion_range_iterator *it = iterator_cast(self);
        if (!it || !it->device) return false;
        if (method_name_eq(name, "next")) {
            input_bridge_input_device *dev = it->device;
            if (it->index < dev->motion_range_count) {
                out->kind = INPUT_BRIDGE_OBJ_OBJECT;
                out->object = &dev->motion_ranges[it->index];
                it->index++;
            }
            return true;
        }
        return false;
    }

    return false;
}

bool input_bridge_handle_jni_void(const char *owner, const char *name,
                                  const char *sig, void *self,
                                  const input_bridge_jvalue *args, int32_t argc)
{
    (void)sig;
    (void)args;
    (void)argc;
    if (!owner || !name) return false;
    if (class_name_eq(owner, "android/view/MotionEvent") &&
        method_name_eq(name, "recycle") && motion_cast(self)) {
        return true;
    }
    return false;
}

int input_bridge_decode_va_args(const char *sig, va_list args,
                                input_bridge_jvalue *out, int out_cap)
{
    if (!sig || sig[0] != '(' || !out || out_cap < 0) return -1;
    va_list ap;
    va_copy(ap, args);
    const char *p = sig + 1;
    int count = 0;

    while (*p && *p != ')') {
        if (count >= out_cap) {
            va_end(ap);
            return -1;
        }
        input_bridge_jvalue v;
        memset(&v, 0, sizeof(v));
        char c = *p++;
        if (c == '[') {
            while (*p == '[') p++;
            c = *p ? *p++ : '\0';
            if (c == 'L') {
                while (*p && *p != ';') p++;
                if (*p == ';') p++;
            }
            v.l = va_arg(ap, void *);
        } else if (c == 'L') {
            while (*p && *p != ';') p++;
            if (*p == ';') p++;
            v.l = va_arg(ap, void *);
        } else if (c == 'Z' || c == 'B' || c == 'C' || c == 'S' || c == 'I') {
            v.i = va_arg(ap, int32_t);
        } else if (c == 'J') {
            v.j = va_arg(ap, int64_t);
        } else if (c == 'F') {
            v.f = (float)va_arg(ap, double);
        } else if (c == 'D') {
            v.d = va_arg(ap, double);
        } else {
            va_end(ap);
            return -1;
        }
        out[count++] = v;
    }
    if (*p != ')') {
        va_end(ap);
        return -1;
    }
    va_end(ap);
    return count;
}

bool input_bridge_get_static_int_field(const char *owner, const char *name,
                                       int32_t *out)
{
    if (!owner || !name || !out) return false;
    if (!class_name_eq(owner, "android/view/KeyEvent")) return false;
    if (method_name_eq(name, "KEYCODE_CAMERA")) { *out = AKEYCODE_CAMERA; return true; }
    if (method_name_eq(name, "KEYCODE_VOLUME_DOWN")) { *out = AKEYCODE_VOLUME_DOWN; return true; }
    if (method_name_eq(name, "KEYCODE_VOLUME_UP")) { *out = AKEYCODE_VOLUME_UP; return true; }
    if (method_name_eq(name, "KEYCODE_ZOOM_IN")) { *out = AKEYCODE_ZOOM_IN; return true; }
    if (method_name_eq(name, "KEYCODE_ZOOM_OUT")) { *out = AKEYCODE_ZOOM_OUT; return true; }
    if (method_name_eq(name, "ACTION_DOWN")) { *out = AKEY_EVENT_ACTION_DOWN; return true; }
    if (method_name_eq(name, "ACTION_UP")) { *out = AKEY_EVENT_ACTION_UP; return true; }
    if (method_name_eq(name, "ACTION_MULTIPLE")) { *out = AKEY_EVENT_ACTION_MULTIPLE; return true; }
    return false;
}
