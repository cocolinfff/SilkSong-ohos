# M3 Input Bridge Design — HarmonyOS XComponent -> Unity Android InputEvent

Status: implementation complete in `native/host/input_bridge.h` and
`native/host/input_bridge.c`; integration hooks in `fake_jni.c` and
`entry_probe.cpp` are documented below for the M3 integrator.

Scope of this document

1. The exact JNI contract Unity 6000.0.61f1 (`libunity.so`) uses when it
   receives an `android.view.InputEvent` through
   `UnityPlayer.nativeInjectEvent(Landroid/view/InputEvent;)Z`.
2. The fake Android object model (`KeyEvent`, `MotionEvent`, `InputDevice`,
   `MotionRange`, `KeyCharacterMap`, range `List`/`Iterator`) and its
   reference-counting rules.
3. The complete OHOS keycode -> Android `AKEYCODE_*` mapping and mouse /
   gamepad mapping.
4. The `input_bridge` public API.
5. Exact hooks needed in `fake_jni.c` and `entry_probe.cpp`.
6. Build / verification commands and known gaps.

No OpenHarmony or `fake_jni.h` headers are included by `input_bridge.h/.c`;
the module is plain C11 + pthreads and can also be unit-tested on Linux.

---

## 1. JNI contract recovered from `libunity.so`

Binary analysed:
`cache/android-player-6000.0.61f1/Variations/il2cpp/Release/Libs/arm64-v8a/libunity.so`
(`.text` file offset `0x677b30`, vaddr `0x67bb30`; `.rodata` vaddr == file
offset).

### 1.1 `nativeInjectEvent`

`com/unity3d/player/UnityPlayer.nativeInjectEvent` is registered with
signature `(Landroid/view/InputEvent;)Z` and lives at `libunity.so+0xa59640`.

Observed flow:

1. Argument 3 (`x2`, `jobject`) is the `InputEvent`. It is wrapped with
   `NewGlobalRef` (through the internal wrapper at `0xa2c6d4`).
