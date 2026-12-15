/*
 * fake_jni.h — a Java-free JNI environment for libunity.so
 * ---------------------------------------------------------------------------
 * Part of the SilkSong-Neon port of Hollow Knight: Silksong (Unity 6000.0.61f1,
 * ARM64 / IL2CPP / Vulkan) to HarmonyOS PC.
 *
 * Why this exists
 * ---------------
 * libunity.so exports JNI_OnLoad/JNI_OnUnload and registers twelve classes of
 * native methods through JNIEnv::RegisterNatives.  On Android an ART runtime
 * provides the JavaVM/JNIEnv; on HarmonyOS there is no Java.  This header
 * provides a minimal, fully logging stand-in:
 *
 *   - a JavaVM whose AttachCurrentThread/GetEnv hand out the fake JNIEnv;
 *   - a JNIEnv function table that covers the whole JNINativeInterface_ ABI
 *     (every slot is callable; unimplemented slots log instead of crashing);
 *   - faithful implementations for the calls Unity actually makes during
 *     boot: FindClass, GetObjectClass, GetMethodID/GetStaticMethodID,
 *     RegisterNatives, NewGlobalRef, string access, Call*Method, field access;
 *   - a small policy layer that answers the handful of Java callbacks the
 *     engine requires to find its own libraries and data:
 *
 *       Class.getClassLoader()                     -> fake ClassLoader
 *       ClassLoader.findLibrary("il2cpp")          -> cfg.il2cpp_path
 *       Class.forName(name, true, loader)          -> interned class token
 *       Activity/Context.getPackageCodePath()      -> cfg.data_apk_path
 *       Context.getApplicationInfo().nativeLibraryDir
 *       Context.getFilesDir()/getCacheDir()/...    -> fake java.io.File
 *
 * ABI notes (important)
 * ---------------------
 * Unity is compiled against the C++ JNI ABI: `JNIEnv` and `JavaVM` are
 * pointers to one-field structs whose first member is the function-table
 * pointer.  Native code does `ldr x8, [env]` to obtain the table.  The
 * typedefs below reproduce exactly that ABI.  Do not change them to plain
 * table pointers.
 *
 * The OpenHarmony NDK does not ship <jni.h>, and we must not depend on it
 * anyway; this header is self-contained.
 *
 * Ownership: native/host/ (Worker 3).  See docs/UNITY_BOOT_AND_VULKAN.md.
 */

#ifndef SILKSONG_FAKE_JNI_H
#define SILKSONG_FAKE_JNI_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------------- */
/* Basic JNI types (mirrors the NDK's jni.h on LP64/ARM64)                    */
/* ------------------------------------------------------------------------- */

typedef uint8_t  jboolean;
typedef int8_t   jbyte;
typedef uint16_t jchar;
typedef int16_t  jshort;
typedef int32_t  jint;
typedef int64_t  jlong;
typedef float    jfloat;
typedef double   jdouble;
typedef jint     jsize;

typedef void* jobject;
typedef jobject jclass;
typedef jobject jstring;
typedef jobject jarray;
typedef jobject jthrowable;
typedef jobject jweak;

typedef jarray jobjectArray;
typedef jarray jbooleanArray;
typedef jarray jbyteArray;
typedef jarray jcharArray;
typedef jarray jshortArray;
typedef jarray jintArray;
typedef jarray jlongArray;
typedef jarray jfloatArray;
typedef jarray jdoubleArray;

typedef jint jobjectRefType;

/* In the NDK these are opaque pointers to C++-ish tag structs; the ABI is
 * "one machine word", which is all that matters here. */
typedef void* jmethodID;
typedef void* jfieldID;

typedef union jvalue {
    jboolean z;
    jbyte    b;
    jchar    c;
    jshort   s;
    jint     i;
    jlong    j;
    jfloat   f;
    jdouble  d;
    jobject  l;
} jvalue;

typedef struct {
    const char* name;
    const char* signature;
    void*       fnPtr;
} JNINativeMethod;

/* ------------------------------------------------------------------------- */
/* Constants                                                                  */
/* ------------------------------------------------------------------------- */

#define JNI_FALSE 0
#define JNI_TRUE  1

#define JNI_OK          0
#define JNI_ERR        (-1)
#define JNI_EDETACHED  (-2)
#define JNI_EVERSION   (-3)
#define JNI_ENOMEM     (-4)
#define JNI_EEXIST     (-5)
#define JNI_EINVAL     (-6)

#define JNI_COMMIT 1
#define JNI_ABORT  2

#define JNI_VERSION_1_1 0x00010001
#define JNI_VERSION_1_2 0x00010002
#define JNI_VERSION_1_4 0x00010004
#define JNI_VERSION_1_6 0x00010006
#define JNI_VERSION_1_8 0x00010008
#define JNI_VERSION_9   0x00090000

#define JNI_LOCAL_REF_TYPE   1
#define JNI_GLOBAL_REF_TYPE  2
#define JNI_WEAK_GLOBAL_REF_TYPE 3

#ifndef JNICALL
#define JNICALL
#endif

/* ------------------------------------------------------------------------- */
/* Function-table types                                                       */
/* ------------------------------------------------------------------------- */

struct JNINativeInterface_;
struct JNIInvokeInterface_;

