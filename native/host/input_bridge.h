/*
 * input_bridge.h — HarmonyOS (XComponent) -> Unity Android InputEvent bridge
 * ---------------------------------------------------------------------------
 * Part of the SilkSong-Neon port of Hollow Knight: Silksong (Unity 6000.0.61f1)
 * to HarmonyOS PC.  Companion document: docs/M3_INPUT_DESIGN.md.
 *
 * What this module provides
 * -------------------------
 * libunity.so's Android player receives all input through
 *
 *     UnityPlayer.nativeInjectEvent(Landroid/view/InputEvent;)Z
 *
 * and then calls a fixed set of Java methods on that object (and on the
 * android.view.InputDevice / MotionRange / KeyCharacterMap objects it
 * returns).  HarmonyOS has no Java/ART, so this module supplies:
 *
 *   1. Lightweight C objects that stand in for android.view.KeyEvent,
 *      android.view.MotionEvent, android.view.InputDevice,
 *      android.view.InputDevice$MotionRange, android.view.KeyCharacterMap
 *      and the java.util.List / Iterator returned by getMotionRanges().
 *   2. The complete OHOS keycode -> Android AKEYCODE_* translator.
 *   3. Thread-safe push/drain queues so XComponent callbacks on the UI thread
 *      can feed nativeInjectEvent on the Unity render thread.
 *   4. Dispatch helpers (input_bridge_handle_jni_int/long/float/boolean/obj/
 *      void) that fake_jni.c calls instead of its generic UNHANDLED answer
 *      when a Java method is invoked on one of our objects.
 *
 * Ownership: native/host/ (Worker 15).  fake_jni.c and entry_probe.cpp are
 * owned by other workers; integration hooks are documented in
 * docs/M3_INPUT_DESIGN.md.  This header and input_bridge.c have no dependency
 * on fake_jni.h or any OpenHarmony header.
 */

#ifndef SILKSONG_INPUT_BRIDGE_H
#define SILKSONG_INPUT_BRIDGE_H

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================= */
/* Android constants (mirrors android.view.KeyEvent / MotionEvent /          */
/* InputDevice / AInputEvent; Android NDK naming)                            */
/* ========================================================================= */