2. `IsInstanceOf(event, KeyEvent.class)` is called. The cached `KeyEvent`
   class is held at global `G+2360` (`G` is the engine's Java/class cache).
3. If false, `IsInstanceOf(event, MotionEvent.class)` is checked using the
   cached class at `G+2776`.
4. The wrapped event is passed to the native event handler at `0xa63d98`
   (entered through per-branch thunks at `0x194ab40` / `0x194a3f8`), which
   queries the Java methods listed below. The function returns a boolean.

Because this is an `if (KeyEvent) ... else if (MotionEvent) ...` dispatch,
`fake_jni.c`'s current `jni_IsInstanceOf` that always returns `JNI_TRUE` is
not sufficient: every `MotionEvent` would be misclassified as a `KeyEvent`.
`jni_IsInstanceOf` must use `input_bridge_object_isa()` for our objects
(section 5).

### 1.2 Methods queried on `android/view/KeyEvent`

Class cache `G+2360`. All methods are queried with `GetMethodID` and called
through `Call*MethodV`.

| Method | JNI signature | Return | Meaning in our object |
|---|---|---|---|
| `getAction` | `()I` | int | `AKEY_EVENT_ACTION_DOWN=0`, `UP=1`, `MULTIPLE=2` |
| `getCharacters` | `()Ljava/lang/String;` | object | UTF-8 characters for the key (empty/NUL for non-text) |
| `getDeviceId` | `()I` | int | 1 keyboard, 3 gamepad |
| `getDownTime` | `()J` | long | ms timestamp of initial key-down (auto-repeat preserves it) |
| `getEventTime` | `()J` | long | ms timestamp of this event |
| `getFlags` | `()I` | int | 0 |
| `getKeyCode` | `()I` | int | Android `AKEYCODE_*` |
| `getMetaState` | `()I` | int | `AMETA_*` tracked by the bridge |
| `getModifiers` | `()I` | int | `meta_state & AMETA_MODIFIER_MASK` (`0x7770FF`) |
| `getRepeatCount` | `()I` | int | 0 for initial down; 1..n for auto-repeat |
| `getSource` | `()I` | int | `AINPUT_SOURCE_KEYBOARD` (`0x101`) or `GAMEPAD|JOYSTICK` (`0x01000411`) |
| `getUnicodeChar` | `()I` | int | US-QWERTY codepoint (declared `(I)I` is also accepted, arg0 = meta) |
| `isAltPressed` | `()Z` | boolean | `AMETA_ALT_*` bits |
| `isCtrlPressed` | `()Z` | boolean | `AMETA_CTRL_*` bits |
| `isShiftPressed` | `()Z` | boolean | `AMETA_SHIFT_*` bits |

Notes:
- Unity does **not** query `getScanCode()`; `input_bridge` still answers it
  with the original OHOS keycode.
- `getUnicodeChar` is queried as `()I`, not `(I)I`.
- The engine also reads five static int fields from `android/view/KeyEvent`
  via `GetStaticFieldID` + `GetStaticIntField`:

  | Field | Value |
  |---|---|
  | `KEYCODE_CAMERA` | 27 |
  | `KEYCODE_VOLUME_DOWN` | 25 |
  | `KEYCODE_VOLUME_UP` | 24 |
  | `KEYCODE_ZOOM_IN` | 168 |
  | `KEYCODE_ZOOM_OUT` | 169 |

  `input_bridge_get_static_int_field()` also answers `ACTION_DOWN` (0),
  `ACTION_UP` (1) and `ACTION_MULTIPLE` (2) if the cache ever asks for them.

### 1.3 Methods queried on `android/view/MotionEvent`

Class cache `G+2776`.

| Method | JNI signature | Return | Meaning in our object |
|---|---|---|---|
| `axisToString` (static) | `(I)Ljava/lang/String;` | object | `"AXIS_X"`, `"AXIS_Y"`, ... `"AXIS_UNKNOWN"` |
| `getAction` | `()I` | int | packed action + pointer index |
| `getActionButton` | `()I` | int | `AMOTION_EVENT_BUTTON_*` for DOWN/UP, else 0 |
| `getActionIndex` | `()I` | int | 0 (single pointer) |
| `getActionMasked` | `()I` | int | `action & 0xFF` |
| `getAxisValue` | `(II)F` | float | `axes[axis]` (pointer index ignored / must be 0) |
| `getButtonState` | `()I` | int | held mouse buttons bitmask (0..31) |
| `getClassification` | `()I` | int | 0 |
| `getDeviceId` | `()I` | int | 2 mouse, 3 gamepad |
| `getDownTime` | `()J` | long | ms down time |
| `getEdgeFlags` | `()I` | int | 0 |
| `getEventTime` | `()J` | long | ms timestamp |
| `getFlags` | `()I` | int | 0 |
| `getHistoricalAxisValue` | `(III)F` | float | history[pos].axes[axis] |
| `getHistoricalEventTime` | `(I)J` | long | history[pos].event_time_ms |
| `getHistoricalPressure` | `(II)F` | float | history[pos].pressure |
| `getHistoricalSize` | `(II)F` | float | history[pos].size |
| `getHistoricalTouchMajor` | `(II)F` | float | history[pos].touch_major |
| `getHistoricalTouchMinor` | `(II)F` | float | history[pos].touch_minor |
| `getHistoricalX` | `(II)F` | float | history[pos].x |
| `getHistoricalY` | `(II)F` | float | history[pos].y |
| `getHistorySize` | `()I` | int | 0 for streamed events (history array available for manual events) |
| `getMetaState` | `()I` | int | bridge meta state |
| `getOrientation` | `(I)F` | float | pointer[index].orientation (0) |
| `getPointerCount` | `()I` | int | 1 |
| `getPointerId` | `(I)I` | int | 0 |
| `getPressure` | `(I)F` | float | 1 while mouse button held, else 0 (gamepad: 0) |
| `getSize` | `(I)F` | float | 0 |
| `getSource` | `()I` | int | `AINPUT_SOURCE_MOUSE` (`0x2002`) or `GAMEPAD|JOYSTICK` |
| `getToolType` | `(I)I` | int | 3 (`TOOL_TYPE_MOUSE`) for mouse, 0 for gamepad |
| `getTouchMajor` | `()F` | float | pointer[0].touch_major (0) |
| `getTouchMinor` | `()F` | float | pointer[0].touch_minor (0) |
| `getX` | `(I)F` | float | pointer[index].x |
| `getXPrecision` | `()F` | float | 1.0 |
| `getY` | `(I)F` | float | pointer[index].y |
| `getYPrecision` | `()F` | float | 1.0 |
| `obtain` (static) | `(Landroid/view/MotionEvent;)Landroid/view/MotionEvent;` | object | fresh refs=0 copy of the argument |
| `recycle` | `()V` | void | no-op (handled, not logged as unhandled) |

Notes:
- Zero-argument `getX()F` / `getY()F` are not queried; Unity calls the
  `(I)F` overloads.
- Historical methods take `(pointerIndex, historyPos)`; only `getHistoricalAxisValue`
  takes `(axis, pointerIndex, historyPos)`.

### 1.4 Methods queried on `android/view/InputEvent` (superclass)

Class cache `G+2296`. `KeyEvent` and `MotionEvent` both inherit from it.

| Method | JNI signature | Return |
|---|---|---|
| `getDevice` | `()Landroid/view/InputDevice;` | default device matching `source`/`device_id` |
| `getDeviceId` | `()I` | same as subclass |
| `getSource` | `()I` | same as subclass |
| `getEventTime` | `()J` | same as subclass |

`getDevice()` resolves to the immortal default device:
keyboard source -> id 1, mouse/stylus/touchpad/touchscreen -> id 2,
gamepad/joystick source -> id 3. If a non-zero `device_id` was stored on the
event and matches a default device, that id wins.

### 1.5 Methods queried on `android/view/InputDevice`

Class cache `G+2008`.

| Method | JNI signature | Kind | Meaning |
|---|---|---|---|
| `getDevice` | `(I)Landroid/view/InputDevice;` | static | default device by id, NULL otherwise |
| `getDeviceIds` | `()[I` | static | `{1, 2, 3}` |
| `getId` | `()I` | int | 1 / 2 / 3 |
| `getKeyCharacterMap` | `()Landroid/view/KeyCharacterMap;` | object | embedded KCM |
| `getMotionRange` | `(I)Landroid/view/InputDevice$MotionRange;` | object | first range with that axis or NULL |
| `getMotionRanges` | `()Ljava/util/List;` | object | embedded `List` over the device ranges |
| `getName` | `()Ljava/lang/String;` | object | e.g. `"HarmonyOS Gamepad"` |
| `getProductId` | `()I` | int | 1 keyboard, 2 mouse, 0 gamepad |
| `getSources` | `()I` | int | device source bitmask |
| `getVendorId` | `()I` | int | 1 keyboard, 2 mouse, 0 gamepad |
| `isVirtual` | `()Z` | boolean | false |
| `getDescriptor` (extra) | `()Ljava/lang/String;` | object | stable ASCII id |

Default devices (immortal, ids fixed):

| id | Name | Sources | Motion ranges |
|---|---|---|---|
| 1 | HarmonyOS Keyboard | `AINPUT_SOURCE_KEYBOARD` (0x101) | none |
| 2 | HarmonyOS Mouse | `AINPUT_SOURCE_MOUSE` (0x2002) | X, Y (0..100000), VSCROLL, HSCROLL (-10..10) |
| 3 | HarmonyOS Gamepad | `GAMEPAD \| JOYSTICK` (0x01000411) | X, Y, Z, RZ, HAT_X, HAT_Y (-1..1); BRAKE, GAS, LTRIGGER, RTRIGGER (0..1) |

Every gamepad MotionRange reports `getSource() == device sources`
(`0x01000411`), so the InputSystem Android backend's `(source & JOYSTICK)`
test succeeds. `X/Y/Z/RZ/HAT_X/HAT_Y` use the standard Android joystick axes
(`0`, `1`, `11`, `14`, `15`, `16`); triggers use `GAS=22`, `BRAKE=23`,
`LTRIGGER=17`, `RTRIGGER=18`.

### 1.6 Methods queried on `android/view/InputDevice$MotionRange`

Class cache `G+2216`; Unity checks `IsInstanceOf(range, MotionRange)` before
calling these.

| Method | JNI signature | Meaning |
|---|---|---|
| `getAxis` | `()I` | `AMOTION_EVENT_AXIS_*` |
| `getFlat` | `()F` | flat zone |
| `getRange` | `()F` | `max - min` |
| `getSource` | `()I` | source mask of the range |
| `getMin` / `getMax` / `getFuzz` / `getResolution` (extra) | `()F` | range internals |

### 1.7 Methods queried on `android/view/KeyCharacterMap`

Class cache `G+2328`.

| Method | JNI signature | Meaning |
|---|---|---|
| `get` | `(II)I` | `(keyCode, metaState) -> US-QWERTY codepoint` |

### 1.8 `getMotionRanges()` list iteration

The engine calls `InputDevice.getMotionRanges()`, then iterates through the
resulting `java.util.List`:

| Owner | Method | JNI signature |
|---|---|---|
| `java/util/List` | `iterator` | `()Ljava/util/Iterator;` |
| `java/util/Iterator` | `hasNext` | `()Z` |
| `java/util/Iterator` | `next` | `()Ljava/lang/Object;` |

The conversion helper addresses observed in `libunity.so` are `0x1840f54`
(`List.iterator`), `0x1840bbc` (`Iterator.hasNext`) and `0x1840c58`
(`Iterator.next`). `input_bridge` implements both as embedded immortal
objects on each device. `List.iterator()` resets the cursor to 0; `next()`
returns the next `MotionRange` object and advances, or Java null at the end.
`List.size()` and `List.isEmpty()` are also answered.

### 1.9 JNI raw env offsets (for reference)

Confirmed against `fake_jni.h`: `FindClass` 48, `IsInstanceOf` 256,
`GetMethodID` 264, `CallObjectMethodV` 280, `CallBooleanMethodV` 304,
`CallIntMethodV` 400, `CallLongMethodV` 424, `CallFloatMethodV` 448,
`CallVoidMethodV` 496, `GetStaticMethodID` 904,
`CallStaticObjectMethodV` 920, `GetStaticFieldID` 1152,
`GetStaticIntField` 1200.

---

## 2. Fake object model and lifetime

Every fake object starts with `input_bridge_object`:

```c
typedef struct input_bridge_object {
    uint64_t magic;        /* INPUT_BRIDGE_OBJECT_MAGIC = "IBSHSENA" */
    uint32_t class_id;     /* input_bridge_class_id */
    int32_t  refs;         /* atomic reference count */
    uint32_t flags;        /* INPUT_BRIDGE_FLAG_IMMORTAL = 1 */
    uint32_t reserved;
    const char *class_name;/* "android/view/KeyEvent", etc. */
} input_bridge_object;
```

- `input_bridge_is_object(ptr)` checks the 64-bit magic first, so it is safe
  to call on `fake_jni.c`'s `FakeRef*` tokens (no crash, no false positive).
- Reference counting is atomic (`__atomic_*`).
  - Queue-created `KeyEvent`/`MotionEvent` (`input_bridge_pop_jobject`) start
    with `refs = 1` owned by the delivery callback. `input_bridge_drain`
    releases that reference after the callback returns. Unity's
    `NewGlobalRef` must retain; its `DeleteGlobalRef` must release.
  - Objects returned by `MotionEvent.obtain(...)` are fresh copies with
    `refs = 0`: Unity's sequential `NewGlobalRef` takes them to 1, and the
    matching `DeleteGlobalRef` frees them. (If a caller never retains such a
    copy it leaks one small allocation, never use-after-free.)
  - Default devices, their KCM, `MotionRange`s, range `List` and `Iterator`
    are `IMMORTAL` (`refs = INT32_MAX`) and live in static storage; retain /
    release are no-ops.
- `input_bridge_object_isa()` implements the hierarchy:
  - `KeyEvent` isa `android/view/KeyEvent`, `android/view/InputEvent`,
    `java/lang/Object`.
  - `MotionEvent` isa `android/view/MotionEvent`, `android/view/InputEvent`,
    `java/lang/Object`.
  - `InputDevice$MotionRange` isa `android/view/InputDevice$MotionRange`.
  - range `List` isa `java/util/List`, `java/util/Collection`.
  - range `Iterator` isa `java/util/Iterator`.
  - All class names are accepted in slash or dot form.

---

## 3. OHOS keycode -> Android `AKEYCODE_*`

Source of OHOS values:
`sysroot/usr/include/multimodalinput/oh_key_code.h` via
`ace/xcomponent/native_interface_xcomponent.h`.

The translator `input_bridge_ohos_keycode_to_android(int32_t)` returns
`AKEYCODE_UNKNOWN` (0) for OHOS keycodes without an Android equivalent.

### 3.1 Range mappings

| OHOS keycode range | Android keycode |
|---|---|
| 2000..2009 (`KEYCODE_0`..`KEYCODE_9`) | `7 + (c - 2000)` (`AKEYCODE_0`..`AKEYCODE_9` = 7..16) |
| 2012..2016 (`DPAD_UP`..`DPAD_CENTER`) | `19 + (c - 2012)` (`DPAD_UP`=19..`DPAD_CENTER`=23) |
| 2017..2042 (`KEYCODE_A`..`KEYCODE_Z`) | `29 + (c - 2017)` (`AKEYCODE_A`=29..`AKEYCODE_Z`=54) |
| 2043..2064 (`COMMA`..`SLASH`) | `55 + (c - 2043)` (`AKEYCODE_COMMA`=55..`AKEYCODE_SLASH`=76) |
| 2070..2122 (`ESCAPE`..`NUMPAD_RIGHT_PAREN`) | `111 + (c - 2070)` (`AKEYCODE_ESCAPE`=111..`AKEYCODE_NUMPAD_RIGHT_PAREN`=163) |

The 2070..2122 range is contiguous in the same order on both platforms:
ESCAPE, FORWARD_DEL, CTRL_LEFT, CTRL_RIGHT, CAPS_LOCK, SCROLL_LOCK,
META_LEFT, META_RIGHT, FUNCTION, SYSRQ, BREAK, MOVE_HOME, MOVE_END, INSERT,
FORWARD, MEDIA_PLAY, MEDIA_PAUSE, MEDIA_CLOSE, MEDIA_EJECT, MEDIA_RECORD,
F1..F12, NUM_LOCK, NUMPAD_0..9, NUMPAD_DIVIDE, NUMPAD_MULTIPLY,
NUMPAD_SUBTRACT, NUMPAD_ADD, NUMPAD_DOT, NUMPAD_COMMA, NUMPAD_ENTER,
NUMPAD_EQUALS, NUMPAD_LEFT_PAREN, NUMPAD_RIGHT_PAREN.

### 3.2 Explicit key table (common keys)

| OHOS key | OHOS code | Android key | Android code |
|---|---:|---|---:|
| `KEYCODE_0`..`9` | 2000..2009 | `AKEYCODE_0`..`9` | 7..16 |
| `KEYCODE_STAR` | 2010 | `AKEYCODE_STAR` | 17 |
| `KEYCODE_POUND` | 2011 | `AKEYCODE_POUND` | 18 |
| `KEYCODE_DPAD_UP` | 2012 | `AKEYCODE_DPAD_UP` | 19 |
| `KEYCODE_DPAD_DOWN` | 2013 | `AKEYCODE_DPAD_DOWN` | 20 |
| `KEYCODE_DPAD_LEFT` | 2014 | `AKEYCODE_DPAD_LEFT` | 21 |
| `KEYCODE_DPAD_RIGHT` | 2015 | `AKEYCODE_DPAD_RIGHT` | 22 |
| `KEYCODE_DPAD_CENTER` | 2016 | `AKEYCODE_DPAD_CENTER` | 23 |
| `KEYCODE_A` | 2017 | `AKEYCODE_A` | 29 |
| `KEYCODE_B` | 2018 | `AKEYCODE_B` | 30 |
| `KEYCODE_C` | 2019 | `AKEYCODE_C` | 31 |
| `KEYCODE_D` | 2020 | `AKEYCODE_D` | 32 |
| `KEYCODE_E` | 2021 | `AKEYCODE_E` | 33 |
| `KEYCODE_F` | 2022 | `AKEYCODE_F` | 34 |
| `KEYCODE_G` | 2023 | `AKEYCODE_G` | 35 |
| `KEYCODE_H` | 2024 | `AKEYCODE_H` | 36 |
| `KEYCODE_I` | 2025 | `AKEYCODE_I` | 37 |
| `KEYCODE_J` | 2026 | `AKEYCODE_J` | 38 |
| `KEYCODE_K` | 2027 | `AKEYCODE_K` | 39 |
| `KEYCODE_L` | 2028 | `AKEYCODE_L` | 40 |
| `KEYCODE_M` | 2029 | `AKEYCODE_M` | 41 |
| `KEYCODE_N` | 2030 | `AKEYCODE_N` | 42 |
| `KEYCODE_O` | 2031 | `AKEYCODE_O` | 43 |
| `KEYCODE_P` | 2032 | `AKEYCODE_P` | 44 |
| `KEYCODE_Q` | 2033 | `AKEYCODE_Q` | 45 |
| `KEYCODE_R` | 2034 | `AKEYCODE_R` | 46 |
| `KEYCODE_S` | 2035 | `AKEYCODE_S` | 47 |
| `KEYCODE_T` | 2036 | `AKEYCODE_T` | 48 |
| `KEYCODE_U` | 2037 | `AKEYCODE_U` | 49 |
| `KEYCODE_V` | 2038 | `AKEYCODE_V` | 50 |
| `KEYCODE_W` | 2039 | `AKEYCODE_W` | 51 |
| `KEYCODE_X` | 2040 | `AKEYCODE_X` | 52 |
| `KEYCODE_Y` | 2041 | `AKEYCODE_Y` | 53 |
| `KEYCODE_Z` | 2042 | `AKEYCODE_Z` | 54 |
| `KEYCODE_COMMA` | 2043 | `AKEYCODE_COMMA` | 55 |
| `KEYCODE_PERIOD` | 2044 | `AKEYCODE_PERIOD` | 56 |
| `KEYCODE_ALT_LEFT` | 2045 | `AKEYCODE_ALT_LEFT` | 57 |
| `KEYCODE_ALT_RIGHT` | 2046 | `AKEYCODE_ALT_RIGHT` | 58 |
| `KEYCODE_SHIFT_LEFT` | 2047 | `AKEYCODE_SHIFT_LEFT` | 59 |
| `KEYCODE_SHIFT_RIGHT` | 2048 | `AKEYCODE_SHIFT_RIGHT` | 60 |
| `KEYCODE_TAB` | 2049 | `AKEYCODE_TAB` | 61 |
| `KEYCODE_SPACE` | 2050 | `AKEYCODE_SPACE` | 62 |
| `KEYCODE_SYM` | 2051 | `AKEYCODE_SYM` | 63 |
| `KEYCODE_EXPLORER` | 2052 | `AKEYCODE_EXPLORER` | 64 |
| `KEYCODE_ENVELOPE` | 2053 | `AKEYCODE_ENVELOPE` | 65 |
| `KEYCODE_ENTER` | 2054 | `AKEYCODE_ENTER` | 66 |
| `KEYCODE_DEL` (Backspace) | 2055 | `AKEYCODE_DEL` | 67 |
| `KEYCODE_GRAVE` | 2056 | `AKEYCODE_GRAVE` | 68 |
| `KEYCODE_MINUS` | 2057 | `AKEYCODE_MINUS` | 69 |
| `KEYCODE_EQUALS` | 2058 | `AKEYCODE_EQUALS` | 70 |
| `KEYCODE_LEFT_BRACKET` | 2059 | `AKEYCODE_LEFT_BRACKET` | 71 |
| `KEYCODE_RIGHT_BRACKET` | 2060 | `AKEYCODE_RIGHT_BRACKET` | 72 |
| `KEYCODE_BACKSLASH` | 2061 | `AKEYCODE_BACKSLASH` | 73 |
| `KEYCODE_SEMICOLON` | 2062 | `AKEYCODE_SEMICOLON` | 74 |
| `KEYCODE_APOSTROPHE` | 2063 | `AKEYCODE_APOSTROPHE` | 75 |
| `KEYCODE_SLASH` | 2064 | `AKEYCODE_SLASH` | 76 |
| `KEYCODE_AT` | 2065 | `AKEYCODE_AT` | 77 |
| `KEYCODE_PLUS` | 2066 | `AKEYCODE_PLUS` | 81 |
| `KEYCODE_MENU` | 2067 | `AKEYCODE_MENU` | 82 |
| `KEYCODE_PAGE_UP` | 2068 | `AKEYCODE_PAGE_UP` | 92 |
| `KEYCODE_PAGE_DOWN` | 2069 | `AKEYCODE_PAGE_DOWN` | 93 |
| `KEYCODE_ESCAPE` | 2070 | `AKEYCODE_ESCAPE` | 111 |
| `KEYCODE_FORWARD_DEL` | 2071 | `AKEYCODE_FORWARD_DEL` | 112 |
| `KEYCODE_CTRL_LEFT` | 2072 | `AKEYCODE_CTRL_LEFT` | 113 |
| `KEYCODE_CTRL_RIGHT` | 2073 | `AKEYCODE_CTRL_RIGHT` | 114 |
| `KEYCODE_CAPS_LOCK` | 2074 | `AKEYCODE_CAPS_LOCK` | 115 |
| `KEYCODE_SCROLL_LOCK` | 2075 | `AKEYCODE_SCROLL_LOCK` | 116 |
| `KEYCODE_META_LEFT` | 2076 | `AKEYCODE_META_LEFT` | 117 |
| `KEYCODE_META_RIGHT` | 2077 | `AKEYCODE_META_RIGHT` | 118 |
| `KEYCODE_FUNCTION` | 2078 | `AKEYCODE_FUNCTION` | 119 |
| `KEYCODE_SYSRQ` | 2079 | `AKEYCODE_SYSRQ` | 120 |
| `KEYCODE_BREAK` | 2080 | `AKEYCODE_BREAK` | 121 |
| `KEYCODE_MOVE_HOME` | 2081 | `AKEYCODE_MOVE_HOME` | 122 |
| `KEYCODE_MOVE_END` | 2082 | `AKEYCODE_MOVE_END` | 123 |
| `KEYCODE_INSERT` | 2083 | `AKEYCODE_INSERT` | 124 |
| `KEYCODE_FORWARD` | 2084 | `AKEYCODE_FORWARD` | 125 |
| `KEYCODE_MEDIA_PLAY` | 2085 | `AKEYCODE_MEDIA_PLAY` | 126 |
| `KEYCODE_MEDIA_PAUSE` | 2086 | `AKEYCODE_MEDIA_PAUSE` | 127 |
| `KEYCODE_MEDIA_CLOSE` | 2087 | `AKEYCODE_MEDIA_CLOSE` | 128 |
| `KEYCODE_MEDIA_EJECT` | 2088 | `AKEYCODE_MEDIA_EJECT` | 129 |
| `KEYCODE_MEDIA_RECORD` | 2089 | `AKEYCODE_MEDIA_RECORD` | 130 |
| `KEYCODE_F1`..`F12` | 2090..2101 | `AKEYCODE_F1`..`F12` | 131..142 |
| `KEYCODE_NUM_LOCK` | 2102 | `AKEYCODE_NUM_LOCK` | 143 |
| `KEYCODE_NUMPAD_0`..`9` | 2103..2112 | `AKEYCODE_NUMPAD_0`..`9` | 144..153 |
| `KEYCODE_NUMPAD_DIVIDE` | 2113 | `AKEYCODE_NUMPAD_DIVIDE` | 154 |
| `KEYCODE_NUMPAD_MULTIPLY` | 2114 | `AKEYCODE_NUMPAD_MULTIPLY` | 155 |
| `KEYCODE_NUMPAD_SUBTRACT` | 2115 | `AKEYCODE_NUMPAD_SUBTRACT` | 156 |
| `KEYCODE_NUMPAD_ADD` | 2116 | `AKEYCODE_NUMPAD_ADD` | 157 |
| `KEYCODE_NUMPAD_DOT` | 2117 | `AKEYCODE_NUMPAD_DOT` | 158 |
| `KEYCODE_NUMPAD_COMMA` | 2118 | `AKEYCODE_NUMPAD_COMMA` | 159 |
| `KEYCODE_NUMPAD_ENTER` | 2119 | `AKEYCODE_NUMPAD_ENTER` | 160 |
| `KEYCODE_NUMPAD_EQUALS` | 2120 | `AKEYCODE_NUMPAD_EQUALS` | 161 |
| `KEYCODE_NUMPAD_LEFT_PAREN` | 2121 | `AKEYCODE_NUMPAD_LEFT_PAREN` | 162 |
| `KEYCODE_NUMPAD_RIGHT_PAREN` | 2122 | `AKEYCODE_NUMPAD_RIGHT_PAREN` | 163 |

Early / media / system keycodes:

| OHOS key | OHOS code | Android key | Android code |
|---|---:|---|---:|
| `KEYCODE_FN` | 0 | `AKEYCODE_FUNCTION` | 119 |
| `KEYCODE_HOME` | 1 | `AKEYCODE_HOME` | 3 |
| `KEYCODE_BACK` | 2 | `AKEYCODE_BACK` | 4 |
| `KEYCODE_SEARCH` | 9 | `AKEYCODE_SEARCH` | 84 |
| `KEYCODE_MEDIA_PLAY_PAUSE` | 10 | `AKEYCODE_MEDIA_PLAY_PAUSE` | 85 |
| `KEYCODE_MEDIA_STOP` | 11 | `AKEYCODE_MEDIA_STOP` | 86 |
| `KEYCODE_MEDIA_NEXT` | 12 | `AKEYCODE_MEDIA_NEXT` | 87 |
| `KEYCODE_MEDIA_PREVIOUS` | 13 | `AKEYCODE_MEDIA_PREVIOUS` | 88 |
| `KEYCODE_MEDIA_REWIND` | 14 | `AKEYCODE_MEDIA_REWIND` | 89 |
| `KEYCODE_MEDIA_FAST_FORWARD` | 15 | `AKEYCODE_MEDIA_FAST_FORWARD` | 90 |
| `KEYCODE_VOLUME_UP` | 16 | `AKEYCODE_VOLUME_UP` | 24 |
| `KEYCODE_VOLUME_DOWN` | 17 | `AKEYCODE_VOLUME_DOWN` | 25 |
| `KEYCODE_POWER` | 18 | `AKEYCODE_POWER` | 26 |
| `KEYCODE_CAMERA` | 19 | `AKEYCODE_CAMERA` | 27 |
| `KEYCODE_VOLUME_MUTE` | 22 | `AKEYCODE_VOLUME_MUTE` | 164 |
| `KEYCODE_MUTE` | 23 | `AKEYCODE_MUTE` | 91 |
| `KEYCODE_BRIGHTNESS_UP` | 40 | `AKEYCODE_BRIGHTNESS_UP` | 221 |
| `KEYCODE_BRIGHTNESS_DOWN` | 41 | `AKEYCODE_BRIGHTNESS_DOWN` | 220 |
| `KEYCODE_SLEEP` | 2600 | `AKEYCODE_SLEEP` | 223 |
| `KEYCODE_ZOOM_IN` | 2698 | `AKEYCODE_ZOOM_IN` | 168 |
| `KEYCODE_ZOOM_OUT` | 2699 | `AKEYCODE_ZOOM_OUT` | 169 |

Gamepad / joystick keycodes (XComponent source type `JOYSTICK = 4` or key
codes in this block are routed to default InputDevice id 3 with source
`GAMEPAD | JOYSTICK`):

| OHOS key | OHOS code | Android key | Android code |
|---|---:|---|---:|
| `KEYCODE_BUTTON_A` | 2301 | `AKEYCODE_BUTTON_A` | 96 |
| `KEYCODE_BUTTON_B` | 2302 | `AKEYCODE_BUTTON_B` | 97 |
| `KEYCODE_BUTTON_C` | 2303 | `AKEYCODE_BUTTON_C` | 98 |
| `KEYCODE_BUTTON_X` | 2304 | `AKEYCODE_BUTTON_X` | 99 |
| `KEYCODE_BUTTON_Y` | 2305 | `AKEYCODE_BUTTON_Y` | 100 |
| `KEYCODE_BUTTON_Z` | 2306 | `AKEYCODE_BUTTON_Z` | 101 |
| `KEYCODE_BUTTON_L1` | 2307 | `AKEYCODE_BUTTON_L1` | 102 |
| `KEYCODE_BUTTON_R1` | 2308 | `AKEYCODE_BUTTON_R1` | 103 |
| `KEYCODE_BUTTON_L2` | 2309 | `AKEYCODE_BUTTON_L2` | 104 |
| `KEYCODE_BUTTON_R2` | 2310 | `AKEYCODE_BUTTON_R2` | 105 |
| `KEYCODE_BUTTON_SELECT` | 2311 | `AKEYCODE_BUTTON_SELECT` | 109 |
| `KEYCODE_BUTTON_START` | 2312 | `AKEYCODE_BUTTON_START` | 108 |
| `KEYCODE_BUTTON_MODE` | 2313 | `AKEYCODE_BUTTON_MODE` | 110 |
| `KEYCODE_BUTTON_THUMBL` | 2314 | `AKEYCODE_BUTTON_THUMBL` | 106 |
| `KEYCODE_BUTTON_THUMBR` | 2315 | `AKEYCODE_BUTTON_THUMBR` | 107 |

Any other OHOS keycode (including F13..F24 2816..2827, 3..8, 20/21, 24..39,
42.., 2123..2300, 2316..2599, 2601..2697, >=2700) translates to
`AKEYCODE_UNKNOWN` and `input_bridge_push_key` drops it (returns `false`).

### 3.3 Unicode / characters

`input_bridge_android_keycode_to_unicode(keycode, meta_state)` produces the
same answer as Android's US-QWERTY key character map:

- A..Z respects Shift XOR Caps Lock.
- 0..9 uses `)!@#$%^&*(` when Shift is held.
- Space, Enter (`\n`), Tab (`\t`), punctuation (shifted and unshifted),
  numpad digits/operators and `STAR`/`POUND` are mapped.
- Modifier keys, arrows, Escape and Enter-as-control return 0.
- `KeyEvent.characters` is the UTF-8 encoding of the codepoint (ASCII-1 byte
  for the game's keys; this buffer is 8 bytes and NUL terminated).

Meta state is tracked automatically from translated key events:
`SHIFT_LEFT/RIGHT`, `ALT_LEFT/RIGHT`, `CTRL_LEFT/RIGHT`, `META_LEFT/RIGHT`
set both their side bit and the combined `*_ON` bit on DOWN and clear them
on UP; Caps Lock, Num Lock and Scroll Lock toggle on DOWN. Gamepad buttons do
not affect meta state.

Auto-repeat: a repeated DOWN for a key already held increments
`repeat_count` and preserves the original `down_time_ms`; a fresh DOWN
resets it to 0. This avoids the controller/key repeat stuck issue seen in
`refs/SilksongAndroid/PlayerActivity.java`.

---

## 4. Mouse and gamepad mapping

### 4.1 Mouse (`OH_NativeXComponent_MouseEvent` -> fake `MotionEvent`)

OHOS `OH_NativeXComponent_MouseEvent` fields used: `x`, `y`, `timestamp`
(nanoseconds), `action`, `button`.

| OHOS `action` | Value | `input_bridge_mouse_action` | Android action | Notes |
|---|---:|---|---|---|
| `MOUSE_NONE` | 0 | — | — | ignored |
| `MOUSE_PRESS` | 1 | `INPUT_BRIDGE_MOUSE_DOWN` | `ACTION_DOWN` (0) | `action_button = button`, `button_state \|= button` |
| `MOUSE_RELEASE` | 2 | `INPUT_BRIDGE_MOUSE_UP` | `ACTION_UP` (1) | `action_button = button`, `button_state &= ~button` |
| `MOUSE_MOVE` | 3 | `INPUT_BRIDGE_MOUSE_MOVE` | `ACTION_MOVE` (2) if any button held, else `ACTION_HOVER_MOVE` (7) | `down_time` set when first button goes down |
| `MOUSE_CANCEL` | 4 | `INPUT_BRIDGE_MOUSE_CANCEL` | `ACTION_CANCEL` (3) | clears `button_state` |

Mouse button bit values are numerically identical on both platforms:

| OHOS button | Value | Android `AMOTION_EVENT_BUTTON_*` | Value |
|---|---:|---|---:|
| `LEFT_BUTTON` | 0x01 | `BUTTON_PRIMARY` | 0x01 |
| `RIGHT_BUTTON` | 0x02 | `BUTTON_SECONDARY` | 0x02 |
| `MIDDLE_BUTTON` | 0x04 | `BUTTON_TERTIARY` | 0x04 |
| `BACK_BUTTON` | 0x08 | `BUTTON_BACK` | 0x08 |
| `FORWARD_BUTTON` | 0x10 | `BUTTON_FORWARD` | 0x10 |

Default MotionEvent fields for mouse events:

- `source = AINPUT_SOURCE_MOUSE` (`0x2002`), `device_id = 2`.
- `pointer_count = 1`, `pointer_id = 0`, `tool_type = TOOL_TYPE_MOUSE (3)`.
- `x`, `y` are stored in pointer 0 and also in `AXIS_X (0)`,
  `AXIS_Y (1)`.
- `getXPrecision()/getYPrecision()` = 1.0, `getPressure()` = 1.0 while a
  button is held else 0.0, `size/touchMajor/touchMinor/orientation` = 0.
- `down_time_ms` = time of first PRESS while buttons were all released;
  MOVE/UP preserve it.
- `meta_state` mirrors the bridge key modifier state.

Scroll: OHOS XComponent mouse callbacks do not deliver wheel deltas.
`input_bridge_push_mouse()` accepts `INPUT_BRIDGE_MOUSE_SCROLL` with
`vscroll`/`hscroll`, producing `ACTION_SCROLL (8)` and setting
`AXIS_VSCROLL (9)` / `AXIS_HSCROLL (10)`. Feed this from an axis event
callback (`OH_NativeXComponent_RegisterUIInputEventCallback`, API 12, axis
events only) or `OH_Input_*` axis monitor; see section 6.4.

### 4.2 Gamepad

- Buttons arrive as key events (OHOS source type `JOYSTICK=4` or OHOS
  keycodes 2301..2315); `input_bridge_push_key()` maps them to
  `AKEYCODE_BUTTON_*`, virtual device id 3, source `GAMEPAD|JOYSTICK`, and
  leaves modifier state untouched.
- Analog axes are injected with `input_bridge_push_gamepad(&state)`:
  - `left_x -> AXIS_X (0)`, `left_y -> AXIS_Y (1)`,
    `right_x -> AXIS_Z (11)`, `right_y -> AXIS_RZ (14)`,
    `hat_x -> AXIS_HAT_X (15)`, `hat_y -> AXIS_HAT_Y (16)`,
    `left_trigger -> AXIS_BRAKE (23)` and `ltrigger -> AXIS_LTRIGGER (17)`,
    `right_trigger -> AXIS_GAS (22)` and `rtrigger -> AXIS_RTRIGGER (18)`.
  - Produces `ACTION_MOVE`, `pointer_count = 1`,
    `tool_type = TOOL_TYPE_UNKNOWN (0)`, `source = GAMEPAD|JOYSTICK`,
    `device_id = 3`.
- The default gamepad `InputDevice` advertises matching MotionRanges so
  Unity's InitialSystem Android `AndroidGameController`/`AndroidSupport`
  code sees left stick (X/Y), right stick (Z/RZ), dpad (HAT_X/HAT_Y) and
  triggers as joystick-class axes.

---

## 5. `fake_jni.c` integration hooks (required)

The M3 integrator owns `native/host/fake_jni.c`. Add
`#include "input_bridge.h"` and the following changes. Without the
`IsInstanceOf` / `NewGlobalRef` / dispatch hooks, input will not work
correctly.

### 5.1 Object guards in `ref_name`, `ref_text`, `class_of_object`

Every log line and every method lookup can receive one of our input objects.
`FakeRef` and `input_bridge_object` have different layouts, so guard first:

```c
static const char* ref_name(jobject o)
{
    if (input_bridge_is_object(o)) return input_bridge_class_name(o);
    const FakeRef* r = (const FakeRef*)o;
    if (!r) return "null";
    return r->name ? r->name : "?";
}

static const char* ref_text(jobject o)
{
    if (input_bridge_is_object(o)) return NULL;
    const FakeRef* r = (const FakeRef*)o;
    return r ? r->text : NULL;
}

static FakeRef* class_of_object(jobject obj)
{
    if (input_bridge_is_object(obj))
        return class_ref(input_bridge_class_name(obj));
    /* ...existing body... */
}
```

### 5.2 `GetObjectClass`, `IsInstanceOf`, global refs

```c
static jclass JNICALL jni_GetObjectClass(JNIEnv env, jobject obj)
{
    (void)env;
    return (jclass)class_of_object(obj); /* class_of_object now handles bridge */
}

static jboolean JNICALL jni_IsInstanceOf(JNIEnv env, jobject obj, jclass cls)
{
    (void)env;
    if (input_bridge_is_object(obj)) {
        const FakeRef* c = (const FakeRef*)cls;
        return input_bridge_object_isa(obj, c && c->name ? c->name : NULL)
                   ? JNI_TRUE : JNI_FALSE;
    }
    /* keep existing blanket policy for FakeRef objects */
    fake_jni_log(FAKE_JNI_LOG_DEBUG, "IsInstanceOf(%s, %s) -> true",
                 ref_name(obj), ref_name(cls));
    return JNI_TRUE;
}

static jobject JNICALL jni_NewGlobalRef(JNIEnv env, jobject obj)
{
    (void)env;
    if (input_bridge_is_object(obj)) {
        fake_jni_log(FAKE_JNI_LOG_DEBUG, "NewGlobalRef(%s)",
                     input_bridge_class_name(obj));
        return (jobject)input_bridge_retain(obj);
    }
    fake_jni_log(FAKE_JNI_LOG_DEBUG, "NewGlobalRef(%s)", ref_name(obj));
    return obj;
}

static void JNICALL jni_DeleteGlobalRef(JNIEnv env, jobject obj)
{
    (void)env;
    if (input_bridge_is_object(obj)) {
        input_bridge_release(obj);
    }
}
```

Do **not** retain in `NewLocalRef`/`DeleteLocalRef` unless you also release
on every `DeleteLocalRef`: the current fake_jni local-ref functions are
no-ops, and the queue's delivery reference is released by
`input_bridge_drain()` after the callback.

### 5.3 Decode helper for `Call*MethodV`

Unity's internal call wrappers use the V entry points (addresses observed:
`0x1821618` CallIntMethodV, `0x18257b4` CallFloatMethodV, `0x1821618` /
`0x1821360` CallObjectMethodV, `0x1821444` CallBooleanMethodV,
`0x1825508` CallStaticObjectMethodV, `0x1825968` CallLongMethodV,
`0x182128c` CallVoidMethodV). They pass standard JNI varargs.
`input_bridge_decode_va_args()` uses an internal `va_copy`, so the original
`va_list` stays untouched for fake_jni's existing fallback dispatch.

Add these helper functions near the top of `fake_jni.c` (after `string_ref`
/ `class_ref`/`array_new` are declared; `array_new` is currently defined
at line ~1174, so either forward-declare it or place the bridge object
result helper after it):

```c
static jobject bridge_obj_result_to_jobject(const input_bridge_obj_result* r);

static bool bridge_try_object(const FakeRef* m, jobject self, va_list args,
                              jobject* out)
{
    if (!m || !m->owner || !m->name || !m->sig) return false;
    input_bridge_jvalue av[8];
    int argc = input_bridge_decode_va_args(m->sig, args, av, 8);
    if (argc < 0) return false;
    input_bridge_obj_result r;
    if (!input_bridge_handle_jni_obj(m->owner, m->name, m->sig, self,
                                     av, argc, &r))
        return false;
    *out = bridge_obj_result_to_jobject(&r);
    return true;
}
```

`bridge_obj_result_to_jobject`:

```c
static jobject bridge_obj_result_to_jobject(const input_bridge_obj_result* r)
{
    switch (r->kind) {
    case INPUT_BRIDGE_OBJ_NONE:
        return NULL;
    case INPUT_BRIDGE_OBJ_OBJECT:
        return (jobject)r->object;
    case INPUT_BRIDGE_OBJ_STRING:
        return (jobject)string_ref(r->string ? r->string : "");
    case INPUT_BRIDGE_OBJ_INT_ARRAY: {
        FakeRef* a = array_new(r->int_count, sizeof(jint));
        if (a && a->aux && r->ints && r->int_count > 0) {
            memcpy(a->aux, r->ints, (size_t)r->int_count * sizeof(jint));
        }
        return (jobject)a;
    }
    }
    return NULL;
}
```

Note: `string_ref` copies the string (`dupstr`), so the borrowed
`KeyEvent.characters` pointer does not outlive the event; the int array
copies `{1,2,3}` because `getDeviceIds()` is read with `GetIntArrayRegion`.

### 5.4 Call wrappers to update

`jni_CallObjectMethodV` and `jni_CallStaticObjectMethodV`:

```c
static jobject JNICALL jni_CallObjectMethodV(JNIEnv env, jobject self,
                                             jmethodID mid, va_list args)
{
    (void)env;
    log_call("CallObjectMethod", self, mid);
    const FakeRef* m = (const FakeRef*)mid;
    jobject bridge_out = NULL;
    if (bridge_try_object(m, self, args, &bridge_out)) return bridge_out;
    jobject a0 = NULL;
    if (sig_takes_args(m)) a0 = va_arg(args, jobject);
    return dispatch_from_mid(mid, self, a0);
}
```

`jni_CallStaticObjectMethodV` is identical except its `self` is the
`jclass cls` (`bridge_try_object(m, cls, args, ...)`). Static methods
`MotionEvent.axisToString`, `MotionEvent.obtain`, `InputDevice.getDevice`
and `InputDevice.getDeviceIds` are handled by `input_bridge_handle_jni_obj`
before it requires an instance receiver, so passing `cls` is correct.

`jni_CallIntMethodV` / `Long` / `Float` / `Boolean` / `Void` (and the
`CallStatic*` counterparts): decode args and call the corresponding
handler before the existing dispatch. Example for int:

```c
static jint JNICALL jni_CallIntMethodV(JNIEnv env, jobject self,
                                       jmethodID mid, va_list args)
{
    (void)env;
    log_call("CallIntMethod", self, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m) {
        input_bridge_jvalue av[8];
        int argc = input_bridge_decode_va_args(m->sig, args, av, 8);
        int32_t v;
        if (argc >= 0 &&
            input_bridge_handle_jni_int(m->owner, m->name, m->sig, self,
                                        av, argc, &v)) {
            return (jint)v;
        }
    }
    return dispatch_int_call(m ? m->owner : "?", m ? m->name : "?", self);
}
```

- Long: same with `input_bridge_handle_jni_long` and `int64_t v`.
- Float: same with `input_bridge_handle_jni_float` and `float v`.
- Boolean: call `input_bridge_handle_jni_boolean`; if it returns false, run
  the existing `dispatch_boolean_call_arg` path. Remember the existing path
  needs `a0` when `sig_takes_args(m)`, so either read `a0` before decoding
  (the decode helper does not consume the original `va_list`) or prefer the
  decoded object argument when the first signature argument is an object.
- Void: decode args and call `input_bridge_handle_jni_void`; if handled,
  return without logging unhandled (`MotionEvent.recycle()` takes this path).

`CallStaticIntMethodV`, `CallStaticLongMethodV`, `CallStaticFloatMethodV`,
`CallStaticBooleanMethodV`, `CallStaticVoidMethodV` follow the same pattern
passing `cls` as `self`. (`DEFINE_PRIM_CALL` / `DEFINE_STATIC_PRIM_CALL`
currently ignore `va_list`; replace those instantiations or wrap them.)

Unity 6000.0.61f1 uses the V call wrappers listed above. The `Call*MethodA`
variants are present in fake_jni for completeness; they can be converted
with a small loop over `const jvalue*` using the same signature decoder if
needed later.

### 5.5 Static int fields

Replace the body of `jni_GetStaticIntField` (line ~993) with:

```c
static jint JNICALL jni_GetStaticIntField(JNIEnv env, jclass cls, jfieldID fid)
{
    (void)env; (void)cls;
    const FakeRef* f = (const FakeRef*)fid;
    int32_t v = 0;
    if (f && input_bridge_get_static_int_field(f->owner, f->name, &v))
        return (jint)v;
    if (f && f->name && !strcmp(f->name, "SDK_INT")) return 34;
    return 0;
}
```

`jni_GetStaticFieldID` already stores `owner` = `ref_name(cls)`; no change
is needed for that path.

### 5.6 Method-ID lookup and logging

`jni_GetMethodID` / `jni_GetStaticMethodID` call `ref_name(cls)` where
`cls` is a `FakeRef` class object, so they already work unchanged. Logging
`self` through the guarded `ref_name`/`log_call` is safe once section 5.1 is
applied.

---

## 6. `entry_probe.cpp` integration (planned for M3 integrator)

`entry_probe.cpp` is owned by another worker; the following are the exact
hooks required. All input callbacks run on the UI thread and only push to
the bridge's mutex-protected queue; Unity's `nativeInjectEvent` is called
from the existing render thread.

### 6.1 Includes and callbacks

```cpp
#include "input_bridge.h"
```

Register mouse and key callbacks in `Init()` after
`OH_NativeXComponent_RegisterCallback(component, &g_callbacks)`:

```cpp
static void OnMouseEvent(OH_NativeXComponent* component, void* window) {
    OH_NativeXComponent_MouseEvent me;
    if (OH_NativeXComponent_GetMouseEvent(component, window, &me) !=
        OH_NATIVEXCOMPONENT_RESULT_SUCCESS) return;

    input_bridge_mouse_input ev{};
    ev.x = me.x;
    ev.y = me.y;
    ev.button = (int32_t)me.button;
    ev.timestamp_ns = me.timestamp;
    switch (me.action) {
    case OH_NATIVEXCOMPONENT_MOUSE_PRESS:
        ev.action = INPUT_BRIDGE_MOUSE_DOWN; break;
    case OH_NATIVEXCOMPONENT_MOUSE_RELEASE:
        ev.action = INPUT_BRIDGE_MOUSE_UP; break;
    case OH_NATIVEXCOMPONENT_MOUSE_MOVE:
        ev.action = INPUT_BRIDGE_MOUSE_MOVE; break;
    case OH_NATIVEXCOMPONENT_MOUSE_CANCEL:
        ev.action = INPUT_BRIDGE_MOUSE_CANCEL; break;
    default:
        return;
    }
    input_bridge_push_mouse(&ev);
}

static void OnKeyEvent(OH_NativeXComponent* component, void* window) {
    (void)window;
    OH_NativeXComponent_KeyEvent* ke = nullptr;
    if (OH_NativeXComponent_GetKeyEvent(component, &ke) !=
            OH_NATIVEXCOMPONENT_RESULT_SUCCESS || ke == nullptr) return;

    OH_NativeXComponent_KeyAction action = OH_NATIVEXCOMPONENT_KEY_ACTION_UNKNOWN;
    OH_NativeXComponent_KeyCode code = KEYCODE_UNKNOWN;
    OH_NativeXComponent_EventSourceType source = OH_NATIVEXCOMPONENT_SOURCE_TYPE_UNKNOWN;
    int64_t timestamp_ns = 0;
    OH_NativeXComponent_GetKeyEventAction(ke, &action);
    OH_NativeXComponent_GetKeyEventCode(ke, &code);
    OH_NativeXComponent_GetKeyEventSourceType(ke, &source);
    OH_NativeXComponent_GetKeyEventTimestamp(ke, &timestamp_ns);

    /* XComponent KeyAction is DOWN=0, UP=1 (same as INPUT_BRIDGE_KEY_*).
     * Do not pass OH_Input_KeyEventAction values here. */
    input_bridge_push_key((int32_t)code, (int32_t)action,
                          timestamp_ns, (int32_t)source);
}

static OH_NativeXComponent_MouseEvent_Callback g_mouse_callbacks{};
// In Init(), after the existing RegisterCallback:
g_mouse_callbacks.DispatchMouseEvent = OnMouseEvent;
// g_mouse_callbacks.DispatchHoverEvent = OnHoverEvent; // optional
OH_NativeXComponent_RegisterMouseEventCallback(component, &g_mouse_callbacks);
OH_NativeXComponent_RegisterKeyEventCallback(component, OnKeyEvent);
```

Check the exact `OH_NativeXComponent_KeyAction` enumerator names against
`native_interface_xcomponent.h` / `multimodalinput` headers when compiling
(the header with `GetKeyEventAction` is the authoritative one; the numeric
contract is DOWN=0, UP=1, UNKNOWN=-1). `OH_NativeXComponent_GetKeyEvent`
returning a borrowed event pointer is valid only inside the callback;
`input_bridge_push_key` copies everything into the queue.

Optional modifier sync (API 20): `OH_NativeXComponent_GetKeyEventModifierKeyStates`
returns OHOS modifier bits, which are **not** numerically identical to
Android `AMETA_*`; only call `input_bridge_set_meta_state()` with a
translated `AMETA_*` mask. The default bridge already tracks Shift / Ctrl /
Alt / Meta / Caps Lock from key DOWN/UP events.

### 6.2 Drain queue in the existing render loop

Inside `run_m1b_probe()` where `nativeInjectEvent` and the render thread are
set up:

```cpp
void* inject_event = fn_lookup(nullptr, "nativeInjectEvent",
                               "(Landroid/view/InputEvent;)Z");
```

Then inside the render thread loop, immediately **before**
`nativeRender(render_env, nullptr)`:

```cpp
struct InputDrainCtx {
    JNIEnv* env;
    void* fn;
};
InputDrainCtx drain_ctx{render_env, inject_event};
auto inject_cb = [](void* user, void* event_jobject) {
    auto* c = static_cast<InputDrainCtx*>(user);
    if (c->fn == nullptr) return;
    reinterpret_cast<jboolean (*)(JNIEnv, jobject, jobject)>(c->fn)(
        c->env, nullptr, static_cast<jobject>(event_jobject));
};
// each frame:
if (inject_event != nullptr) {
    input_bridge_drain(inject_cb, &drain_ctx);
}
```

`drain_ctx` can be constructed once before the `for (;;)` loop. The render
thread env is the same `JNIEnv` fake_jni handed to `nativeRender`.

Cleanup: call `input_bridge_reset()` on surface destruction / shutdown to
drop queued events and sticky modifier/button state.

### 6.3 Focus

Register `OH_NativeXComponent_RegisterFocusEventCallback` if needed; on
focus loss, inject key UP for held keys or simply call
`input_bridge_reset()` and push a mouse `CANCEL` so Unity does not retain
held state.

### 6.4 Gamepad axes and mouse wheel (axis events)

XComponent's mouse and key callbacks do not carry analog axes or wheel
deltas. Two supported paths on OHOS PC:

1. `OH_NativeXComponent_RegisterUIInputEventCallback(component, cb,
   ARKUI_UIINPUTEVENT_TYPE_AXIS)` (API 12+; axis events only). Read axis
   values from `ArkUI_UIInputEvent` (`arkui/ui_input_event.h`).
2. An `OH_Input_*` event monitor / interceptor in multimodalinput.

For wheel deltas call `input_bridge_push_mouse()` with
`action = INPUT_BRIDGE_MOUSE_SCROLL`, `vscroll`/`hscroll`, and the current
cursor x/y. For joystick axes accumulate the state and call
`input_bridge_push_gamepad()` when it changes. Gamepad buttons arrive via
the normal key callback with source type `JOYSTICK = 4`.

---

## 7. Public API summary (`input_bridge.h`)

Queue / UI-thread side:

- `bool input_bridge_push_key(ohos_keycode, ohos_action, timestamp_ns,
  ohos_source_type)` – translates OHOS keycode, updates modifier state and
  repeat/down_time tracking, enqueues a `KeyEvent`. Drops unmapped keys.
- `bool input_bridge_push_key_android(android_keycode, android_action,
  meta_state, repeat_count, timestamp_ns, source, device_id)` – direct
  Android injection; does not update modifier tracking.
- `bool input_bridge_push_mouse(const input_bridge_mouse_input*)` – mouse
  move/press/release/scroll/cancel/hover/drag; updates button state.
- `bool input_bridge_push_gamepad(const input_bridge_gamepad_state*)` –
  gamepad analog state as a `GAMEPAD|JOYSTICK` MotionEvent.
- `void input_bridge_reset(void)` – clears queue, meta, buttons, repeat
  table.
- `void input_bridge_set_meta_state(int32_t)` /
  `int32_t input_bridge_get_meta_state(void)`.

Unity-thread / JNI side:

- `size_t input_bridge_pending(void)`.
- `void *input_bridge_pop_jobject(void)` – returns a fresh `KeyEvent` or
  `MotionEvent` with one caller-owned reference, or NULL.
- `size_t input_bridge_drain(input_bridge_event_callback cb, void *ctx)` –
  FIFO drain; releases the delivery reference after each callback.
- `bool input_bridge_is_object(const void*)`,
  `const char *input_bridge_class_name(const void*)`,
  `bool input_bridge_object_isa(const void*, const char*)`,
  `void *input_bridge_retain(void*)`, `void input_bridge_release(void*)`,
  `int32_t input_bridge_object_refcount(const void*)`.
- `int32_t input_bridge_ohos_keycode_to_android(int32_t)`,
  `int32_t input_bridge_android_keycode_to_unicode(int32_t, int32_t)`.
- `input_bridge_key_event *input_bridge_new_key_event(void)`,
  `input_bridge_motion_event *input_bridge_new_motion_event(void)`,
  `input_bridge_input_device *input_bridge_get_default_input_device(int32_t)`.
- `input_bridge_handle_jni_int / long / float / boolean / obj / void`.
- `int input_bridge_decode_va_args(const char *sig, va_list, ...)`.
- `bool input_bridge_get_static_int_field(owner, name, int32_t *out)`.

`input_bridge_is_object` is safe on `FakeRef*`; `class_name` returns
`"java/lang/Object"` for non-bridge pointers.

---

## 8. Build and verification

Compile check with the DevEco OHOS NDK clang (no explicit `--sysroot`
needed; clang finds the OHOS sysroot for the target):

```sh
NDK="/c/Program Files/Huawei/DevEco Studio/sdk/default/openharmony/native"
"$NDK/llvm/bin/clang.exe" --target=aarch64-linux-ohos \
    -std=c11 -Wall -Wextra -Werror \
    -c /d/SilkSong-Neon/native/host/input_bridge.c \
    -o /tmp/input_bridge.o
```

Verified result: exit code 0, no warnings.

A host smoke test was also compiled with GCC `-std=c11 -Wall -Wextra -Werror`
against `input_bridge.c` under WSL Ubuntu and passed, covering:
OHOS->Android translator ranges and edges, Unicode/Shift/Caps, key queue
push/pop and handlers, refcount retain/release, mouse down/move/up/scroll
(x, y, button state, scroll axis), gamepad axis mapping and device
resolution, static `InputDevice.getDevice`/`getDeviceIds`, MotionRange list
iteration, static `MotionEvent.axisToString`, `va_list` signature decoding,
and the five `KeyEvent` static int fields.

When integrating `fake_jni.c`, add `input_bridge.c` to the host build
alongside `fake_jni.c` and `vulkan_ohos_shim.c` (it only needs libc +
pthread; no extra link libraries).

---

## 9. Known gaps / follow-ups

- **Touch** is not bridged in this worker; M3 desktop focus is keyboard,
  mouse and gamepad. The object model supports multiple pointers/history if
  touch is added later via `input_bridge_new_motion_event()`.
- **Mouse wheel** is not part of `OH_NativeXComponent_MouseEvent`; requires
  the UIInputEvent axis callback / OH_Input axis monitor described in 6.4.
- **Gamepad analog axes** likewise require the axis-event or OH_Input source;
  the bridge provides `input_bridge_push_gamepad()` but XComponent key/mouse
  callbacks alone do not supply sticks/triggers.
- **`HOVER_ENTER` / `HOVER_EXIT`** are not emitted by the current push API;
  MOVE with no buttons emits `ACTION_HOVER_MOVE`. Unity's Android input
  backend consumes hover moves for mouse position; add explicit actions in
  a follow-up if a menu needs enter/exit.
- **Multiple mouse buttons** during a single press/release still use
  `ACTION_DOWN`/`ACTION_UP` (not `ACTION_POINTER_DOWN`/`BUTTON_PRESS`),
  which matches what Unity's mouse path consumes; `button_state` carries
  the full bitmask.
- **Static int fields**: only the five `KeyEvent` fields observed in
  disassembly (plus ACTION_* extras) are answered; if a future code path
  reads other static fields, add them to
  `input_bridge_get_static_int_field()`.
- **`KeyEvent.getCharacters`** is a UTF-8 C string (ASCII for keyboard
  keys), not a Java `char[]`; the Unity query is
  `()Ljava/lang/String;` and only ASCII/UTF-8 game keys are expected.
- **`isInstanceOf` must be fixed in `fake_jni.c`** before testing input;
  otherwise all `MotionEvent`s take the KeyEvent branch and every call
  falls back to zero.