/* One-field structs: [0] == function table.  This is the C++ JNI ABI. */
typedef struct FakeJNIEnv_ {
    const struct JNINativeInterface_* functions;
} FakeJNIEnv;

typedef struct FakeJavaVM_ {
    const struct JNIInvokeInterface_* functions;
} FakeJavaVM;

typedef FakeJNIEnv* JNIEnv;
typedef FakeJavaVM* JavaVM;

/* The full JNINativeInterface_ in the exact order of jni.h (JNI 1.6 + the
 * Java 9 GetModule tail slot).  Order is ABI: every slot is one pointer. */
struct JNINativeInterface_ {
    void* reserved0;
    void* reserved1;
    void* reserved2;
    void* reserved3;

    jint        (JNICALL* GetVersion)(JNIEnv env);
    jclass      (JNICALL* DefineClass)(JNIEnv env, const char* name, jobject loader,
                                       const jbyte* buf, jsize len);
    jclass      (JNICALL* FindClass)(JNIEnv env, const char* name);
    jmethodID   (JNICALL* FromReflectedMethod)(JNIEnv env, jobject method);
    jfieldID    (JNICALL* FromReflectedField)(JNIEnv env, jobject field);
    jobject     (JNICALL* ToReflectedMethod)(JNIEnv env, jclass cls, jmethodID mid,
                                             jboolean isStatic);
    jclass      (JNICALL* GetSuperclass)(JNIEnv env, jclass cls);
    jboolean    (JNICALL* IsAssignableFrom)(JNIEnv env, jclass cls1, jclass cls2);
    jobject     (JNICALL* ToReflectedField)(JNIEnv env, jclass cls, jfieldID fid,
                                            jboolean isStatic);

    jint        (JNICALL* Throw)(JNIEnv env, jthrowable obj);
    jint        (JNICALL* ThrowNew)(JNIEnv env, jclass cls, const char* msg);
    jthrowable  (JNICALL* ExceptionOccurred)(JNIEnv env);
    void        (JNICALL* ExceptionDescribe)(JNIEnv env);
    void        (JNICALL* ExceptionClear)(JNIEnv env);
    void        (JNICALL* FatalError)(JNIEnv env, const char* msg);

    jint        (JNICALL* PushLocalFrame)(JNIEnv env, jint capacity);
    jobject     (JNICALL* PopLocalFrame)(JNIEnv env, jobject result);

    jobject     (JNICALL* NewGlobalRef)(JNIEnv env, jobject obj);
    void        (JNICALL* DeleteGlobalRef)(JNIEnv env, jobject obj);
    void        (JNICALL* DeleteLocalRef)(JNIEnv env, jobject obj);
    jboolean    (JNICALL* IsSameObject)(JNIEnv env, jobject obj1, jobject obj2);
    jobject     (JNICALL* NewLocalRef)(JNIEnv env, jobject obj);
    jint        (JNICALL* EnsureLocalCapacity)(JNIEnv env, jint capacity);

    jobject     (JNICALL* AllocObject)(JNIEnv env, jclass cls);
    jobject     (JNICALL* NewObject)(JNIEnv env, jclass cls, jmethodID mid, ...);
    jobject     (JNICALL* NewObjectV)(JNIEnv env, jclass cls, jmethodID mid, va_list args);
    jobject     (JNICALL* NewObjectA)(JNIEnv env, jclass cls, jmethodID mid,
                                      const jvalue* args);

    jclass      (JNICALL* GetObjectClass)(JNIEnv env, jobject obj);
    jboolean    (JNICALL* IsInstanceOf)(JNIEnv env, jobject obj, jclass cls);

    jmethodID   (JNICALL* GetMethodID)(JNIEnv env, jclass cls, const char* name,
                                       const char* sig);

    jobject     (JNICALL* CallObjectMethod)(JNIEnv env, jobject obj, jmethodID mid, ...);
    jobject     (JNICALL* CallObjectMethodV)(JNIEnv env, jobject obj, jmethodID mid,
                                             va_list args);
    jobject     (JNICALL* CallObjectMethodA)(JNIEnv env, jobject obj, jmethodID mid,
                                             const jvalue* args);

    jboolean    (JNICALL* CallBooleanMethod)(JNIEnv env, jobject obj, jmethodID mid, ...);
    jboolean    (JNICALL* CallBooleanMethodV)(JNIEnv env, jobject obj, jmethodID mid,
                                              va_list args);
    jboolean    (JNICALL* CallBooleanMethodA)(JNIEnv env, jobject obj, jmethodID mid,
                                              const jvalue* args);

    jbyte       (JNICALL* CallByteMethod)(JNIEnv env, jobject obj, jmethodID mid, ...);
    jbyte       (JNICALL* CallByteMethodV)(JNIEnv env, jobject obj, jmethodID mid,
                                           va_list args);
    jbyte       (JNICALL* CallByteMethodA)(JNIEnv env, jobject obj, jmethodID mid,
                                           const jvalue* args);

    jchar       (JNICALL* CallCharMethod)(JNIEnv env, jobject obj, jmethodID mid, ...);
    jchar       (JNICALL* CallCharMethodV)(JNIEnv env, jobject obj, jmethodID mid,
                                           va_list args);
    jchar       (JNICALL* CallCharMethodA)(JNIEnv env, jobject obj, jmethodID mid,
                                           const jvalue* args);