/* --- AKEYCODE_* ---------------------------------------------------------- */
enum {
    AKEYCODE_UNKNOWN = 0,
    AKEYCODE_SOFT_LEFT = 1,
    AKEYCODE_SOFT_RIGHT = 2,
    AKEYCODE_HOME = 3,
    AKEYCODE_BACK = 4,
    AKEYCODE_CALL = 5,
    AKEYCODE_ENDCALL = 6,
    AKEYCODE_0 = 7,
    AKEYCODE_1 = 8,
    AKEYCODE_2 = 9,
    AKEYCODE_3 = 10,
    AKEYCODE_4 = 11,
    AKEYCODE_5 = 12,
    AKEYCODE_6 = 13,
    AKEYCODE_7 = 14,
    AKEYCODE_8 = 15,
    AKEYCODE_9 = 16,
    AKEYCODE_STAR = 17,
    AKEYCODE_POUND = 18,
    AKEYCODE_DPAD_UP = 19,
    AKEYCODE_DPAD_DOWN = 20,
    AKEYCODE_DPAD_LEFT = 21,
    AKEYCODE_DPAD_RIGHT = 22,
    AKEYCODE_DPAD_CENTER = 23,
    AKEYCODE_VOLUME_UP = 24,
    AKEYCODE_VOLUME_DOWN = 25,
    AKEYCODE_POWER = 26,
    AKEYCODE_CAMERA = 27,
    AKEYCODE_CLEAR = 28,
    AKEYCODE_A = 29,
    AKEYCODE_B = 30,
    AKEYCODE_C = 31,
    AKEYCODE_D = 32,
    AKEYCODE_E = 33,
    AKEYCODE_F = 34,
    AKEYCODE_G = 35,
    AKEYCODE_H = 36,
    AKEYCODE_I = 37,
    AKEYCODE_J = 38,
    AKEYCODE_K = 39,
    AKEYCODE_L = 40,
    AKEYCODE_M = 41,
    AKEYCODE_N = 42,
    AKEYCODE_O = 43,
    AKEYCODE_P = 44,
    AKEYCODE_Q = 45,
    AKEYCODE_R = 46,
    AKEYCODE_S = 47,
    AKEYCODE_T = 48,
    AKEYCODE_U = 49,
    AKEYCODE_V = 50,
    AKEYCODE_W = 51,
    AKEYCODE_X = 52,
    AKEYCODE_Y = 53,
    AKEYCODE_Z = 54,
    AKEYCODE_COMMA = 55,
    AKEYCODE_PERIOD = 56,
    AKEYCODE_ALT_LEFT = 57,
    AKEYCODE_ALT_RIGHT = 58,
    AKEYCODE_SHIFT_LEFT = 59,
    AKEYCODE_SHIFT_RIGHT = 60,
    AKEYCODE_TAB = 61,
    AKEYCODE_SPACE = 62,
    AKEYCODE_SYM = 63,
    AKEYCODE_EXPLORER = 64,
    AKEYCODE_ENVELOPE = 65,
    AKEYCODE_ENTER = 66,
    AKEYCODE_DEL = 67, /* Backspace */
    AKEYCODE_GRAVE = 68,
    AKEYCODE_MINUS = 69,
    AKEYCODE_EQUALS = 70,
    AKEYCODE_LEFT_BRACKET = 71,
    AKEYCODE_RIGHT_BRACKET = 72,
    AKEYCODE_BACKSLASH = 73,
    AKEYCODE_SEMICOLON = 74,
    AKEYCODE_APOSTROPHE = 75,
    AKEYCODE_SLASH = 76,
    AKEYCODE_AT = 77,
    AKEYCODE_NUM = 78,
    AKEYCODE_HEADSETHOOK = 79,
    AKEYCODE_FOCUS = 80,
    AKEYCODE_PLUS = 81,
    AKEYCODE_MENU = 82,
    AKEYCODE_NOTIFICATION = 83,
    AKEYCODE_SEARCH = 84,
    AKEYCODE_MEDIA_PLAY_PAUSE = 85,
    AKEYCODE_MEDIA_STOP = 86,
    AKEYCODE_MEDIA_NEXT = 87,
    AKEYCODE_MEDIA_PREVIOUS = 88,
    AKEYCODE_MEDIA_REWIND = 89,
    AKEYCODE_MEDIA_FAST_FORWARD = 90,
    AKEYCODE_MUTE = 91,
    AKEYCODE_PAGE_UP = 92,
    AKEYCODE_PAGE_DOWN = 93,
    AKEYCODE_PICTSYMBOLS = 94,
    AKEYCODE_SWITCH_CHARSET = 95,
    AKEYCODE_BUTTON_A = 96,
    AKEYCODE_BUTTON_B = 97,
    AKEYCODE_BUTTON_C = 98,
    AKEYCODE_BUTTON_X = 99,
    AKEYCODE_BUTTON_Y = 100,
    AKEYCODE_BUTTON_Z = 101,
    AKEYCODE_BUTTON_L1 = 102,
    AKEYCODE_BUTTON_R1 = 103,
    AKEYCODE_BUTTON_L2 = 104,
    AKEYCODE_BUTTON_R2 = 105,
    AKEYCODE_BUTTON_THUMBL = 106,
    AKEYCODE_BUTTON_THUMBR = 107,
    AKEYCODE_BUTTON_START = 108,
    AKEYCODE_BUTTON_SELECT = 109,
    AKEYCODE_BUTTON_MODE = 110,
    AKEYCODE_ESCAPE = 111,
    AKEYCODE_FORWARD_DEL = 112,
    AKEYCODE_CTRL_LEFT = 113,
    AKEYCODE_CTRL_RIGHT = 114,
    AKEYCODE_CAPS_LOCK = 115,
    AKEYCODE_SCROLL_LOCK = 116,
    AKEYCODE_META_LEFT = 117,
    AKEYCODE_META_RIGHT = 118,
    AKEYCODE_FUNCTION = 119,
    AKEYCODE_SYSRQ = 120,
    AKEYCODE_BREAK = 121,
    AKEYCODE_MOVE_HOME = 122,
    AKEYCODE_MOVE_END = 123,
    AKEYCODE_INSERT = 124,
    AKEYCODE_FORWARD = 125,
    AKEYCODE_MEDIA_PLAY = 126,
    AKEYCODE_MEDIA_PAUSE = 127,
    AKEYCODE_MEDIA_CLOSE = 128,
    AKEYCODE_MEDIA_EJECT = 129,
    AKEYCODE_MEDIA_RECORD = 130,
    AKEYCODE_F1 = 131,
    AKEYCODE_F2 = 132,
    AKEYCODE_F3 = 133,
    AKEYCODE_F4 = 134,
    AKEYCODE_F5 = 135,
    AKEYCODE_F6 = 136,
    AKEYCODE_F7 = 137,
    AKEYCODE_F8 = 138,
    AKEYCODE_F9 = 139,
    AKEYCODE_F10 = 140,
    AKEYCODE_F11 = 141,
    AKEYCODE_F12 = 142,
    AKEYCODE_NUM_LOCK = 143,
    AKEYCODE_NUMPAD_0 = 144,
    AKEYCODE_NUMPAD_1 = 145,
    AKEYCODE_NUMPAD_2 = 146,
    AKEYCODE_NUMPAD_3 = 147,
    AKEYCODE_NUMPAD_4 = 148,
    AKEYCODE_NUMPAD_5 = 149,
    AKEYCODE_NUMPAD_6 = 150,
    AKEYCODE_NUMPAD_7 = 151,
    AKEYCODE_NUMPAD_8 = 152,
    AKEYCODE_NUMPAD_9 = 153,
    AKEYCODE_NUMPAD_DIVIDE = 154,
    AKEYCODE_NUMPAD_MULTIPLY = 155,
    AKEYCODE_NUMPAD_SUBTRACT = 156,
    AKEYCODE_NUMPAD_ADD = 157,
    AKEYCODE_NUMPAD_DOT = 158,
    AKEYCODE_NUMPAD_COMMA = 159,
    AKEYCODE_NUMPAD_ENTER = 160,
    AKEYCODE_NUMPAD_EQUALS = 161,
    AKEYCODE_NUMPAD_LEFT_PAREN = 162,
    AKEYCODE_NUMPAD_RIGHT_PAREN = 163,
    AKEYCODE_VOLUME_MUTE = 164,
    AKEYCODE_INFO = 165,
    AKEYCODE_CHANNEL_UP = 166,
    AKEYCODE_CHANNEL_DOWN = 167,
    AKEYCODE_ZOOM_IN = 168,
    AKEYCODE_ZOOM_OUT = 169,
    AKEYCODE_TV = 170,
    AKEYCODE_WINDOW = 171,
    AKEYCODE_GUIDE = 172,
    AKEYCODE_DVR = 173,
    AKEYCODE_BOOKMARK = 174,
    AKEYCODE_CAPTIONS = 175,
    AKEYCODE_SETTINGS = 176,
    AKEYCODE_TV_POWER = 177,
    AKEYCODE_TV_INPUT = 178,
    AKEYCODE_STB_POWER = 179,
    AKEYCODE_STB_INPUT = 180,
    AKEYCODE_AVR_POWER = 181,
    AKEYCODE_AVR_INPUT = 182,
    AKEYCODE_PROG_RED = 183,
    AKEYCODE_PROG_GREEN = 184,
    AKEYCODE_PROG_YELLOW = 185,
    AKEYCODE_PROG_BLUE = 186,
    AKEYCODE_APP_SWITCH = 187,
    AKEYCODE_BUTTON_1 = 188,
    AKEYCODE_BUTTON_2 = 189,
    AKEYCODE_BUTTON_3 = 190,
    AKEYCODE_BUTTON_4 = 191,
    AKEYCODE_BUTTON_5 = 192,
    AKEYCODE_BUTTON_6 = 193,
    AKEYCODE_BUTTON_7 = 194,
    AKEYCODE_BUTTON_8 = 195,
    AKEYCODE_BUTTON_9 = 196,
    AKEYCODE_BUTTON_10 = 197,
    AKEYCODE_BUTTON_11 = 198,
    AKEYCODE_BUTTON_12 = 199,
    AKEYCODE_BUTTON_13 = 200,
    AKEYCODE_BUTTON_14 = 201,
    AKEYCODE_BUTTON_15 = 202,
    AKEYCODE_BUTTON_16 = 203,
    AKEYCODE_LANGUAGE_SWITCH = 204,
    AKEYCODE_MANNER_MODE = 205,
    AKEYCODE_3D_MODE = 206,
    AKEYCODE_CONTACTS = 207,
    AKEYCODE_CALENDAR = 208,
    AKEYCODE_MUSIC = 209,
    AKEYCODE_CALCULATOR = 210,
    AKEYCODE_ZENKAKU_HANKAKU = 211,
    AKEYCODE_EISU = 212,
    AKEYCODE_MUHENKAN = 213,
    AKEYCODE_HENKAN = 214,
    AKEYCODE_KATAKANA_HIRAGANA = 215,
    AKEYCODE_YEN = 216,
    AKEYCODE_RO = 217,
    AKEYCODE_KANA = 218,
    AKEYCODE_ASSIST = 219,
    AKEYCODE_BRIGHTNESS_DOWN = 220,
    AKEYCODE_BRIGHTNESS_UP = 221,
    AKEYCODE_MEDIA_AUDIO_TRACK = 222,
    AKEYCODE_SLEEP = 223,
    AKEYCODE_WAKEUP = 224,
    AKEYCODE_PAIRING = 225
};

