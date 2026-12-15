# Symbol Gap Analysis: `libunity.so` vs OpenHarmony ARM64 NDK

- **Target**: `D:\SilkSong-Neon\cache\android-player-6000.0.61f1\Variations\il2cpp\Release\Libs\arm64-v8a\libunity.so`
- **OHOS Scanned Libs**: `libc.so, libz.so, libvulkan.so, libohaudio.so, libnative_window.so, libhilog_ndk.z.so, libEGL.so, libGLESv3.so`
- **`DT_NEEDED` (8)**: `libandroid.so, liblog.so, libz.so, libEGL.so, libmediandk.so, libm.so, libdl.so, libc.so`
- **Total Undefined Dynamic Symbols**: `428`
- **Directly Matched in OHOS Sysroot**: `310` (72.4%)
- **Missing / Need Shim**: `118`

## Missing Symbols by Category

| Category | Count |
| :--- | ---: |
| other | 67 |
| libandroid (NDK) | 33 |
| bionic/libc | 13 |
| liblog | 4 |
| C++ ABI / libstdc++ | 1 |

### other (67)

```text
AHardwareBuffer_describe
AHardwareBuffer_release
AImageReader_acquireLatestImage
AImageReader_delete
AImageReader_getWindow
AImageReader_newWithUsage
AImageReader_setBufferRemovedListener
AImageReader_setImageListener
AImage_delete
AImage_deleteAsync
AImage_getHardwareBuffer
AImage_getTimestamp
AImage_getWidth
AMEDIAFORMAT_KEY_CHANNEL_COUNT
AMEDIAFORMAT_KEY_COLOR_FORMAT
AMEDIAFORMAT_KEY_COLOR_RANGE
AMEDIAFORMAT_KEY_COLOR_STANDARD
AMEDIAFORMAT_KEY_DURATION
AMEDIAFORMAT_KEY_ENCODER_DELAY
AMEDIAFORMAT_KEY_FRAME_RATE
AMEDIAFORMAT_KEY_HEIGHT
AMEDIAFORMAT_KEY_LANGUAGE
AMEDIAFORMAT_KEY_MIME
AMEDIAFORMAT_KEY_ROTATION
AMEDIAFORMAT_KEY_SAMPLE_RATE
AMEDIAFORMAT_KEY_SLICE_HEIGHT
AMEDIAFORMAT_KEY_STRIDE
AMEDIAFORMAT_KEY_WIDTH
AMediaCodec_configure
AMediaCodec_createDecoderByType
AMediaCodec_delete
AMediaCodec_dequeueInputBuffer
AMediaCodec_dequeueOutputBuffer
AMediaCodec_flush
AMediaCodec_getInputBuffer
AMediaCodec_getOutputBuffer
AMediaCodec_getOutputFormat
AMediaCodec_queueInputBuffer
AMediaCodec_releaseOutputBuffer
AMediaCodec_setOutputSurface
AMediaCodec_start
AMediaCodec_stop
AMediaDataSource_delete
AMediaDataSource_new
AMediaDataSource_setClose
AMediaDataSource_setGetSize
AMediaDataSource_setReadAt
AMediaDataSource_setUserdata
AMediaExtractor_advance
AMediaExtractor_delete
AMediaExtractor_getSampleTime
AMediaExtractor_getSampleTrackIndex
AMediaExtractor_getTrackCount
AMediaExtractor_getTrackFormat
AMediaExtractor_new
AMediaExtractor_readSampleData
AMediaExtractor_seekTo
AMediaExtractor_selectTrack
AMediaExtractor_setDataSource
AMediaExtractor_setDataSourceCustom
AMediaExtractor_setDataSourceFd
AMediaFormat_delete
AMediaFormat_getFloat
AMediaFormat_getInt32
AMediaFormat_getInt64
AMediaFormat_getString
AMediaFormat_setInt32
```

### libandroid (NDK) (33)

```text
AChoreographer_getInstance
AChoreographer_postFrameCallback
AChoreographer_postFrameCallback64
ALooper_acquire
ALooper_addFd
ALooper_forThread
ALooper_pollOnce
ALooper_prepare
ALooper_release
ALooper_removeFd
ALooper_wake
ANativeWindow_acquire
ANativeWindow_fromSurface
ANativeWindow_getHeight
ANativeWindow_getWidth
ANativeWindow_release
ANativeWindow_setBuffersGeometry
ANativeWindow_toSurface
ASensorEventQueue_disableSensor
ASensorEventQueue_enableSensor
ASensorEventQueue_getEvents
ASensorEventQueue_hasEvents
ASensorEventQueue_setEventRate
ASensorManager_createEventQueue
ASensorManager_destroyEventQueue
ASensorManager_getDefaultSensor
ASensorManager_getInstance
ASensorManager_getSensorList
ASensor_getMinDelay
ASensor_getName
ASensor_getResolution
ASensor_getType
ASensor_getVendor
```

### bionic/libc (13)

```text
__FD_ISSET_chk@LIBC
__FD_SET_chk@LIBC
__assert2@LIBC
__errno@LIBC
__gnu_strerror_r@LIBC
__register_atfork@LIBC
__sF@LIBC
__system_property_find@LIBC
__system_property_get@LIBC
__system_property_read@LIBC
android_set_abort_message@LIBC
strtoll_l@LIBC
strtoull_l@LIBC
```

### liblog (4)

```text
__android_log_buf_write
__android_log_print
__android_log_vprint
__android_log_write
```

### C++ ABI / libstdc++ (1)

```text
_ZTH15gDeferredAction
```