    jshort      (JNICALL* CallShortMethod)(JNIEnv env, jobject obj, jmethodID mid, ...);
    jshort      (JNICALL* CallShortMethodV)(JNIEnv env, jobject obj, jmethodID mid,
                                            va_list args);
    jshort      (JNICALL* CallShortMethodA)(JNIEnv env, jobject obj, jmethodID mid,
                                            const jvalue* args);

    jint        (JNICALL* CallIntMethod)(JNIEnv env, jobject obj, jmethodID mid, ...);
    jint        (JNICALL* CallIntMethodV)(JNIEnv env, jobject obj, jmethodID mid,
                                          va_list args);
    jint        (JNICALL* CallIntMethodA)(JNIEnv env, jobject obj, jmethodID mid,
                                          const jvalue* args);

    jlong       (JNICALL* CallLongMethod)(JNIEnv env, jobject obj, jmethodID mid, ...);
    jlong       (JNICALL* CallLongMethodV)(JNIEnv env, jobject obj, jmethodID mid,
                                           va_list args);
    jlong       (JNICALL* CallLongMethodA)(JNIEnv env, jobject obj, jmethodID mid,
                                           const jvalue* args);

    jfloat      (JNICALL* CallFloatMethod)(JNIEnv env, jobject obj, jmethodID mid, ...);
    jfloat      (JNICALL* CallFloatMethodV)(JNIEnv env, jobject obj, jmethodID mid,
                                            va_list args);
    jfloat      (JNICALL* CallFloatMethodA)(JNIEnv env, jobject obj, jmethodID mid,
                                            const jvalue* args);

    jdouble     (JNICALL* CallDoubleMethod)(JNIEnv env, jobject obj, jmethodID mid, ...);
    jdouble     (JNICALL* CallDoubleMethodV)(JNIEnv env, jobject obj, jmethodID mid,
                                             va_list args);
    jdouble     (JNICALL* CallDoubleMethodA)(JNIEnv env, jobject obj, jmethodID mid,
                                             const jvalue* args);

    void        (JNICALL* CallVoidMethod)(JNIEnv env, jobject obj, jmethodID mid, ...);
    void        (JNICALL* CallVoidMethodV)(JNIEnv env, jobject obj, jmethodID mid,
                                           va_list args);
    void        (JNICALL* CallVoidMethodA)(JNIEnv env, jobject obj, jmethodID mid,
                                           const jvalue* args);

    jobject     (JNICALL* CallNonvirtualObjectMethod)(JNIEnv env, jobject obj, jclass cls,
                                                      jmethodID mid, ...);
    jobject     (JNICALL* CallNonvirtualObjectMethodV)(JNIEnv env, jobject obj, jclass cls,
                                                       jmethodID mid, va_list args);
    jobject     (JNICALL* CallNonvirtualObjectMethodA)(JNIEnv env, jobject obj, jclass cls,
                                                       jmethodID mid, const jvalue* args);

    jboolean    (JNICALL* CallNonvirtualBooleanMethod)(JNIEnv env, jobject obj, jclass cls,
                                                       jmethodID mid, ...);
    jboolean    (JNICALL* CallNonvirtualBooleanMethodV)(JNIEnv env, jobject obj, jclass cls,
                                                        jmethodID mid, va_list args);
    jboolean    (JNICALL* CallNonvirtualBooleanMethodA)(JNIEnv env, jobject obj, jclass cls,
                                                        jmethodID mid, const jvalue* args);

    jbyte       (JNICALL* CallNonvirtualByteMethod)(JNIEnv env, jobject obj, jclass cls,
                                                    jmethodID mid, ...);
    jbyte       (JNICALL* CallNonvirtualByteMethodV)(JNIEnv env, jobject obj, jclass cls,
                                                     jmethodID mid, va_list args);
    jbyte       (JNICALL* CallNonvirtualByteMethodA)(JNIEnv env, jobject obj, jclass cls,
                                                     jmethodID mid, const jvalue* args);

    jchar       (JNICALL* CallNonvirtualCharMethod)(JNIEnv env, jobject obj, jclass cls,
                                                    jmethodID mid, ...);
    jchar       (JNICALL* CallNonvirtualCharMethodV)(JNIEnv env, jobject obj, jclass cls,
                                                     jmethodID mid, va_list args);
    jchar       (JNICALL* CallNonvirtualCharMethodA)(JNIEnv env, jobject obj, jclass cls,
                                                     jmethodID mid, const jvalue* args);

    jshort      (JNICALL* CallNonvirtualShortMethod)(JNIEnv env, jobject obj, jclass cls,
                                                     jmethodID mid, ...);
    jshort      (JNICALL* CallNonvirtualShortMethodV)(JNIEnv env, jobject obj, jclass cls,
                                                      jmethodID mid, va_list args);
    jshort      (JNICALL* CallNonvirtualShortMethodA)(JNIEnv env, jobject obj, jclass cls,
                                                      jmethodID mid, const jvalue* args);