/* --- KeyEvent actions ---------------------------------------------------- */
#define AKEY_EVENT_ACTION_DOWN 0
#define AKEY_EVENT_ACTION_UP 1
#define AKEY_EVENT_ACTION_MULTIPLE 2

/* --- KeyEvent meta state ------------------------------------------------- */
#define AMETA_ALT_ON 0x00000002
#define AMETA_ALT_LEFT_ON 0x00000010
#define AMETA_ALT_RIGHT_ON 0x00000020
#define AMETA_SHIFT_ON 0x00000001
#define AMETA_SHIFT_LEFT_ON 0x00000040
#define AMETA_SHIFT_RIGHT_ON 0x00000080
#define AMETA_SYM_ON 0x00000004
#define AMETA_FUNCTION_ON 0x00000008
#define AMETA_CTRL_ON 0x00001000
#define AMETA_CTRL_LEFT_ON 0x00002000
#define AMETA_CTRL_RIGHT_ON 0x00004000
#define AMETA_META_ON 0x00010000
#define AMETA_META_LEFT_ON 0x00020000
#define AMETA_META_RIGHT_ON 0x00040000
#define AMETA_CAPS_LOCK_ON 0x00100000
#define AMETA_NUM_LOCK_ON 0x00200000
#define AMETA_SCROLL_LOCK_ON 0x00400000
#define AMETA_MODIFIER_MASK 0x007770FF