    jint        (JNICALL* CallNonvirtualIntMethod)(JNIEnv env, jobject obj, jclass cls,
                                                   jmethodID mid, ...);
    jint        (JNICALL* CallNonvirtualIntMethodV)(JNIEnv env, jobject obj, jclass cls,
                                                    jmethodID mid, va_list args);
    jint        (JNICALL* CallNonvirtualIntMethodA)(JNIEnv env, jobject obj, jclass cls,
                                                    jmethodID mid, const jvalue* args);

    jlong       (JNICALL* CallNonvirtualLongMethod)(JNIEnv env, jobject obj, jclass cls,
                                                    jmethodID mid, ...);
    jlong       (JNICALL* CallNonvirtualLongMethodV)(JNIEnv env, jobject obj, jclass cls,
                                                     jmethodID mid, va_list args);
    jlong       (JNICALL* CallNonvirtualLongMethodA)(JNIEnv env, jobject obj, jclass cls,
                                                     jmethodID mid, const jvalue* args);

    jfloat      (JNICALL* CallNonvirtualFloatMethod)(JNIEnv env, jobject obj, jclass cls,
                                                     jmethodID mid, ...);
    jfloat      (JNICALL* CallNonvirtualFloatMethodV)(JNIEnv env, jobject obj, jclass cls,
                                                      jmethodID mid, va_list args);
    jfloat      (JNICALL* CallNonvirtualFloatMethodA)(JNIEnv env, jobject obj, jclass cls,
                                                      jmethodID mid, const jvalue* args);

    jdouble     (JNICALL* CallNonvirtualDoubleMethod)(JNIEnv env, jobject obj, jclass cls,
                                                      jmethodID mid, ...);
    jdouble     (JNICALL* CallNonvirtualDoubleMethodV)(JNIEnv env, jobject obj, jclass cls,
                                                       jmethodID mid, va_list args);
    jdouble     (JNICALL* CallNonvirtualDoubleMethodA)(JNIEnv env, jobject obj, jclass cls,
                                                       jmethodID mid, const jvalue* args);

    void        (JNICALL* CallNonvirtualVoidMethod)(JNIEnv env, jobject obj, jclass cls,
                                                    jmethodID mid, ...);
    void        (JNICALL* CallNonvirtualVoidMethodV)(JNIEnv env, jobject obj, jclass cls,
                                                     jmethodID mid, va_list args);
    void        (JNICALL* CallNonvirtualVoidMethodA)(JNIEnv env, jobject obj, jclass cls,
                                                     jmethodID mid, const jvalue* args);

    jfieldID    (JNICALL* GetFieldID)(JNIEnv env, jclass cls, const char* name,
                                      const char* sig);

    jobject     (JNICALL* GetObjectField)(JNIEnv env, jobject obj, jfieldID fid);
    jboolean    (JNICALL* GetBooleanField)(JNIEnv env, jobject obj, jfieldID fid);
    jbyte       (JNICALL* GetByteField)(JNIEnv env, jobject obj, jfieldID fid);
    jchar       (JNICALL* GetCharField)(JNIEnv env, jobject obj, jfieldID fid);
    jshort      (JNICALL* GetShortField)(JNIEnv env, jobject obj, jfieldID fid);
    jint        (JNICALL* GetIntField)(JNIEnv env, jobject obj, jfieldID fid);
    jlong       (JNICALL* GetLongField)(JNIEnv env, jobject obj, jfieldID fid);
    jfloat      (JNICALL* GetFloatField)(JNIEnv env, jobject obj, jfieldID fid);
    jdouble     (JNICALL* GetDoubleField)(JNIEnv env, jobject obj, jfieldID fid);

    void        (JNICALL* SetObjectField)(JNIEnv env, jobject obj, jfieldID fid,
                                          jobject val);
    void        (JNICALL* SetBooleanField)(JNIEnv env, jobject obj, jfieldID fid,
                                           jboolean val);
    void        (JNICALL* SetByteField)(JNIEnv env, jobject obj, jfieldID fid, jbyte val);
    void        (JNICALL* SetCharField)(JNIEnv env, jobject obj, jfieldID fid, jchar val);
    void        (JNICALL* SetShortField)(JNIEnv env, jobject obj, jfieldID fid, jshort val);
    void        (JNICALL* SetIntField)(JNIEnv env, jobject obj, jfieldID fid, jint val);
    void        (JNICALL* SetLongField)(JNIEnv env, jobject obj, jfieldID fid, jlong val);
    void        (JNICALL* SetFloatField)(JNIEnv env, jobject obj, jfieldID fid, jfloat val);
    void        (JNICALL* SetDoubleField)(JNIEnv env, jobject obj, jfieldID fid,
                                          jdouble val);

    jmethodID   (JNICALL* GetStaticMethodID)(JNIEnv env, jclass cls, const char* name,
                                             const char* sig);

    jobject     (JNICALL* CallStaticObjectMethod)(JNIEnv env, jclass cls, jmethodID mid, ...);
    jobject     (JNICALL* CallStaticObjectMethodV)(JNIEnv env, jclass cls, jmethodID mid,
                                                   va_list args);
    jobject     (JNICALL* CallStaticObjectMethodA)(JNIEnv env, jclass cls, jmethodID mid,
                                                   const jvalue* args);