/* --- InputDevice / InputEvent source constants --------------------------- */
#define AINPUT_SOURCE_CLASS_MASK 0x000000FF
#define AINPUT_SOURCE_CLASS_BUTTON 0x00000001
#define AINPUT_SOURCE_CLASS_POINTER 0x00000002
#define AINPUT_SOURCE_CLASS_POSITION 0x00000008
#define AINPUT_SOURCE_CLASS_JOYSTICK 0x00000010
#define AINPUT_SOURCE_KEYBOARD 0x00000101
#define AINPUT_SOURCE_DPAD 0x00000201
#define AINPUT_SOURCE_GAMEPAD 0x00000401
#define AINPUT_SOURCE_TOUCHSCREEN 0x00001002
#define AINPUT_SOURCE_MOUSE 0x00002002
#define AINPUT_SOURCE_STYLUS 0x00004002
#define AINPUT_SOURCE_TRACKBALL 0x00010004
#define AINPUT_SOURCE_TOUCHPAD 0x00100008
#define AINPUT_SOURCE_JOYSTICK 0x01000010

/* --- MotionEvent actions ------------------------------------------------- */
#define AMOTION_EVENT_ACTION_MASK 0x000000FF
#define AMOTION_EVENT_ACTION_POINTER_INDEX_MASK 0x0000FF00
#define AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT 8
#define AMOTION_EVENT_ACTION_DOWN 0
#define AMOTION_EVENT_ACTION_UP 1
#define AMOTION_EVENT_ACTION_MOVE 2
#define AMOTION_EVENT_ACTION_CANCEL 3
#define AMOTION_EVENT_ACTION_OUTSIDE 4
#define AMOTION_EVENT_ACTION_POINTER_DOWN 5
#define AMOTION_EVENT_ACTION_POINTER_UP 6
#define AMOTION_EVENT_ACTION_HOVER_MOVE 7
#define AMOTION_EVENT_ACTION_SCROLL 8
#define AMOTION_EVENT_ACTION_HOVER_ENTER 9
#define AMOTION_EVENT_ACTION_HOVER_EXIT 10
#define AMOTION_EVENT_ACTION_BUTTON_PRESS 11
#define AMOTION_EVENT_ACTION_BUTTON_RELEASE 12

/* --- MotionEvent button state / action button ---------------------------- */
#define AMOTION_EVENT_BUTTON_PRIMARY 0x00000001
#define AMOTION_EVENT_BUTTON_SECONDARY 0x00000002
#define AMOTION_EVENT_BUTTON_TERTIARY 0x00000004
#define AMOTION_EVENT_BUTTON_BACK 0x00000008
#define AMOTION_EVENT_BUTTON_FORWARD 0x00000010
#define AMOTION_EVENT_BUTTON_STYLUS_PRIMARY 0x00000020
#define AMOTION_EVENT_BUTTON_STYLUS_SECONDARY 0x00000040

/* --- MotionEvent axes ---------------------------------------------------- */
#define AMOTION_EVENT_AXIS_X 0
#define AMOTION_EVENT_AXIS_Y 1
#define AMOTION_EVENT_AXIS_PRESSURE 2
#define AMOTION_EVENT_AXIS_SIZE 3
#define AMOTION_EVENT_AXIS_TOUCH_MAJOR 4
#define AMOTION_EVENT_AXIS_TOUCH_MINOR 5
#define AMOTION_EVENT_AXIS_TOOL_MAJOR 6
#define AMOTION_EVENT_AXIS_TOOL_MINOR 7
#define AMOTION_EVENT_AXIS_ORIENTATION 8
#define AMOTION_EVENT_AXIS_VSCROLL 9
#define AMOTION_EVENT_AXIS_HSCROLL 10
#define AMOTION_EVENT_AXIS_Z 11
#define AMOTION_EVENT_AXIS_RX 12
#define AMOTION_EVENT_AXIS_RY 13
#define AMOTION_EVENT_AXIS_RZ 14
#define AMOTION_EVENT_AXIS_HAT_X 15
#define AMOTION_EVENT_AXIS_HAT_Y 16
#define AMOTION_EVENT_AXIS_LTRIGGER 17
#define AMOTION_EVENT_AXIS_RTRIGGER 18
#define AMOTION_EVENT_AXIS_THROTTLE 19
#define AMOTION_EVENT_AXIS_RUDDER 20
#define AMOTION_EVENT_AXIS_WHEEL 21
#define AMOTION_EVENT_AXIS_GAS 22
#define AMOTION_EVENT_AXIS_BRAKE 23
#define AMOTION_EVENT_AXIS_DISTANCE 24
#define AMOTION_EVENT_AXIS_TILT 25
#define AMOTION_EVENT_AXIS_SCROLL 26
#define AMOTION_EVENT_AXIS_RELATIVE_X 27
#define AMOTION_EVENT_AXIS_RELATIVE_Y 28
#define AMOTION_EVENT_AXIS_GENERIC_1 32

/* --- MotionEvent tool types ---------------------------------------------- */
#define AMOTION_EVENT_TOOL_TYPE_UNKNOWN 0
#define AMOTION_EVENT_TOOL_TYPE_FINGER 1
#define AMOTION_EVENT_TOOL_TYPE_STYLUS 2
#define AMOTION_EVENT_TOOL_TYPE_MOUSE 3
#define AMOTION_EVENT_TOOL_TYPE_ERASER 4
#define AMOTION_EVENT_TOOL_TYPE_PALM 5

/* --- OH_NativeXComponent_EventSourceType values -------------------------- */
#define INPUT_BRIDGE_OHOS_SOURCE_UNKNOWN 0
#define INPUT_BRIDGE_OHOS_SOURCE_MOUSE 1
#define INPUT_BRIDGE_OHOS_SOURCE_TOUCHSCREEN 2
#define INPUT_BRIDGE_OHOS_SOURCE_TOUCHPAD 3
#define INPUT_BRIDGE_OHOS_SOURCE_JOYSTICK 4
#define INPUT_BRIDGE_OHOS_SOURCE_KEYBOARD 5

/* ========================================================================= */
/* Fake Android objects                                                      */
/* ========================================================================= */

#define INPUT_BRIDGE_OBJECT_MAGIC UINT64_C(0x4942534853454E41) /* "IBSHSENA" */

#define INPUT_BRIDGE_MAX_AXES 64
#define INPUT_BRIDGE_MAX_POINTERS 8
#define INPUT_BRIDGE_MAX_HISTORY 4
#define INPUT_BRIDGE_MAX_MOTION_RANGES 32

typedef enum input_bridge_class_id {
    INPUT_BRIDGE_CLASS_UNKNOWN = 0,
    INPUT_BRIDGE_CLASS_KEY_EVENT = 1,
    INPUT_BRIDGE_CLASS_MOTION_EVENT = 2,
    INPUT_BRIDGE_CLASS_INPUT_DEVICE = 3,
    INPUT_BRIDGE_CLASS_MOTION_RANGE = 4,
    INPUT_BRIDGE_CLASS_KEY_CHARACTER_MAP = 5,
    INPUT_BRIDGE_CLASS_MOTION_RANGE_LIST = 6,
    INPUT_BRIDGE_CLASS_MOTION_RANGE_ITERATOR = 7
} input_bridge_class_id;

#define INPUT_BRIDGE_FLAG_IMMORTAL 0x00000001u

/* Every fake object starts with this header.  'magic' is a full 64-bit
 * constant so input_bridge_is_object() can tell our objects apart from
 * fake_jni.c's FakeRef* tokens before touching any other field. */
typedef struct input_bridge_object {
    uint64_t magic;
    uint32_t class_id;
    int32_t refs;
    uint32_t flags;
    uint32_t reserved;
    const char *class_name; /* JNI slash form, e.g. "android/view/KeyEvent" */
} input_bridge_object;