    jboolean    (JNICALL* CallStaticBooleanMethod)(JNIEnv env, jclass cls, jmethodID mid, ...);
    jboolean    (JNICALL* CallStaticBooleanMethodV)(JNIEnv env, jclass cls, jmethodID mid,
                                                    va_list args);
    jboolean    (JNICALL* CallStaticBooleanMethodA)(JNIEnv env, jclass cls, jmethodID mid,
                                                    const jvalue* args);

    jbyte       (JNICALL* CallStaticByteMethod)(JNIEnv env, jclass cls, jmethodID mid, ...);
    jbyte       (JNICALL* CallStaticByteMethodV)(JNIEnv env, jclass cls, jmethodID mid,
                                                 va_list args);
    jbyte       (JNICALL* CallStaticByteMethodA)(JNIEnv env, jclass cls, jmethodID mid,
                                                 const jvalue* args);

    jchar       (JNICALL* CallStaticCharMethod)(JNIEnv env, jclass cls, jmethodID mid, ...);
    jchar       (JNICALL* CallStaticCharMethodV)(JNIEnv env, jclass cls, jmethodID mid,
                                                 va_list args);
    jchar       (JNICALL* CallStaticCharMethodA)(JNIEnv env, jclass cls, jmethodID mid,
                                                 const jvalue* args);

    jshort      (JNICALL* CallStaticShortMethod)(JNIEnv env, jclass cls, jmethodID mid, ...);
    jshort      (JNICALL* CallStaticShortMethodV)(JNIEnv env, jclass cls, jmethodID mid,
                                                  va_list args);
    jshort      (JNICALL* CallStaticShortMethodA)(JNIEnv env, jclass cls, jmethodID mid,
                                                  const jvalue* args);

    jint        (JNICALL* CallStaticIntMethod)(JNIEnv env, jclass cls, jmethodID mid, ...);
    jint        (JNICALL* CallStaticIntMethodV)(JNIEnv env, jclass cls, jmethodID mid,
                                                va_list args);
    jint        (JNICALL* CallStaticIntMethodA)(JNIEnv env, jclass cls, jmethodID mid,
                                                const jvalue* args);

    jlong       (JNICALL* CallStaticLongMethod)(JNIEnv env, jclass cls, jmethodID mid, ...);
    jlong       (JNICALL* CallStaticLongMethodV)(JNIEnv env, jclass cls, jmethodID mid,
                                                 va_list args);
    jlong       (JNICALL* CallStaticLongMethodA)(JNIEnv env, jclass cls, jmethodID mid,
                                                 const jvalue* args);

    jfloat      (JNICALL* CallStaticFloatMethod)(JNIEnv env, jclass cls, jmethodID mid, ...);
    jfloat      (JNICALL* CallStaticFloatMethodV)(JNIEnv env, jclass cls, jmethodID mid,
                                                  va_list args);
    jfloat      (JNICALL* CallStaticFloatMethodA)(JNIEnv env, jclass cls, jmethodID mid,
                                                  const jvalue* args);

    jdouble     (JNICALL* CallStaticDoubleMethod)(JNIEnv env, jclass cls, jmethodID mid, ...);
    jdouble     (JNICALL* CallStaticDoubleMethodV)(JNIEnv env, jclass cls, jmethodID mid,
                                                   va_list args);
    jdouble     (JNICALL* CallStaticDoubleMethodA)(JNIEnv env, jclass cls, jmethodID mid,
                                                   const jvalue* args);

    void        (JNICALL* CallStaticVoidMethod)(JNIEnv env, jclass cls, jmethodID mid, ...);
    void        (JNICALL* CallStaticVoidMethodV)(JNIEnv env, jclass cls, jmethodID mid,
                                                 va_list args);
    void        (JNICALL* CallStaticVoidMethodA)(JNIEnv env, jclass cls, jmethodID mid,
                                                 const jvalue* args);

    jfieldID    (JNICALL* GetStaticFieldID)(JNIEnv env, jclass cls, const char* name,
                                            const char* sig);

    jobject     (JNICALL* GetStaticObjectField)(JNIEnv env, jclass cls, jfieldID fid);
    jboolean    (JNICALL* GetStaticBooleanField)(JNIEnv env, jclass cls, jfieldID fid);
    jbyte       (JNICALL* GetStaticByteField)(JNIEnv env, jclass cls, jfieldID fid);
    jchar       (JNICALL* GetStaticCharField)(JNIEnv env, jclass cls, jfieldID fid);
    jshort      (JNICALL* GetStaticShortField)(JNIEnv env, jclass cls, jfieldID fid);
    jint        (JNICALL* GetStaticIntField)(JNIEnv env, jclass cls, jfieldID fid);
    jlong       (JNICALL* GetStaticLongField)(JNIEnv env, jclass cls, jfieldID fid);
    jfloat      (JNICALL* GetStaticFloatField)(JNIEnv env, jclass cls, jfieldID fid);
    jdouble     (JNICALL* GetStaticDoubleField)(JNIEnv env, jclass cls, jfieldID fid);

    void        (JNICALL* SetStaticObjectField)(JNIEnv env, jclass cls, jfieldID fid,
                                                jobject val);
    void        (JNICALL* SetStaticBooleanField)(JNIEnv env, jclass cls, jfieldID fid,
                                                 jboolean val);
    void        (JNICALL* SetStaticByteField)(JNIEnv env, jclass cls, jfieldID fid,
                                              jbyte val);
    void        (JNICALL* SetStaticCharField)(JNIEnv env, jclass cls, jfieldID fid,
                                              jchar val);
    void        (JNICALL* SetStaticShortField)(JNIEnv env, jclass cls, jfieldID fid,
                                               jshort val);
    void        (JNICALL* SetStaticIntField)(JNIEnv env, jclass cls, jfieldID fid,
                                             jint val);
    void        (JNICALL* SetStaticLongField)(JNIEnv env, jclass cls, jfieldID fid,
                                              jlong val);
    void        (JNICALL* SetStaticFloatField)(JNIEnv env, jclass cls, jfieldID fid,
                                               jfloat val);
    void        (JNICALL* SetStaticDoubleField)(JNIEnv env, jclass cls, jfieldID fid,
                                                jdouble val);

    jstring     (JNICALL* NewString)(JNIEnv env, const jchar* unicode, jsize len);
    jsize       (JNICALL* GetStringLength)(JNIEnv env, jstring str);
    const jchar*(JNICALL* GetStringChars)(JNIEnv env, jstring str, jboolean* isCopy);
    void        (JNICALL* ReleaseStringChars)(JNIEnv env, jstring str, const jchar* chars);
    jstring     (JNICALL* NewStringUTF)(JNIEnv env, const char* utf);
    jsize       (JNICALL* GetStringUTFLength)(JNIEnv env, jstring str);
    const char* (JNICALL* GetStringUTFChars)(JNIEnv env, jstring str, jboolean* isCopy);
    void        (JNICALL* ReleaseStringUTFChars)(JNIEnv env, jstring str, const char* chars);

    jsize       (JNICALL* GetArrayLength)(JNIEnv env, jarray array);

    jobjectArray (JNICALL* NewObjectArray)(JNIEnv env, jsize len, jclass cls,
                                           jobject init);
    jobject     (JNICALL* GetObjectArrayElement)(JNIEnv env, jobjectArray array, jsize index);
    void        (JNICALL* SetObjectArrayElement)(JNIEnv env, jobjectArray array,
                                                 jsize index, jobject val);

    jbooleanArray (JNICALL* NewBooleanArray)(JNIEnv env, jsize len);
    jbyteArray    (JNICALL* NewByteArray)(JNIEnv env, jsize len);
    jcharArray    (JNICALL* NewCharArray)(JNIEnv env, jsize len);
    jshortArray   (JNICALL* NewShortArray)(JNIEnv env, jsize len);
    jintArray     (JNICALL* NewIntArray)(JNIEnv env, jsize len);
    jlongArray    (JNICALL* NewLongArray)(JNIEnv env, jsize len);
    jfloatArray   (JNICALL* NewFloatArray)(JNIEnv env, jsize len);
    jdoubleArray  (JNICALL* NewDoubleArray)(JNIEnv env, jsize len);

    jboolean*   (JNICALL* GetBooleanArrayElements)(JNIEnv env, jbooleanArray array,
                                                   jboolean* isCopy);
    jbyte*      (JNICALL* GetByteArrayElements)(JNIEnv env, jbyteArray array,
                                                jboolean* isCopy);
    jchar*      (JNICALL* GetCharArrayElements)(JNIEnv env, jcharArray array,
                                                jboolean* isCopy);
    jshort*     (JNICALL* GetShortArrayElements)(JNIEnv env, jshortArray array,
                                                 jboolean* isCopy);
    jint*       (JNICALL* GetIntArrayElements)(JNIEnv env, jintArray array,
                                               jboolean* isCopy);
    jlong*      (JNICALL* GetLongArrayElements)(JNIEnv env, jlongArray array,
                                                jboolean* isCopy);
    jfloat*     (JNICALL* GetFloatArrayElements)(JNIEnv env, jfloatArray array,
                                                 jboolean* isCopy);
    jdouble*    (JNICALL* GetDoubleArrayElements)(JNIEnv env, jdoubleArray array,
                                                  jboolean* isCopy);

    void        (JNICALL* ReleaseBooleanArrayElements)(JNIEnv env, jbooleanArray array,
                                                       jboolean* elems, jint mode);
    void        (JNICALL* ReleaseByteArrayElements)(JNIEnv env, jbyteArray array,
                                                    jbyte* elems, jint mode);
    void        (JNICALL* ReleaseCharArrayElements)(JNIEnv env, jcharArray array,
                                                    jchar* elems, jint mode);
    void        (JNICALL* ReleaseShortArrayElements)(JNIEnv env, jshortArray array,
                                                     jshort* elems, jint mode);
    void        (JNICALL* ReleaseIntArrayElements)(JNIEnv env, jintArray array,
                                                   jint* elems, jint mode);
    void        (JNICALL* ReleaseLongArrayElements)(JNIEnv env, jlongArray array,
                                                    jlong* elems, jint mode);
    void        (JNICALL* ReleaseFloatArrayElements)(JNIEnv env, jfloatArray array,
                                                     jfloat* elems, jint mode);
    void        (JNICALL* ReleaseDoubleArrayElements)(JNIEnv env, jdoubleArray array,
                                                      jdouble* elems, jint mode);