typedef struct input_bridge_key_event {
    input_bridge_object base;
    int32_t action;       /* AKEY_EVENT_ACTION_* */
    int32_t key_code;     /* Android AKEYCODE_* */
    int32_t scan_code;    /* OHOS keycode when translated, else 0 */
    int32_t meta_state;   /* AMETA_* */
    int32_t repeat_count;
    int32_t device_id;
    int32_t source;       /* AINPUT_SOURCE_* */
    int32_t flags;
    int32_t unicode_char;
    int64_t down_time_ms;
    int64_t event_time_ms;
    char characters[8];   /* UTF-8 for KeyEvent.getCharacters() */
} input_bridge_key_event;

typedef struct input_bridge_motion_pointer {
    int32_t id;
    int32_t tool_type; /* AMOTION_EVENT_TOOL_TYPE_* */
    float x;
    float y;
    float pressure;
    float size;
    float touch_major;
    float touch_minor;
    float orientation;
} input_bridge_motion_pointer;

typedef struct input_bridge_motion_history {
    int64_t event_time_ms;
    float x;
    float y;
    float pressure;
    float size;
    float touch_major;
    float touch_minor;
    float axes[INPUT_BRIDGE_MAX_AXES];
} input_bridge_motion_history;

typedef struct input_bridge_motion_event {
    input_bridge_object base;
    int32_t action;        /* packed action | (pointerIndex << 8) */
    int32_t action_button; /* AMOTION_EVENT_BUTTON_* */
    int32_t button_state;  /* bitmask of AMOTION_EVENT_BUTTON_* */
    int32_t meta_state;
    int32_t device_id;
    int32_t source;
    int32_t edge_flags;
    int32_t flags;
    int32_t classification;
    int32_t pointer_count;
    int64_t down_time_ms;
    int64_t event_time_ms;
    float x_precision;
    float y_precision;
    float axes[INPUT_BRIDGE_MAX_AXES];
    input_bridge_motion_pointer pointers[INPUT_BRIDGE_MAX_POINTERS];
    int32_t history_count;
    input_bridge_motion_history history[INPUT_BRIDGE_MAX_HISTORY];
} input_bridge_motion_event;

typedef struct input_bridge_motion_range {
    input_bridge_object base;
    int32_t axis;   /* AMOTION_EVENT_AXIS_* */
    int32_t source; /* AINPUT_SOURCE_* */
    float min;
    float max;
    float flat;
    float fuzz;
    float resolution;
} input_bridge_motion_range;

typedef struct input_bridge_key_character_map {
    input_bridge_object base;
} input_bridge_key_character_map;

typedef struct input_bridge_input_device input_bridge_input_device;

typedef struct input_bridge_motion_range_list {
    input_bridge_object base;
    input_bridge_input_device *device;
} input_bridge_motion_range_list;

typedef struct input_bridge_motion_range_iterator {
    input_bridge_object base;
    input_bridge_input_device *device;
    int32_t index;
} input_bridge_motion_range_iterator;

struct input_bridge_input_device {
    input_bridge_object base;
    int32_t device_id;
    int32_t vendor_id;
    int32_t product_id;
    int32_t sources;
    int32_t keyboard_type;
    int32_t is_virtual;
    const char *name;
    const char *descriptor;
    input_bridge_key_character_map key_character_map;
    int32_t motion_range_count;
    input_bridge_motion_range motion_ranges[INPUT_BRIDGE_MAX_MOTION_RANGES];
    input_bridge_motion_range_list motion_ranges_list;
    input_bridge_motion_range_iterator motion_ranges_iterator;
};

/* ---- Object introspection / reference counting (for fake_jni.c) ---------- */

bool input_bridge_is_object(const void *obj);
const char *input_bridge_class_name(const void *obj);
bool input_bridge_object_isa(const void *obj, const char *class_name);
void *input_bridge_retain(void *obj);
void input_bridge_release(void *obj);
int32_t input_bridge_object_refcount(const void *obj);

/* Caller-created objects start with one reference; release with
 * input_bridge_release().  Public streaming events use these factories only
 * if a caller wants to bypass the queue. */
input_bridge_key_event *input_bridge_new_key_event(void);
input_bridge_motion_event *input_bridge_new_motion_event(void);

/* Immortal default devices: 1 = Keyboard, 2 = Mouse, 3 = Gamepad. */
input_bridge_input_device *input_bridge_get_default_input_device(int32_t device_id);

/* Clears queued events, modifier tracking and mouse button state. */
void input_bridge_reset(void);