    void        (JNICALL* GetBooleanArrayRegion)(JNIEnv env, jbooleanArray array,
                                                 jsize start, jsize len, jboolean* buf);
    void        (JNICALL* GetByteArrayRegion)(JNIEnv env, jbyteArray array,
                                              jsize start, jsize len, jbyte* buf);
    void        (JNICALL* GetCharArrayRegion)(JNIEnv env, jcharArray array,
                                              jsize start, jsize len, jchar* buf);
    void        (JNICALL* GetShortArrayRegion)(JNIEnv env, jshortArray array,
                                               jsize start, jsize len, jshort* buf);
    void        (JNICALL* GetIntArrayRegion)(JNIEnv env, jintArray array,
                                             jsize start, jsize len, jint* buf);
    void        (JNICALL* GetLongArrayRegion)(JNIEnv env, jlongArray array,
                                              jsize start, jsize len, jlong* buf);
    void        (JNICALL* GetFloatArrayRegion)(JNIEnv env, jfloatArray array,
                                               jsize start, jsize len, jfloat* buf);
    void        (JNICALL* GetDoubleArrayRegion)(JNIEnv env, jdoubleArray array,
                                                jsize start, jsize len, jdouble* buf);

    void        (JNICALL* SetBooleanArrayRegion)(JNIEnv env, jbooleanArray array,
                                                 jsize start, jsize len, const jboolean* buf);
    void        (JNICALL* SetByteArrayRegion)(JNIEnv env, jbyteArray array,
                                              jsize start, jsize len, const jbyte* buf);
    void        (JNICALL* SetCharArrayRegion)(JNIEnv env, jcharArray array,
                                              jsize start, jsize len, const jchar* buf);
    void        (JNICALL* SetShortArrayRegion)(JNIEnv env, jshortArray array,
                                               jsize start, jsize len, const jshort* buf);
    void        (JNICALL* SetIntArrayRegion)(JNIEnv env, jintArray array,
                                             jsize start, jsize len, const jint* buf);
    void        (JNICALL* SetLongArrayRegion)(JNIEnv env, jlongArray array,
                                              jsize start, jsize len, const jlong* buf);
    void        (JNICALL* SetFloatArrayRegion)(JNIEnv env, jfloatArray array,
                                               jsize start, jsize len, const jfloat* buf);
    void        (JNICALL* SetDoubleArrayRegion)(JNIEnv env, jdoubleArray array,
                                                jsize start, jsize len, const jdouble* buf);

    jint        (JNICALL* RegisterNatives)(JNIEnv env, jclass cls,
                                           const JNINativeMethod* methods, jint n);
    jint        (JNICALL* UnregisterNatives)(JNIEnv env, jclass cls);

    jint        (JNICALL* MonitorEnter)(JNIEnv env, jobject obj);
    jint        (JNICALL* MonitorExit)(JNIEnv env, jobject obj);

    jint        (JNICALL* GetJavaVM)(JNIEnv env, JavaVM* vm);

    void        (JNICALL* GetStringRegion)(JNIEnv env, jstring str, jsize start,
                                           jsize len, jchar* buf);
    void        (JNICALL* GetStringUTFRegion)(JNIEnv env, jstring str, jsize start,
                                              jsize len, char* buf);

    void*       (JNICALL* GetPrimitiveArrayCritical)(JNIEnv env, jarray array,
                                                     jboolean* isCopy);
    void        (JNICALL* ReleasePrimitiveArrayCritical)(JNIEnv env, jarray array,
                                                         void* carray, jint mode);

    const jchar*(JNICALL* GetStringCritical)(JNIEnv env, jstring str, jboolean* isCopy);
    void        (JNICALL* ReleaseStringCritical)(JNIEnv env, jstring str,
                                                 const jchar* cstring);

    jweak       (JNICALL* NewWeakGlobalRef)(JNIEnv env, jobject obj);
    void        (JNICALL* DeleteWeakGlobalRef)(JNIEnv env, jweak ref);

    jboolean    (JNICALL* ExceptionCheck)(JNIEnv env);

    jobject     (JNICALL* NewDirectByteBuffer)(JNIEnv env, void* address, jlong capacity);
    void*       (JNICALL* GetDirectBufferAddress)(JNIEnv env, jobject buf);
    jlong       (JNICALL* GetDirectBufferCapacity)(JNIEnv env, jobject buf);

    jobjectRefType (JNICALL* GetObjectRefType)(JNIEnv env, jobject obj);

    /* Java 9+.  Present for ABI completeness; never called by Unity 6. */
    jobject     (JNICALL* GetModule)(JNIEnv env, jclass cls);
};

/* JNIInvokeInterface_ (JavaVM), in jni.h order. */
struct JNIInvokeInterface_ {
    void* reserved0;
    void* reserved1;
    void* reserved2;

    jint (JNICALL* DestroyJavaVM)(JavaVM vm);
    jint (JNICALL* AttachCurrentThread)(JavaVM vm, void** penv, void* args);
    jint (JNICALL* DetachCurrentThread)(JavaVM vm);
    jint (JNICALL* GetEnv)(JavaVM vm, void** penv, jint version);
    jint (JNICALL* AttachCurrentThreadAsDaemon)(JavaVM vm, void** penv, void* args);
};

/* ------------------------------------------------------------------------- */
/* Host policy / configuration                                                */
/* ------------------------------------------------------------------------- */

typedef enum {
    FAKE_JNI_LOG_DEBUG = 0,
    FAKE_JNI_LOG_INFO,
    FAKE_JNI_LOG_WARN,
    FAKE_JNI_LOG_ERROR,
    FAKE_JNI_LOG_FATAL
} FakeJniLogLevel;

typedef void (*FakeJniLogFn)(FakeJniLogLevel level, const char* message);

/*
 * Paths the engine asks Java for.  All may be NULL; a NULL answer is logged
 * loudly and the engine will take its own error path.
 *
 * il2cpp_path is the one that matters for boot: libunity's ModuleManager calls
 * ClassLoader.findLibrary("il2cpp") and dlopen()s the returned path (see
 * docs/UNITY_BOOT_AND_VULKAN.md §4).  Point it at the absolute path of the
 * staged libil2cpp.so.
 */
typedef struct FakeJniConfig {
    const char* il2cpp_path;        /* findLibrary("il2cpp")            */
    const char* unity_path;         /* findLibrary("unity")             */
    const char* main_path;          /* findLibrary("main")              */
    const char* data_apk_path;      /* getPackageCodePath()             */
    const char* native_library_dir; /* ApplicationInfo.nativeLibraryDir */
    const char* source_dir;         /* ApplicationInfo.sourceDir        */
    const char* files_dir;          /* Context.getFilesDir()            */
    const char* cache_dir;          /* Context.getCacheDir()            */
    const char* external_files_dir; /* Context.getExternalFilesDir()    */
    const char* obb_dir;            /* Context.getObbDir()              */
    const char* package_name;       /* Context.getPackageName()         */
    FakeJniLogFn logger;            /* optional; NULL -> stderr         */
} FakeJniConfig;

/* Opaque handle for one fake runtime instance. */
typedef struct FakeJniContext FakeJniContext;

/*
 * Create the fake Java runtime.  Returns NULL on allocation failure.
 * The returned vm/env are valid until fake_jni_destroy().
 */
FakeJniContext* fake_jni_create(const FakeJniConfig* cfg, JavaVM* out_vm, JNIEnv* out_env);
void            fake_jni_destroy(FakeJniContext* ctx);

/* Convenience accessors for the singleton runtime. */
JavaVM fake_jni_vm(void);
JNIEnv fake_jni_env(void);

/* Runtime policy update (e.g. once the staged paths are resolved). */
void fake_jni_set_config(const FakeJniConfig* cfg);
void fake_jni_set_logger(FakeJniLogFn fn);
/* Log filtering: messages below `level` are dropped before formatting.
 * Default is FAKE_JNI_LOG_WARN (no per-frame DEBUG/INFO spam). */
void fake_jni_set_log_level(FakeJniLogLevel level);
FakeJniLogLevel fake_jni_get_log_level(void);

/*
 * Surface bridge for libandroid_shim.so.
 *
 * Unity obtains its ANativeWindow* with ANativeWindow_fromSurface(env, surface)
 * and then passes that pointer to vkCreateAndroidSurfaceKHR as the
 * VkAndroidSurfaceCreateInfoKHR::window.  On HarmonyOS the host owns an
 * OHNativeWindow* (from the XComponent / OH_NativeWindow_CreateNativeWindow*
 * APIs) and hands it to the engine as the "surface" token.
 *
 * The fake JNI runtime records the latest surface token and its OHNativeWindow
 * here.  native/shim/android_shim.c should return the OHNativeWindow* from
 * its ANativeWindow_fromSurface (it currently returns NULL — see
 * docs/UNITY_BOOT_AND_VULKAN.md §7).  Declare this symbol weakly there so the
 * shim still links without the host:
 *
 *     extern void* silksong_anative_window_from_surface(void*, void*)
 *         __attribute__((weak));
 */
void  fake_jni_set_surface(jobject surface_token, void* ohnativewindow);
void* fake_jni_get_surface_window(jobject surface_token);
void* silksong_anative_window_from_surface(void* env, void* surface_token);

/*
 * Native-method registry captured from RegisterNatives.
 *
 * libunity.so registers its JNI entry points (initJni, nativeRecreateGfxState,
 * …) through JNIEnv::RegisterNatives rather than exporting them, so a host
 * that wants to drive the engine has no dlsym handle for them.  The fake
 * runtime records every (class, name, signature, fnPtr) triple; the host
 * looks the functions up by the name/signature it logged.
 *
 * class_name may be NULL to match any owner.  Returns the fnPtr or NULL.
 */
void* fake_jni_lookup_native(const char* class_name, const char* name,
                             const char* signature);

/*
 * Registration counters, for the M1-B log line: out_classes is the number of
 * RegisterNatives calls (one per Java class), out_methods the total method
 * count across them.  Either pointer may be NULL.
 */
void fake_jni_stats(int* out_classes, int* out_methods);

/* Logging helper used by the rest of native/host. */
void fake_jni_log(FakeJniLogLevel level, const char* fmt, ...)
    __attribute__((format(printf, 2, 3)));

#ifdef __cplusplus
}
#endif

#endif /* SILKSONG_FAKE_JNI_H */