/* Optional: override tracked modifier meta state (e.g. from
 * OH_NativeXComponent_GetKeyEventModifierKeyStates or mouse extra info). */
void input_bridge_set_meta_state(int32_t meta_state);
int32_t input_bridge_get_meta_state(void);

/* ========================================================================= */
/* Keycode translator and text helper                                        */
/* ========================================================================= */

/* OH_NativeXComponent_KeyCode -> Android AKEYCODE_*.  Returns
 * AKEYCODE_UNKNOWN (0) for OHOS keys that have no Android equivalent. */
int32_t input_bridge_ohos_keycode_to_android(int32_t ohos_keycode);

/* US-QWERTY character produced by an Android key event (what
 * KeyCharacterMap.get(keyCode, metaState) / KeyEvent.getUnicodeChar return). */
int32_t input_bridge_android_keycode_to_unicode(int32_t android_keycode,
                                                int32_t meta_state);

/* ========================================================================= */
/* Input injection API (XComponent/UI thread -> queue)                       */
/* ========================================================================= */

/* Values match OH_NativeXComponent_KeyAction (DOWN=0, UP=1).
 * Do NOT pass OH_Input_KeyEventAction (CANCEL=0, DOWN=1, UP=2) directly. */
typedef enum input_bridge_key_action {
    INPUT_BRIDGE_KEY_DOWN = 0,
    INPUT_BRIDGE_KEY_UP = 1
} input_bridge_key_action;

/* ohos_keycode: OH_NativeXComponent_KeyCode / multimodalinput KEYCODE_*.
 * ohos_action: INPUT_BRIDGE_KEY_DOWN/UP (OH_NativeXComponent_KeyAction).
 * timestamp_ns: nanoseconds since boot (XComponent key/mouse timestamps);
 *               pass <= 0 to let the bridge use CLOCK_MONOTONIC.
 * ohos_source_type: OH_NativeXComponent_EventSourceType (KEYBOARD=5,
 *               JOYSTICK=4, ...); pass 0 to infer from the keycode. */
bool input_bridge_push_key(int32_t ohos_keycode, int32_t ohos_action,
                           int64_t timestamp_ns, int32_t ohos_source_type);

/* Direct Android-keycode injection.  Does not update the bridge's modifier
 * tracking; meta_state is used verbatim. */
bool input_bridge_push_key_android(int32_t android_keycode, int32_t android_action,
                                   int32_t meta_state, int32_t repeat_count,
                                   int64_t timestamp_ns, int32_t source,
                                   int32_t device_id);

typedef enum input_bridge_mouse_action {
    INPUT_BRIDGE_MOUSE_MOVE = 0,       /* hover if no button held, else drag move */
    INPUT_BRIDGE_MOUSE_DOWN = 1,
    INPUT_BRIDGE_MOUSE_UP = 2,
    INPUT_BRIDGE_MOUSE_SCROLL = 3,
    INPUT_BRIDGE_MOUSE_CANCEL = 4,
    INPUT_BRIDGE_MOUSE_HOVER_MOVE = 5, /* force ACTION_HOVER_MOVE */
    INPUT_BRIDGE_MOUSE_DRAG_MOVE = 6   /* force ACTION_MOVE */
} input_bridge_mouse_action;

typedef struct input_bridge_mouse_input {
    input_bridge_mouse_action action;
    float x;
    float y;
    /* Android AMOTION_EVENT_BUTTON_* bit (identical to the numeric values of
     * OH_NativeXComponent_MouseEventButton).  For DOWN/UP a zero value
     * defaults to AMOTION_EVENT_BUTTON_PRIMARY. */
    int32_t button;
    /* Android AXIS_VSCROLL / AXIS_HSCROLL deltas for SCROLL events. */
    float vscroll;
    float hscroll;
    int64_t timestamp_ns; /* <= 0 => CLOCK_MONOTONIC */
    int32_t source;       /* 0 => AINPUT_SOURCE_MOUSE */
    int32_t device_id;    /* 0 => 2 (default mouse device) */
} input_bridge_mouse_input;

bool input_bridge_push_mouse(const input_bridge_mouse_input *ev);

typedef struct input_bridge_gamepad_state {
    float left_x;        /* AXIS_X   (-1..1) */
    float left_y;        /* AXIS_Y   (-1..1) */
    float right_x;       /* AXIS_Z   (-1..1) */
    float right_y;       /* AXIS_RZ  (-1..1) */
    float hat_x;         /* AXIS_HAT_X (-1..1) */
    float hat_y;         /* AXIS_HAT_Y (-1..1) */
    float left_trigger;  /* AXIS_BRAKE (0..1) */
    float right_trigger; /* AXIS_GAS   (0..1) */
    float ltrigger;      /* AXIS_LTRIGGER (0..1) */
    float rtrigger;      /* AXIS_RTRIGGER (0..1) */
    int32_t button_state; /* optional AMOTION_EVENT_BUTTON_* bits */
    int64_t timestamp_ns;
    int32_t device_id; /* 0 => 3 */
} input_bridge_gamepad_state;

bool input_bridge_push_gamepad(const input_bridge_gamepad_state *state);

/* ---- Drain queue on the Unity thread ------------------------------------ */

size_t input_bridge_pending(void);

/* Pops one queued event as a freshly allocated fake KeyEvent/MotionEvent
 * jobject with one reference owned by the caller.  Returns NULL if empty.
 * Drop the temporary reference with input_bridge_release() after synchronous
 * use (Unity's NewGlobalRef retains its own reference). */
void *input_bridge_pop_jobject(void);

typedef void (*input_bridge_event_callback)(void *user_ctx, void *event_jobject);

/* Pops and dispatches every queued event in FIFO order.  For each event the
 * callback receives a fake KeyEvent/MotionEvent jobject that stays valid for
 * the duration of the callback (Unity's JNI NewGlobalRef hook must retain it
 * if it keeps the event beyond the call).  Returns the number dispatched. */
size_t input_bridge_drain(input_bridge_event_callback cb, void *user_ctx);

/* ========================================================================= */
/* JNI dispatch helpers (called from fake_jni.c)                             */
/* ========================================================================= */

typedef union input_bridge_jvalue {
    int32_t i;
    int64_t j;
    float f;
    double d;
    void *l;
} input_bridge_jvalue;

typedef enum input_bridge_obj_kind {
    INPUT_BRIDGE_OBJ_NONE = 0, /* handled; Java null */
    INPUT_BRIDGE_OBJ_OBJECT,   /* fake input_bridge_object* */
    INPUT_BRIDGE_OBJ_STRING,   /* borrowed NUL-terminated C string */
    INPUT_BRIDGE_OBJ_INT_ARRAY /* borrowed int32_t array */
} input_bridge_obj_kind;

typedef struct input_bridge_obj_result {
    input_bridge_obj_kind kind;
    void *object;
    const char *string;
    const int32_t *ints;
    int32_t int_count;
} input_bridge_obj_result;

/* All handlers return true when the (owner, name, sig) belongs to this bridge
 * and the result was written; false means "not an input method" and the
 * caller should run its normal fake_jni policy.  'self' is the receiver (or
 * the jclass for static methods).  'owner' comparisons accept both slash and
 * dot forms. */
bool input_bridge_handle_jni_int(const char *owner, const char *name, const char *sig,
                                 void *self, const input_bridge_jvalue *args,
                                 int32_t argc, int32_t *out);
bool input_bridge_handle_jni_long(const char *owner, const char *name, const char *sig,
                                  void *self, const input_bridge_jvalue *args,
                                  int32_t argc, int64_t *out);
bool input_bridge_handle_jni_float(const char *owner, const char *name, const char *sig,
                                   void *self, const input_bridge_jvalue *args,
                                   int32_t argc, float *out);
bool input_bridge_handle_jni_boolean(const char *owner, const char *name, const char *sig,
                                     void *self, const input_bridge_jvalue *args,
                                     int32_t argc, bool *out);
bool input_bridge_handle_jni_obj(const char *owner, const char *name, const char *sig,
                                 void *self, const input_bridge_jvalue *args,
                                 int32_t argc, input_bridge_obj_result *out);
bool input_bridge_handle_jni_void(const char *owner, const char *name, const char *sig,
                                  void *self, const input_bridge_jvalue *args,
                                  int32_t argc);

/* Decode JNI Call*MethodV variadic arguments according to a method signature
 * (e.g. "(II)F") into input_bridge_jvalue slots.  Returns the number decoded
 * (or -1 if the signature could not be parsed / out_cap is too small). */
int input_bridge_decode_va_args(const char *sig, va_list args,
                                input_bridge_jvalue *out, int out_cap);

/* Static int fields queried by libunity on android/view/KeyEvent
 * (KEYCODE_CAMERA, KEYCODE_VOLUME_DOWN, KEYCODE_VOLUME_UP, KEYCODE_ZOOM_IN,
 * KEYCODE_ZOOM_OUT, plus a few convenience constants). */
bool input_bridge_get_static_int_field(const char *owner, const char *name, int32_t *out);

#ifdef __cplusplus
}
#endif

#endif /* SILKSONG_INPUT_BRIDGE_H */
