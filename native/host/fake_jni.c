/*
 * fake_jni.c — a Java-free JNI environment for libunity.so
 *
 * See fake_jni.h for the contract and docs/UNITY_BOOT_AND_VULKAN.md for how
 * this fits into the M1 boot probe.  Everything here is deliberately
 * dependency-free: libc + varargs only, so it links on aarch64-linux-ohos.
 *
 * Design
 * ------
 *   - Handles are small heap objects (FakeRef).  Classes, strings and
 *     method/field IDs are interned so identity comparisons behave.
 *   - The whole JNINativeInterface_ is populated: every slot points at either
 *     a real implementation or a logging stub.  A missing Java callback
 *     therefore produces a line in the log instead of a jump through NULL.
 *   - Call*Method resolves against a policy table keyed by method name.  The
 *     engine only needs a handful of answers to boot; everything else is
 *     logged and returns NULL/0.
 *
 * Nothing here is thread-safe by design: Unity boots the JVM from one thread
 * (AttachCurrentThread may be called from several, but the fake runtime is
 * immutable after create).  Add a mutex before using it in anger.
 */

#define _GNU_SOURCE 1

#include "fake_jni.h"
#include "input_bridge.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/types.h>
#include <unistd.h>

/* ------------------------------------------------------------------------- */
/* Small helpers                                                              */
/* ------------------------------------------------------------------------- */

static FakeJniLogFn g_logger = NULL;
static FakeJniLogLevel g_log_level = FAKE_JNI_LOG_WARN;

void fake_jni_set_logger(FakeJniLogFn fn) { g_logger = fn; }
void fake_jni_set_log_level(FakeJniLogLevel level)
{
    if (level < FAKE_JNI_LOG_DEBUG) level = FAKE_JNI_LOG_DEBUG;
    if (level > FAKE_JNI_LOG_FATAL) level = FAKE_JNI_LOG_FATAL;
    g_log_level = level;
}
FakeJniLogLevel fake_jni_get_log_level(void) { return g_log_level; }

static int log_level_enabled(FakeJniLogLevel level)
{
    return level >= g_log_level;
}

void fake_jni_log(FakeJniLogLevel level, const char* fmt, ...)
{
    if (!log_level_enabled(level)) return;
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (g_logger) {
        g_logger(level, buf);
        return;
    }
    fprintf(stderr, "[fake_jni] %s\n", buf);
}

static char* dupstr(const char* s)
{
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char* p = (char*)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/* ------------------------------------------------------------------------- */
/* Fake object model                                                          */
/* ------------------------------------------------------------------------- */

typedef enum {
    REF_CLASS = 1,
    REF_STRING,
    REF_OBJECT,
    REF_CLASSLOADER,
    REF_METHOD,
    REF_FIELD,
    REF_ARRAY,
    REF_PREFS,
    REF_PREFS_EDITOR,
    REF_PREFS_MAP,
    REF_PREFS_SET,
    REF_PREFS_ITER,
    REF_PREFS_ENTRY
} RefKind;

typedef struct FakeRef {
    struct FakeRef* next;
    RefKind kind;
    char* owner;    /* declaring class for methods/fields */
    char* name;     /* class/object name, method/field name */
    char* sig;      /* method/field signature */
    char* text;     /* string value, or absolute path for File-like objects */
    void* aux;      /* array storage / direct-buffer address */
    jlong value;    /* array length / direct-buffer capacity */
} FakeRef;

/* One native method captured from RegisterNatives.  Kept separate from the
 * interning lists because a method's fnPtr is the engine entry point the host
 * wants, and duplicates are possible across classes. */
typedef struct FakeNative {
    struct FakeNative* next;
    char* owner;
    char* name;
    char* sig;
    void* fn;
} FakeNative;

typedef struct FakePrefs FakePrefs;
typedef struct FakePrefsEditor FakePrefsEditor;

struct FakeJniContext {
    FakeJniConfig cfg;
    FakeJavaVM vm;
    FakeJNIEnv env;
    FakeRef* refs;
    FakeRef* classes;
    FakeRef* strings;
    FakeRef* methods;
    FakeRef* fields;
    FakeRef* class_loader;
    FakeRef* application_info;
    FakeRef* assets;
    FakeRef* package_manager;
    FakeRef* context;
    FakeRef* last_surface;
    void* last_surface_window;
    int attach_logged;
    FakeNative* natives;
    int registered_classes;
    int registered_methods;
    FakePrefs* prefs;
    FakePrefsEditor* editors;
};

static FakeJniContext* g_ctx = NULL;

static FakeRef* ref_new(RefKind kind)
{
    FakeRef* r = (FakeRef*)calloc(1, sizeof(FakeRef));
    if (!r) return NULL;
    r->kind = kind;
    /* `next` belongs to the per-kind intern list; cleanup is intentionally
     * skipped for the probe's lifetime, so there is no global ref list. */
    (void)g_ctx;
    return r;
}

static FakeRef* intern(FakeRef** list, RefKind kind, const char* a, const char* b,
                       const char* c)
{
    for (FakeRef* r = *list; r; r = r->next) {
        if (r->kind != kind) continue;
        if (a && (!r->name || strcmp(a, r->name))) continue;
        if (b && (!r->sig || strcmp(b, r->sig))) continue;
        if (c && (!r->text || strcmp(c, r->text))) continue;
        return r;
    }
    FakeRef* r = ref_new(kind);
    if (!r) return NULL;
    r->name = dupstr(a);
    r->sig = dupstr(b);
    r->text = dupstr(c);
    r->next = *list;
    *list = r;
    return r;
}

static FakeRef* class_ref(const char* name)
{
    if (!name) return NULL;
    return intern(&g_ctx->classes, REF_CLASS, name, NULL, NULL);
}

static FakeRef* string_ref(const char* text)
{
    if (!text) return NULL;
    return intern(&g_ctx->strings, REF_STRING, NULL, NULL, text);
}

static FakeRef* method_ref(const char* owner, const char* name, const char* sig)
{
    for (FakeRef* r = g_ctx->methods; r; r = r->next) {
        if (r->kind == REF_METHOD && !strcmp(r->name ? r->name : "", name ? name : "") &&
            !strcmp(r->sig ? r->sig : "", sig ? sig : "") &&
            !strcmp(r->owner ? r->owner : "", owner ? owner : ""))
            return r;
    }
    FakeRef* r = ref_new(REF_METHOD);
    if (!r) return NULL;
    r->owner = dupstr(owner);
    r->name = dupstr(name);
    r->sig = dupstr(sig);
    r->next = g_ctx->methods;
    g_ctx->methods = r;
    return r;
}

static FakeRef* field_ref(const char* owner, const char* name, const char* sig)
{
    for (FakeRef* r = g_ctx->fields; r; r = r->next) {
        if (r->kind == REF_FIELD && !strcmp(r->name ? r->name : "", name ? name : "") &&
            !strcmp(r->owner ? r->owner : "", owner ? owner : ""))
            return r;
    }
    FakeRef* r = ref_new(REF_FIELD);
    if (!r) return NULL;
    r->owner = dupstr(owner);
    r->name = dupstr(name);
    r->sig = dupstr(sig);
    r->next = g_ctx->fields;
    g_ctx->fields = r;
    return r;
}

static FakeRef* object_ref(const char* class_name, const char* path)
{
    FakeRef* r = ref_new(REF_OBJECT);
    if (!r) return NULL;
    r->name = dupstr(class_name);
    r->text = dupstr(path);
    return r;
}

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

/* The class an object reports through Object.getClass() / GetObjectClass.
 * Never NULL: IL2CPP uses the returned jclass immediately, so even a null
 * or unnamed object gets the Object class rather than a handle it will
 * dereference.  A class object's own class is java.lang.Class, matching
 * what ART would answer. */
static FakeRef* class_of_object(jobject obj)
{
    if (input_bridge_is_object(obj))
        return class_ref(input_bridge_class_name(obj));
    const FakeRef* r = (const FakeRef*)obj;
    if (!r) return class_ref("java/lang/Object");
    switch (r->kind) {
    case REF_STRING:      return class_ref("java/lang/String");
    case REF_CLASSLOADER: return class_ref("java/lang/ClassLoader");
    case REF_CLASS:       return class_ref("java/lang/Class");
    default:              return class_ref(r->name ? r->name : "java/lang/Object");
    }
}

/* ------------------------------------------------------------------------- */
/* Input bridge glue (docs/M3_INPUT_DESIGN.md §5)                             */
/* ------------------------------------------------------------------------- */

static jarray array_new(jsize len, size_t elem);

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

/* ------------------------------------------------------------------------- */
/* SharedPreferences: disk-persisted Android SharedPreferences                */
/* ------------------------------------------------------------------------- */
/*
 * Unity 6000.0.61f1 stores PlayerPrefs in SharedPreferences:
 *   getSharedPreferences("<package>.v2.playerprefs", MODE_PRIVATE)
 *     -> getInt/contains/getString/edit(getAll on the legacy "<package>" file)
 *     -> Editor.putInt/putFloat/putString/putBoolean/remove/clear/commit/apply
 *   getAll() -> java.util.Map.entrySet() -> Set.iterator() -> Iterator.hasNext()
 *            -> Iterator.next() -> Map$Entry.getKey()/getValue()
 *
 * Values are persisted atomically to
 *   <files_dir>/shared_prefs_<sanitized name>.dat
 * (temp file + fsync + rename on commit()/apply(), loaded on first
 * getSharedPreferences() for that name).
 */

typedef enum {
    PREF_TYPE_INT = 1,
    PREF_TYPE_FLOAT = 2,
    PREF_TYPE_STRING = 3,
    PREF_TYPE_BOOL = 4,
    PREF_TYPE_LONG = 5
} PrefType;

typedef struct PrefEntry {
    char* key;
    PrefType type;
    jint i;
    jlong l;
    jfloat f;
    char* s;
} PrefEntry;

struct FakePrefs {
    struct FakePrefs* next;
    char* name;
    PrefEntry* entries;
    size_t count;
    size_t cap;
};

struct FakePrefsEditor {
    struct FakePrefsEditor* next;
    FakePrefs* prefs;
    PrefEntry* entries;
    size_t count;
    size_t cap;
};

typedef struct PrefsIter {
    PrefEntry* entries;
    size_t count;
    size_t index;
} PrefsIter;

static pthread_mutex_t g_prefs_lock = PTHREAD_MUTEX_INITIALIZER;

static void pref_entry_free(PrefEntry* e)
{
    if (!e) return;
    free(e->key);
    free(e->s);
    e->key = NULL;
    e->s = NULL;
}

static int pref_entry_copy(PrefEntry* dst, const PrefEntry* src)
{
    memset(dst, 0, sizeof(*dst));
    dst->key = dupstr(src->key);
    if (!dst->key) return 0;
    dst->type = src->type;
    dst->i = src->i;
    dst->l = src->l;
    dst->f = src->f;
    if (src->s) {
        dst->s = dupstr(src->s);
        if (!dst->s) {
            free(dst->key);
            dst->key = NULL;
            return 0;
        }
    }
    return 1;
}

static void pref_entries_free(PrefEntry* arr, size_t count)
{
    if (!arr) return;
    for (size_t i = 0; i < count; ++i) pref_entry_free(&arr[i]);
    free(arr);
}

static int pref_entries_reserve(PrefEntry** arr, size_t* cap, size_t need)
{
    if (need <= *cap) return 1;
    size_t nc = *cap ? *cap * 2 : 8;
    while (nc < need) nc *= 2;
    PrefEntry* n = (PrefEntry*)realloc(*arr, nc * sizeof(PrefEntry));
    if (!n) return 0;
    memset(n + *cap, 0, (nc - *cap) * sizeof(PrefEntry));
    *arr = n;
    *cap = nc;
    return 1;
}

static int pref_entries_find(const PrefEntry* arr, size_t count, const char* key)
{
    if (!key) return -1;
    for (size_t i = 0; i < count; ++i) {
        if (arr[i].key && strcmp(arr[i].key, key) == 0) return (int)i;
    }
    return -1;
}

static int pref_entries_set(PrefEntry** arr, size_t* count, size_t* cap,
                            const char* key, PrefType type,
                            jint ival, jfloat fval, jlong lval, const char* sval)
{
    if (!key || !*key) return 0;
    int idx = pref_entries_find(*arr, *count, key);
    if (idx < 0) {
        if (!pref_entries_reserve(arr, cap, *count + 1)) return 0;
        idx = (int)(*count);
        (*count)++;
    }
    PrefEntry* e = &(*arr)[idx];
    free(e->s);
    e->s = NULL;
    if (!e->key) {
        e->key = dupstr(key);
        if (!e->key) return 0;
    }
    e->type = type;
    e->i = ival;
    e->f = fval;
    e->l = lval;
    if (type == PREF_TYPE_STRING) {
        e->s = dupstr(sval ? sval : "");
        if (!e->s) return 0;
    }
    return 1;
}

static void pref_entries_remove(PrefEntry* arr, size_t* count, const char* key)
{
    int idx = pref_entries_find(arr, *count, key);
    if (idx < 0) return;
    pref_entry_free(&arr[idx]);
    if ((size_t)idx + 1 < *count) {
        memmove(&arr[idx], &arr[idx + 1],
                (*count - (size_t)idx - 1) * sizeof(PrefEntry));
    }
    (*count)--;
    memset(&arr[*count], 0, sizeof(PrefEntry));
}

static void pref_entries_clear(PrefEntry** arr, size_t* count, size_t* cap)
{
    pref_entries_free(*arr, *count);
    *arr = NULL;
    *count = 0;
    *cap = 0;
}

static int pref_entries_clone(const PrefEntry* src, size_t count,
                              PrefEntry** out, size_t* out_count, size_t* out_cap)
{
    *out = NULL;
    *out_count = 0;
    *out_cap = 0;
    if (count == 0) return 1;
    PrefEntry* arr = (PrefEntry*)calloc(count, sizeof(PrefEntry));
    if (!arr) return 0;
    for (size_t i = 0; i < count; ++i) {
        if (!pref_entry_copy(&arr[i], &src[i])) {
            pref_entries_free(arr, i);
            return 0;
        }
    }
    *out = arr;
    *out_count = count;
    *out_cap = count;
    return 1;
}

static void put_u32(unsigned char* p, uint32_t v)
{
    p[0] = (unsigned char)(v & 0xffu);
    p[1] = (unsigned char)((v >> 8) & 0xffu);
    p[2] = (unsigned char)((v >> 16) & 0xffu);
    p[3] = (unsigned char)((v >> 24) & 0xffu);
}

static uint32_t get_u32(const unsigned char* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void prefs_file_path(const char* name, char* out, size_t out_sz)
{
    const char* files = (g_ctx && g_ctx->cfg.files_dir) ? g_ctx->cfg.files_dir : ".";
    char safe[160];
    size_t j = 0;
    if (!name || !*name) name = "default";
    for (size_t i = 0; name[i] && j + 1 < sizeof(safe); ++i) {
        unsigned char c = (unsigned char)name[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')
            safe[j++] = (char)c;
        else
            safe[j++] = '_';
    }
    safe[j] = '\0';
    snprintf(out, out_sz, "%s/shared_prefs_%s.dat", files, safe);
}

static int prefs_save(FakePrefs* p)
{
    char path[1200];
    char tmp[1300];
    prefs_file_path(p->name, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    FILE* f = fopen(tmp, "wb");
    if (!f) {
        fake_jni_log(FAKE_JNI_LOG_WARN,
                     "SharedPreferences(\"%s\"): open %s failed: %s",
                     p->name, tmp, strerror(errno));
        return 0;
    }
    unsigned char hdr[8];
    memcpy(hdr, "SSPF", 4);
    put_u32(hdr + 4, (uint32_t)p->count);
    int ok = fwrite(hdr, 1, 8, f) == 8;

    for (size_t i = 0; ok && i < p->count; ++i) {
        const PrefEntry* e = &p->entries[i];
        unsigned char vb[8];
        memset(vb, 0, sizeof(vb));
        uint32_t vlen = 0;
        const char* strv = NULL;
        switch (e->type) {
        case PREF_TYPE_INT:
            vlen = 4;
            put_u32(vb, (uint32_t)e->i);
            break;
        case PREF_TYPE_FLOAT: {
            uint32_t bits = 0;
            memcpy(&bits, &e->f, sizeof(bits));
            vlen = 4;
            put_u32(vb, bits);
            break;
        }
        case PREF_TYPE_STRING:
            strv = e->s ? e->s : "";
            vlen = (uint32_t)strlen(strv);
            break;
        case PREF_TYPE_BOOL:
            vlen = 4;
            put_u32(vb, e->i ? 1u : 0u);
            break;
        case PREF_TYPE_LONG: {
            uint64_t v = (uint64_t)e->l;
            vlen = 8;
            for (int k = 0; k < 8; ++k)
                vb[k] = (unsigned char)((v >> (8 * k)) & 0xffu);
            break;
        }
        default:
            ok = 0;
            break;
        }
        if (!ok) break;
        uint32_t klen = (uint32_t)strlen(e->key);
        unsigned char eh[9];
        eh[0] = (unsigned char)e->type;
        put_u32(eh + 1, klen);
        put_u32(eh + 5, vlen);
        ok = fwrite(eh, 1, 9, f) == 9 &&
             fwrite(e->key, 1, klen, f) == klen;
        if (ok && vlen > 0) {
            const unsigned char* vp =
                (e->type == PREF_TYPE_STRING)
                    ? (const unsigned char*)strv
                    : vb;
            ok = fwrite(vp, 1, vlen, f) == vlen;
        }
    }

    if (ok && fflush(f) != 0) ok = 0;
    if (ok) {
        int fd = fileno(f);
        if (fd >= 0) (void)fsync(fd);
    }
    if (fclose(f) != 0) ok = 0;
    if (!ok) {
        (void)remove(tmp);
        fake_jni_log(FAKE_JNI_LOG_WARN,
                     "SharedPreferences(\"%s\"): write %s failed: %s",
                     p->name, tmp, strerror(errno));
        return 0;
    }
    if (rename(tmp, path) != 0) {
        fake_jni_log(FAKE_JNI_LOG_WARN,
                     "SharedPreferences(\"%s\"): rename %s -> %s failed: %s",
                     p->name, tmp, path, strerror(errno));
        (void)remove(tmp);
        return 0;
    }
    fake_jni_log(FAKE_JNI_LOG_INFO,
                 "SharedPreferences(\"%s\"): saved %zu entr%s to %s",
                 p->name, p->count, p->count == 1 ? "y" : "ies", path);
    return 1;
}

static void prefs_load(FakePrefs* p)
{
    char path[1200];
    prefs_file_path(p->name, path, sizeof(path));
    FILE* f = fopen(path, "rb");
    if (!f) {
        fake_jni_log(FAKE_JNI_LOG_INFO,
                     "SharedPreferences(\"%s\"): no file %s (empty)",
                     p->name, path);
        return;
    }
    unsigned char hdr[8];
    if (fread(hdr, 1, 8, f) != 8 || memcmp(hdr, "SSPF", 4) != 0) {
        fake_jni_log(FAKE_JNI_LOG_WARN,
                     "SharedPreferences(\"%s\"): %s has bad header, ignoring",
                     p->name, path);
        fclose(f);
        return;
    }
    uint32_t count = get_u32(hdr + 4);
    if (count > 100000u) {
        fake_jni_log(FAKE_JNI_LOG_WARN,
                     "SharedPreferences(\"%s\"): %s entry count %u too large",
                     p->name, path, count);
        fclose(f);
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        unsigned char eh[9];
        if (fread(eh, 1, 9, f) != 9) {
            fake_jni_log(FAKE_JNI_LOG_WARN,
                         "SharedPreferences(\"%s\"): truncated entry header", p->name);
            break;
        }
        PrefType type = (PrefType)eh[0];
        uint32_t klen = get_u32(eh + 1);
        uint32_t vlen = get_u32(eh + 5);
        if (klen == 0 || klen > (1u << 20) || vlen > (1u << 24)) {
            fake_jni_log(FAKE_JNI_LOG_WARN,
                         "SharedPreferences(\"%s\"): invalid entry sizes", p->name);
            break;
        }
        char* key = (char*)malloc(klen + 1);
        if (!key) break;
        if (fread(key, 1, klen, f) != klen) {
            free(key);
            break;
        }
        key[klen] = '\0';
        int ok = 0;
        if (type == PREF_TYPE_STRING) {
            char* s = (char*)malloc(vlen + 1);
            if (s) {
                if (vlen > 0 && fread(s, 1, vlen, f) != vlen) {
                    free(s);
                    free(key);
                    break;
                }
                s[vlen] = '\0';
                ok = pref_entries_set(&p->entries, &p->count, &p->cap,
                                      key, type, 0, 0.0f, 0, s);
                free(s);
            }
        } else if (type == PREF_TYPE_INT || type == PREF_TYPE_FLOAT ||
                   type == PREF_TYPE_BOOL || type == PREF_TYPE_LONG) {
            unsigned char vb[8];
            memset(vb, 0, sizeof(vb));
            uint32_t want = (type == PREF_TYPE_LONG) ? 8u : 4u;
            if (vlen != want) {
                fake_jni_log(FAKE_JNI_LOG_WARN,
                             "SharedPreferences(\"%s\"): bad value length", p->name);
                free(key);
                break;
            }
            if (fread(vb, 1, vlen, f) != vlen) {
                free(key);
                break;
            }
            if (type == PREF_TYPE_INT) {
                ok = pref_entries_set(&p->entries, &p->count, &p->cap,
                                      key, type, (jint)get_u32(vb), 0.0f, 0, NULL);
            } else if (type == PREF_TYPE_FLOAT) {
                uint32_t bits = get_u32(vb);
                float fv = 0.0f;
                memcpy(&fv, &bits, sizeof(fv));
                ok = pref_entries_set(&p->entries, &p->count, &p->cap,
                                      key, type, 0, fv, 0, NULL);
            } else if (type == PREF_TYPE_BOOL) {
                ok = pref_entries_set(&p->entries, &p->count, &p->cap,
                                      key, type, get_u32(vb) ? 1 : 0, 0.0f, 0, NULL);
            } else {
                uint64_t v = 0;
                for (int k = 0; k < 8; ++k)
                    v |= (uint64_t)vb[k] << (8 * k);
                ok = pref_entries_set(&p->entries, &p->count, &p->cap,
                                      key, type, 0, 0.0f, (jlong)v, NULL);
            }
        }
        free(key);
        if (!ok) {
            fake_jni_log(FAKE_JNI_LOG_WARN,
                         "SharedPreferences(\"%s\"): failed to load entry", p->name);
            break;
        }
    }
    fclose(f);
    fake_jni_log(FAKE_JNI_LOG_INFO,
                 "SharedPreferences(\"%s\"): loaded %zu entr%s from %s",
                 p->name, p->count, p->count == 1 ? "y" : "ies", path);
}

static FakePrefs* prefs_get(const char* name)
{
    if (!name || !*name) name = "default";
    for (FakePrefs* p = g_ctx->prefs; p; p = p->next) {
        if (p->name && strcmp(p->name, name) == 0) return p;
    }
    FakePrefs* p = (FakePrefs*)calloc(1, sizeof(FakePrefs));
    if (!p) return NULL;
    p->name = dupstr(name);
    if (!p->name) {
        free(p);
        return NULL;
    }
    p->next = g_ctx->prefs;
    g_ctx->prefs = p;
    prefs_load(p);
    return p;
}

static FakeRef* prefs_obj(FakePrefs* p)
{
    FakeRef* r = ref_new(REF_PREFS);
    if (!r) return NULL;
    r->name = dupstr("android/content/SharedPreferences");
    r->aux = p;
    return r;
}

static FakeRef* editor_obj(FakePrefsEditor* e)
{
    FakeRef* r = ref_new(REF_PREFS_EDITOR);
    if (!r) return NULL;
    r->name = dupstr("android/content/SharedPreferences$Editor");
    r->aux = e;
    return r;
}

static FakeRef* map_obj(FakePrefs* p)
{
    FakeRef* r = ref_new(REF_PREFS_MAP);
    if (!r) return NULL;
    r->name = dupstr("java/util/Map");
    r->aux = p;
    return r;
}

static FakeRef* set_obj(FakePrefs* p)
{
    FakeRef* r = ref_new(REF_PREFS_SET);
    if (!r) return NULL;
    r->name = dupstr("java/util/Set");
    r->aux = p;
    return r;
}

static FakeRef* iter_obj(PrefsIter* it)
{
    FakeRef* r = ref_new(REF_PREFS_ITER);
    if (!r) return NULL;
    r->name = dupstr("java/util/Iterator");
    r->aux = it;
    return r;
}

static char* pref_value_to_string(const PrefEntry* e)
{
    char buf[64];
    switch (e->type) {
    case PREF_TYPE_STRING:
        return dupstr(e->s ? e->s : "");
    case PREF_TYPE_INT:
        snprintf(buf, sizeof(buf), "%d", (int)e->i);
        return dupstr(buf);
    case PREF_TYPE_BOOL:
        return dupstr(e->i ? "true" : "false");
    case PREF_TYPE_FLOAT:
        snprintf(buf, sizeof(buf), "%.9g", (double)e->f);
        return dupstr(buf);
    case PREF_TYPE_LONG:
        snprintf(buf, sizeof(buf), "%lld", (long long)e->l);
        return dupstr(buf);
    default:
        return dupstr("");
    }
}

static FakeRef* entry_obj(const PrefEntry* e)
{
    FakeRef* r = ref_new(REF_PREFS_ENTRY);
    if (!r) return NULL;
    r->name = dupstr("java/util/Map$Entry");
    r->text = dupstr(e->key ? e->key : "");
    r->aux = pref_value_to_string(e);
    return r;
}

static FakePrefsEditor* editor_create(FakePrefs* p)
{
    FakePrefsEditor* ed = (FakePrefsEditor*)calloc(1, sizeof(FakePrefsEditor));
    if (!ed) return NULL;
    ed->prefs = p;
    if (!pref_entries_clone(p->entries, p->count, &ed->entries, &ed->count,
                            &ed->cap)) {
        free(ed);
        return NULL;
    }
    ed->next = g_ctx->editors;
    g_ctx->editors = ed;
    return ed;
}

static PrefsIter* iter_create(FakePrefs* p)
{
    PrefsIter* it = (PrefsIter*)calloc(1, sizeof(PrefsIter));
    if (!it) return NULL;
    size_t cap = 0;
    if (!pref_entries_clone(p->entries, p->count, &it->entries, &it->count,
                            &cap)) {
        free(it);
        return NULL;
    }
    it->index = 0;
    return it;
}

static int editor_commit(FakePrefsEditor* ed)
{
    if (!ed || !ed->prefs) return 0;
    FakePrefs* p = ed->prefs;
    PrefEntry* ne = NULL;
    size_t nc = 0, ncap = 0;
    if (!pref_entries_clone(ed->entries, ed->count, &ne, &nc, &ncap)) return 0;
    if (p->entries) {
        for (size_t i = 0; i < p->count; ++i) pref_entry_free(&p->entries[i]);
        free(p->entries);
    }
    p->entries = ne;
    p->count = nc;
    p->cap = ncap;
    return prefs_save(p);
}

/* ------------------------------------------------------------------------- */
/* Logging helpers                                                            */
/* ------------------------------------------------------------------------- */

static void log_call(const char* kind, jobject self, jmethodID mid)
{
    if (!log_level_enabled(FAKE_JNI_LOG_INFO)) return;
    const FakeRef* m = (const FakeRef*)mid;
    fake_jni_log(FAKE_JNI_LOG_INFO, "%s(%s#%s%s) self=%s", kind,
                 m && m->owner ? m->owner : "?",
                 m && m->name ? m->name : "?",
                 m && m->sig ? m->sig : "",
                 ref_name(self));
}

static void log_unhandled(const char* kind, const char* owner, const char* name)
{
    fake_jni_log(FAKE_JNI_LOG_WARN,
                 "%s: no policy for %s.%s — returning %s", kind,
                 owner ? owner : "?", name ? name : "?",
                 strcmp(kind, "CallVoidMethod") == 0 ? "void" : "null/0");
}

/* Decode an A-variant jvalue array into input_bridge_jvalue slots. */
static int sig_arg_count(const char* sig)
{
    if (!sig || sig[0] != '(') return 0;
    const char* p = sig + 1;
    int n = 0;
    while (*p && *p != ')') {
        if (*p == '[') {
            while (*p == '[') p++;
            if (*p == 'L') {
                while (*p && *p != ';') p++;
                if (*p == ';') p++;
            } else if (*p) {
                p++;
            }
        } else if (*p == 'L') {
            while (*p && *p != ';') p++;
            if (*p == ';') p++;
        } else {
            p++;
        }
        n++;
    }
    return n;
}

static int jvalues_to_ib(const jvalue* a, const char* sig,
                         input_bridge_jvalue* out, int cap)
{
    int n = sig_arg_count(sig);
    if (n < 0 || n > cap) return -1;
    if (n == 0) return 0;
    if (!a) return -1;
    _Static_assert(sizeof(jvalue) == sizeof(input_bridge_jvalue),
                   "jvalue and input_bridge_jvalue must have the same layout");
    for (int i = 0; i < n; ++i)
        memcpy(&out[i], &a[i], sizeof(input_bridge_jvalue));
    return n;
}

/* --- SharedPreferences dispatch ------------------------------------------ */

static int prefs_handle_obj(const char* owner, const char* name, const char* sig,
                            jobject self, const input_bridge_jvalue* av, int argc,
                            jobject* out)
{
    (void)owner;
    if (!name) return 0;
    if (!strcmp(name, "getSharedPreferences") && sig &&
        !strcmp(sig, "(Ljava/lang/String;I)Landroid/content/SharedPreferences;")) {
        const char* pname = (argc >= 1) ? ref_text((jobject)av[0].l) : NULL;
        pthread_mutex_lock(&g_prefs_lock);
        FakePrefs* p = prefs_get(pname ? pname : "default");
        FakeRef* r = p ? prefs_obj(p) : NULL;
        pthread_mutex_unlock(&g_prefs_lock);
        *out = (jobject)r;
        return 1;
    }
    if (!self || input_bridge_is_object(self)) return 0;
    const FakeRef* sr = (const FakeRef*)self;

    if (sr->kind == REF_PREFS) {
        FakePrefs* p = (FakePrefs*)sr->aux;
        if (!p) return 0;
        if (!strcmp(name, "edit")) {
            pthread_mutex_lock(&g_prefs_lock);
            FakePrefsEditor* ed = editor_create(p);
            pthread_mutex_unlock(&g_prefs_lock);
            *out = ed ? (jobject)editor_obj(ed) : NULL;
            return 1;
        }
        if (!strcmp(name, "getAll")) {
            *out = (jobject)map_obj(p);
            return 1;
        }
        if (!strcmp(name, "getString") && argc >= 2) {
            const char* key = ref_text((jobject)av[0].l);
            jobject def = (jobject)av[1].l;
            pthread_mutex_lock(&g_prefs_lock);
            int idx = key ? pref_entries_find(p->entries, p->count, key) : -1;
            jobject res = def;
            if (idx >= 0 && p->entries[idx].type == PREF_TYPE_STRING) {
                res = (jobject)string_ref(p->entries[idx].s ? p->entries[idx].s : "");
                fake_jni_log(FAKE_JNI_LOG_DEBUG,
                             "SharedPreferences(\"%s\"): getString(\"%s\") hit",
                             p->name, key ? key : "");
            }
            pthread_mutex_unlock(&g_prefs_lock);
            *out = res;
            return 1;
        }
        return 0;
    }

    if (sr->kind == REF_PREFS_EDITOR) {
        FakePrefsEditor* ed = (FakePrefsEditor*)sr->aux;
        if (!ed) return 0;
        const char* key = (argc >= 1) ? ref_text((jobject)av[0].l) : NULL;
        if (!strcmp(name, "putInt") && argc >= 2 && key) {
            pthread_mutex_lock(&g_prefs_lock);
            (void)pref_entries_set(&ed->entries, &ed->count, &ed->cap, key,
                                   PREF_TYPE_INT, (jint)av[1].i, 0.0f, 0, NULL);
            pthread_mutex_unlock(&g_prefs_lock);
            *out = self;
            return 1;
        }
        if (!strcmp(name, "putLong") && argc >= 2 && key) {
            pthread_mutex_lock(&g_prefs_lock);
            (void)pref_entries_set(&ed->entries, &ed->count, &ed->cap, key,
                                   PREF_TYPE_LONG, 0, 0.0f, (jlong)av[1].j, NULL);
            pthread_mutex_unlock(&g_prefs_lock);
            *out = self;
            return 1;
        }
        if (!strcmp(name, "putFloat") && argc >= 2 && key) {
            pthread_mutex_lock(&g_prefs_lock);
            (void)pref_entries_set(&ed->entries, &ed->count, &ed->cap, key,
                                   PREF_TYPE_FLOAT, 0, av[1].f, 0, NULL);
            pthread_mutex_unlock(&g_prefs_lock);
            *out = self;
            return 1;
        }
        if (!strcmp(name, "putBoolean") && argc >= 2 && key) {
            pthread_mutex_lock(&g_prefs_lock);
            (void)pref_entries_set(&ed->entries, &ed->count, &ed->cap, key,
                                   PREF_TYPE_BOOL, av[1].i ? 1 : 0, 0.0f, 0, NULL);
            pthread_mutex_unlock(&g_prefs_lock);
            *out = self;
            return 1;
        }
        if (!strcmp(name, "putString") && argc >= 2 && key) {
            jobject vobj = (jobject)av[1].l;
            const char* sval = vobj ? ref_text(vobj) : NULL;
            pthread_mutex_lock(&g_prefs_lock);
            if (vobj && sval) {
                (void)pref_entries_set(&ed->entries, &ed->count, &ed->cap, key,
                                       PREF_TYPE_STRING, 0, 0.0f, 0, sval);
            } else {
                pref_entries_remove(ed->entries, &ed->count, key);
            }
            pthread_mutex_unlock(&g_prefs_lock);
            *out = self;
            return 1;
        }
        if (!strcmp(name, "remove") && key) {
            pthread_mutex_lock(&g_prefs_lock);
            pref_entries_remove(ed->entries, &ed->count, key);
            pthread_mutex_unlock(&g_prefs_lock);
            *out = self;
            return 1;
        }
        if (!strcmp(name, "clear")) {
            pthread_mutex_lock(&g_prefs_lock);
            pref_entries_clear(&ed->entries, &ed->count, &ed->cap);
            pthread_mutex_unlock(&g_prefs_lock);
            *out = self;
            return 1;
        }
        return 0;
    }

    if (sr->kind == REF_PREFS_MAP) {
        FakePrefs* p = (FakePrefs*)sr->aux;
        if (!p) return 0;
        if (!strcmp(name, "entrySet")) {
            *out = (jobject)set_obj(p);
            return 1;
        }
        return 0;
    }

    if (sr->kind == REF_PREFS_SET) {
        FakePrefs* p = (FakePrefs*)sr->aux;
        if (!p) return 0;
        if (!strcmp(name, "iterator")) {
            pthread_mutex_lock(&g_prefs_lock);
            PrefsIter* it = iter_create(p);
            pthread_mutex_unlock(&g_prefs_lock);
            *out = it ? (jobject)iter_obj(it) : NULL;
            return 1;
        }
        return 0;
    }

    if (sr->kind == REF_PREFS_ITER) {
        PrefsIter* it = (PrefsIter*)sr->aux;
        if (!it) return 0;
        if (!strcmp(name, "next")) {
            if (it->index < it->count)
                *out = (jobject)entry_obj(&it->entries[it->index++]);
            else
                *out = NULL;
            return 1;
        }
        return 0;
    }

    if (sr->kind == REF_PREFS_ENTRY) {
        if (!strcmp(name, "getKey")) {
            *out = (jobject)string_ref(sr->text ? sr->text : "");
            return 1;
        }
        if (!strcmp(name, "getValue")) {
            *out = (jobject)string_ref(sr->aux ? (const char*)sr->aux : "");
            return 1;
        }
        return 0;
    }

    return 0;
}

static int prefs_handle_int(const char* owner, const char* name, jobject self,
                            const input_bridge_jvalue* av, int argc, jint* out)
{
    (void)owner;
    if (!name || !self || input_bridge_is_object(self)) return 0;
    const FakeRef* sr = (const FakeRef*)self;
    if (sr->kind == REF_PREFS) {
        if (strcmp(name, "getInt") != 0) return 0;
        FakePrefs* p = (FakePrefs*)sr->aux;
        if (!p) return 0;
        const char* key = (argc >= 1) ? ref_text((jobject)av[0].l) : NULL;
        jint def = (argc >= 2) ? (jint)av[1].i : 0;
        pthread_mutex_lock(&g_prefs_lock);
        int idx = key ? pref_entries_find(p->entries, p->count, key) : -1;
        jint v = def;
        if (idx >= 0) {
            const PrefEntry* e = &p->entries[idx];
            if (e->type == PREF_TYPE_INT) v = e->i;
            else if (e->type == PREF_TYPE_LONG) v = (jint)e->l;
        }
        pthread_mutex_unlock(&g_prefs_lock);
        *out = v;
        return 1;
    }
    if (sr->kind == REF_PREFS_MAP || sr->kind == REF_PREFS_SET) {
        if (strcmp(name, "size") != 0) return 0;
        FakePrefs* p = (FakePrefs*)sr->aux;
        if (!p) return 0;
        pthread_mutex_lock(&g_prefs_lock);
        jint n = (jint)p->count;
        pthread_mutex_unlock(&g_prefs_lock);
        *out = n;
        return 1;
    }
    return 0;
}

static int prefs_handle_long(const char* owner, const char* name, jobject self,
                             const input_bridge_jvalue* av, int argc, jlong* out)
{
    (void)owner;
    if (!name || !self || input_bridge_is_object(self)) return 0;
    const FakeRef* sr = (const FakeRef*)self;
    if (sr->kind != REF_PREFS) return 0;
    if (strcmp(name, "getLong") != 0) return 0;
    FakePrefs* p = (FakePrefs*)sr->aux;
    if (!p) return 0;
    const char* key = (argc >= 1) ? ref_text((jobject)av[0].l) : NULL;
    jlong def = (argc >= 2) ? (jlong)av[1].j : 0;
    pthread_mutex_lock(&g_prefs_lock);
    int idx = key ? pref_entries_find(p->entries, p->count, key) : -1;
    jlong v = def;
    if (idx >= 0) {
        const PrefEntry* e = &p->entries[idx];
        if (e->type == PREF_TYPE_LONG) v = e->l;
        else if (e->type == PREF_TYPE_INT) v = (jlong)e->i;
    }
    pthread_mutex_unlock(&g_prefs_lock);
    *out = v;
    return 1;
}

static int prefs_handle_float(const char* owner, const char* name, jobject self,
                              const input_bridge_jvalue* av, int argc, jfloat* out)
{
    (void)owner;
    if (!name || !self || input_bridge_is_object(self)) return 0;
    const FakeRef* sr = (const FakeRef*)self;
    if (sr->kind != REF_PREFS) return 0;
    if (strcmp(name, "getFloat") != 0) return 0;
    FakePrefs* p = (FakePrefs*)sr->aux;
    if (!p) return 0;
    const char* key = (argc >= 1) ? ref_text((jobject)av[0].l) : NULL;
    jfloat def = (argc >= 2) ? (jfloat)av[1].f : 0.0f;
    pthread_mutex_lock(&g_prefs_lock);
    int idx = key ? pref_entries_find(p->entries, p->count, key) : -1;
    jfloat v = def;
    if (idx >= 0) {
        const PrefEntry* e = &p->entries[idx];
        if (e->type == PREF_TYPE_FLOAT) v = e->f;
        else if (e->type == PREF_TYPE_INT) v = (jfloat)e->i;
    }
    pthread_mutex_unlock(&g_prefs_lock);
    *out = v;
    return 1;
}

static int prefs_handle_boolean(const char* owner, const char* name, jobject self,
                                const input_bridge_jvalue* av, int argc,
                                jboolean* out)
{
    (void)owner;
    if (!name || !self || input_bridge_is_object(self)) return 0;
    const FakeRef* sr = (const FakeRef*)self;
    if (sr->kind == REF_PREFS) {
        if (strcmp(name, "contains") != 0 || argc < 1) return 0;
        const char* key = ref_text((jobject)av[0].l);
        FakePrefs* p = (FakePrefs*)sr->aux;
        if (!p) return 0;
        pthread_mutex_lock(&g_prefs_lock);
        int found = key && pref_entries_find(p->entries, p->count, key) >= 0;
        pthread_mutex_unlock(&g_prefs_lock);
        *out = found ? JNI_TRUE : JNI_FALSE;
        return 1;
    }
    if (sr->kind == REF_PREFS_EDITOR) {
        if (strcmp(name, "commit") != 0) return 0;
        FakePrefsEditor* ed = (FakePrefsEditor*)sr->aux;
        if (!ed) return 0;
        pthread_mutex_lock(&g_prefs_lock);
        int ok = editor_commit(ed);
        pthread_mutex_unlock(&g_prefs_lock);
        *out = ok ? JNI_TRUE : JNI_FALSE;
        return 1;
    }
    if (sr->kind == REF_PREFS_ITER) {
        if (strcmp(name, "hasNext") != 0) return 0;
        PrefsIter* it = (PrefsIter*)sr->aux;
        if (!it) return 0;
        *out = (it->index < it->count) ? JNI_TRUE : JNI_FALSE;
        return 1;
    }
    if (sr->kind == REF_PREFS_MAP || sr->kind == REF_PREFS_SET) {
        if (strcmp(name, "isEmpty") != 0) return 0;
        FakePrefs* p = (FakePrefs*)sr->aux;
        if (!p) return 0;
        pthread_mutex_lock(&g_prefs_lock);
        int empty = p->count == 0;
        pthread_mutex_unlock(&g_prefs_lock);
        *out = empty ? JNI_TRUE : JNI_FALSE;
        return 1;
    }
    return 0;
}

static int prefs_handle_void(const char* owner, const char* name, jobject self,
                             const input_bridge_jvalue* av, int argc)
{
    (void)owner; (void)av; (void)argc;
    if (!name || !self || input_bridge_is_object(self)) return 0;
    const FakeRef* sr = (const FakeRef*)self;
    if (sr->kind != REF_PREFS_EDITOR) return 0;
    if (strcmp(name, "apply") != 0) return 0;
    FakePrefsEditor* ed = (FakePrefsEditor*)sr->aux;
    if (!ed) return 0;
    pthread_mutex_lock(&g_prefs_lock);
    (void)editor_commit(ed);
    pthread_mutex_unlock(&g_prefs_lock);
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Call policy: the handful of Java answers the engine needs to boot         */
/* ------------------------------------------------------------------------- */

static jobject dispatch_object_call(const char* owner, const char* name,
                                    const char* sig, jobject self, jobject arg0)
{
    const FakeJniConfig* c = &g_ctx->cfg;

    if (!name) name = "";

    /* java.lang.Object.getClass(): the engine reflects on the class of a
     * context/locale/version object.  Returning NULL here is not "unknown";
     * the next GetMethodID/GetFieldID runs on a null jclass. */
    if (!strcmp(name, "getClass"))
        return (jobject)class_of_object(self);

    /* java.lang.Class / ClassLoader */
    if (!strcmp(name, "getClassLoader"))
        return (jobject)g_ctx->class_loader;

    if (!strcmp(name, "forName")) {
        const char* cls = ref_text(arg0);
        fake_jni_log(FAKE_JNI_LOG_INFO, "Class.forName(\"%s\", init, loader) -> fake class",
                     cls ? cls : "null");
        return (jobject)class_ref(cls);
    }

    if (!strcmp(name, "findLibrary")) {
        const char* lib = ref_text(arg0);
        const char* path = NULL;
        if (lib && !strcmp(lib, "il2cpp")) path = c->il2cpp_path;
        else if (lib && !strcmp(lib, "unity")) path = c->unity_path;
        else if (lib && !strcmp(lib, "main")) path = c->main_path;

        if (!path) {
            fake_jni_log(FAKE_JNI_LOG_ERROR,
                         "ClassLoader.findLibrary(\"%s\") has no configured path — "
                         "Unity will report \"Failed to load Il2CPP.\"",
                         lib ? lib : "null");
            return NULL;
        }
        fake_jni_log(FAKE_JNI_LOG_INFO, "ClassLoader.findLibrary(\"%s\") -> \"%s\"", lib, path);
        return (jobject)string_ref(path);
    }

    /* Context / Activity */
    if (!strcmp(name, "getApplicationContext") || !strcmp(name, "getBaseContext"))
        return (jobject)(g_ctx->context ? g_ctx->context : self);

    /* Resources: returning NULL made every later Resources.getConfiguration(),
     * DisplayMetrics and DPI query run on a null receiver.  Non-null fake
     * objects keep those chains well-defined (unknown methods still answer
     * NULL/0 through the policy table). */
    if (!strcmp(name, "getResources"))
        return (jobject)object_ref("android/content/res/Resources", NULL);

    if (!strcmp(name, "getConfiguration"))
        return (jobject)object_ref("android/content/res/Configuration", NULL);

    if (!strcmp(name, "getDisplayMetrics"))
        return (jobject)object_ref("android/util/DisplayMetrics", NULL);

    if (!strcmp(name, "getDisplay"))
        return (jobject)object_ref("android/view/Display", NULL);

    /* HandlerThread / Handler / Message: Unity 6's Java choreographer and
     * main-thread job queue run through these.  NULL here looked like "no
     * looper / no message" and left native waits with nothing to wake them. */
    if (!strcmp(name, "getLooper"))
        return (jobject)object_ref("android/os/Looper", NULL);

    if (!strcmp(name, "obtainMessage") || !strcmp(name, "obtain"))
        return (jobject)object_ref("android/os/Message", NULL);

    if (!strcmp(name, "newInterfaceProxy"))
        return (jobject)object_ref("bitter/jnibridge/JNIBridge$Proxy", NULL);

    /* android.net.Uri.encode()/decode(): the engine encodes file-system paths
     * and PlayerPrefs keys/values through them.  Both are identity here so
     * stored keys round-trip unchanged; returning NULL dropped the string. */
    if (!strcmp(name, "encode") || !strcmp(name, "decode")) {
        if (arg0 && ref_text(arg0)) return arg0;
        return (jobject)string_ref("");
    }

    /* android.os.Environment */
    if (!strcmp(name, "getExternalStorageState"))
        return (jobject)string_ref("mounted");

    if (!strcmp(name, "getExternalStorageDirectory") ||
        !strcmp(name, "getExternalStoragePublicDirectory") ||
        !strcmp(name, "getDataDirectory"))
        return (jobject)object_ref("java/io/File", c->external_files_dir);

    if (!strcmp(name, "getExternalCacheDir"))
        return (jobject)object_ref("java/io/File", c->cache_dir);

    if (!strcmp(name, "getApplicationInfo"))
        return (jobject)g_ctx->application_info;

    if (!strcmp(name, "getAssets"))
        return (jobject)g_ctx->assets;

    if (!strcmp(name, "getPackageManager"))
        return (jobject)g_ctx->package_manager;

    if (!strcmp(name, "getPackageInfo")) {
        /* The engine reads PackageInfo.versionCode after this call; returning
         * NULL made the following GetFieldID/GetIntField dance run on null.
         * A fake object keeps the field reads well-defined (versionCode 0). */
        return (jobject)object_ref("android/content/pm/PackageInfo", NULL);
    }

    if (!strcmp(name, "getPackageCodePath") || !strcmp(name, "getPackageResourcePath"))
        return (jobject)string_ref(c->data_apk_path);

    if (!strcmp(name, "getPackageName"))
        return (jobject)string_ref(c->package_name);

    if (!strcmp(name, "getFilesDir") || !strcmp(name, "getDataDir"))
        return (jobject)object_ref("java/io/File", c->files_dir);

    if (!strcmp(name, "getCacheDir"))
        return (jobject)object_ref("java/io/File", c->cache_dir);

    if (!strcmp(name, "getExternalFilesDir"))
        return (jobject)object_ref("java/io/File", c->external_files_dir);

    if (!strcmp(name, "getObbDir"))
        return (jobject)object_ref("java/io/File", c->obb_dir);

    if (!strcmp(name, "getObbDirs")) {
        fake_jni_log(FAKE_JNI_LOG_WARN, "Context.getObbDirs() not modelled — returning null");
        return NULL;
    }

    /* java.lang.String.getBytes([charset]): Unity converts a returned Java
     * String back into UTF-8 bytes (used for SharedPreferences.getString). */
    if (!strcmp(name, "getBytes") && self && !input_bridge_is_object(self)) {
        const FakeRef* sr = (const FakeRef*)self;
        if (sr->kind == REF_STRING) {
            const char* text = sr->text ? sr->text : "";
            size_t len = strlen(text);
            jbyteArray arr = array_new((jsize)len, 1);
            if (arr && len > 0 && ((FakeRef*)arr)->aux)
                memcpy(((FakeRef*)arr)->aux, text, len);
            return (jobject)arr;
        }
    }

    /* java.io.File */
    if (!strcmp(name, "getAbsolutePath") || !strcmp(name, "getPath") ||
        !strcmp(name, "getCanonicalPath") || !strcmp(name, "toString"))
        return (jobject)string_ref(ref_text(self));

    if (!strcmp(name, "exists") || !strcmp(name, "isDirectory") || !strcmp(name, "isFile"))
        return NULL; /* boolean callers use CallBooleanMethod; handled there */

    /* Unknown: log loudly, return null. */
    log_unhandled("CallObjectMethod", owner, name);
    (void)sig;
    return NULL;
}

static jboolean dispatch_boolean_call(const char* owner, const char* name, jobject self)
{
    (void)owner;
    if (!strcmp(name, "exists") || !strcmp(name, "isFile")) return JNI_TRUE;
    if (!strcmp(name, "isDirectory")) return JNI_FALSE;
    log_unhandled("CallBooleanMethod", owner, name);
    (void)self;
    return JNI_FALSE;
}

/* Boolean calls that need their first argument (String.equals etc.). */
static jboolean dispatch_boolean_call_arg(const char* owner, const char* name,
                                          jobject self, jobject arg0)
{
    if (!strcmp(name, "equals")) {
        const char* a = ref_text(self);
        const char* b = ref_text(arg0);
        return (a && b && strcmp(a, b) == 0) ? JNI_TRUE : JNI_FALSE;
    }
    if (!strcmp(name, "post") || !strcmp(name, "postDelayed") ||
        !strcmp(name, "postAtTime") || !strcmp(name, "postAtFrontOfQueue") ||
        !strcmp(name, "sendMessage") || !strcmp(name, "sendMessageDelayed") ||
        !strcmp(name, "sendMessageAtTime") ||
        !strcmp(name, "sendEmptyMessage") ||
        !strcmp(name, "sendEmptyMessageDelayed") ||
        !strcmp(name, "sendEmptyMessageAtTime"))
        return JNI_TRUE;
    if (!strcmp(name, "hasSystemFeature")) return JNI_FALSE;
    return dispatch_boolean_call(owner, name, self);
}

static jint dispatch_int_call(const char* owner, const char* name, jobject self)
{
    if (!strcmp(name, "hashCode")) return 1;
    if (!strcmp(name, "length")) {
        /* java.lang.String.length(): the engine sizes native buffers from it
         * (OBB path construction); returning 0 for a non-empty string can
         * under-size a buffer. */
        if (owner && (!strcmp(owner, "java.lang.String") ||
                      !strcmp(owner, "java/lang/String"))) {
            const char* text = ref_text(self);
            return text ? (jint)strlen(text) : 0;
        }
    }
    if (!strcmp(name, "getRequestedOrientation")) {
        /* ActivityInfo.SCREEN_ORIENTATION_LANDSCAPE matches the PC form
         * factor and avoids the engine treating the display as portrait. */
        return 0;
    }
    log_unhandled("CallIntMethod", owner, name);
    return 0;
}

static jlong dispatch_long_call(const char* owner, const char* name, jobject self)
{
    (void)self;
    log_unhandled("CallLongMethod", owner, name);
    return 0;
}

/* ------------------------------------------------------------------------- */
/* JNIEnv implementation                                                      */
/* ------------------------------------------------------------------------- */

/* --- classes and reflection ---------------------------------------------- */

static jint JNICALL jni_GetVersion(JNIEnv env) { (void)env; return JNI_VERSION_1_6; }

static jclass JNICALL jni_DefineClass(JNIEnv env, const char* name, jobject loader,
                                      const jbyte* buf, jsize len)
{
    (void)env; (void)loader; (void)buf; (void)len;
    fake_jni_log(FAKE_JNI_LOG_WARN, "DefineClass(\"%s\") not supported", name ? name : "?");
    return NULL;
}

static jclass JNICALL jni_FindClass(JNIEnv env, const char* name)
{
    (void)env;
    fake_jni_log(FAKE_JNI_LOG_INFO, "FindClass(\"%s\")", name ? name : "null");
    return (jclass)class_ref(name);
}

static jmethodID JNICALL jni_FromReflectedMethod(JNIEnv env, jobject m)
{
    (void)env; fake_jni_log(FAKE_JNI_LOG_WARN, "FromReflectedMethod(%s)", ref_name(m));
    return NULL;
}
static jfieldID JNICALL jni_FromReflectedField(JNIEnv env, jobject f)
{
    (void)env; fake_jni_log(FAKE_JNI_LOG_WARN, "FromReflectedField(%s)", ref_name(f));
    return NULL;
}
static jobject JNICALL jni_ToReflectedMethod(JNIEnv env, jclass cls, jmethodID mid,
                                             jboolean isStatic)
{
    (void)env; (void)cls; (void)mid; (void)isStatic;
    fake_jni_log(FAKE_JNI_LOG_WARN, "ToReflectedMethod not supported");
    return NULL;
}
static jobject JNICALL jni_ToReflectedField(JNIEnv env, jclass cls, jfieldID fid,
                                            jboolean isStatic)
{
    (void)env; (void)cls; (void)fid; (void)isStatic;
    fake_jni_log(FAKE_JNI_LOG_WARN, "ToReflectedField not supported");
    return NULL;
}

static jclass JNICALL jni_GetSuperclass(JNIEnv env, jclass cls)
{
    (void)env;
    fake_jni_log(FAKE_JNI_LOG_WARN, "GetSuperclass(%s) not modelled", ref_name(cls));
    return NULL;
}

static jboolean JNICALL jni_IsAssignableFrom(JNIEnv env, jclass a, jclass b)
{
    (void)env; (void)b;
    fake_jni_log(FAKE_JNI_LOG_DEBUG, "IsAssignableFrom(%s, ...) -> true", ref_name(a));
    return JNI_TRUE;
}

/* --- exceptions ----------------------------------------------------------- */

static jint JNICALL jni_Throw(JNIEnv env, jthrowable t)
{
    (void)env; fake_jni_log(FAKE_JNI_LOG_WARN, "Throw(%s) swallowed", ref_name(t));
    return 0;
}
static jint JNICALL jni_ThrowNew(JNIEnv env, jclass cls, const char* msg)
{
    (void)env;
    fake_jni_log(FAKE_JNI_LOG_WARN, "ThrowNew(%s, \"%s\") swallowed",
                 ref_name(cls), msg ? msg : "");
    return 0;
}
static jthrowable JNICALL jni_ExceptionOccurred(JNIEnv env) { (void)env; return NULL; }
static void JNICALL jni_ExceptionDescribe(JNIEnv env) { (void)env; }
static void JNICALL jni_ExceptionClear(JNIEnv env) { (void)env; }

static void JNICALL jni_FatalError(JNIEnv env, const char* msg)
{
    (void)env;
    fake_jni_log(FAKE_JNI_LOG_FATAL, "JNI FatalError: %s", msg ? msg : "(null)");
    abort();
}

/* --- local frames and refs ------------------------------------------------ */

static jint JNICALL jni_PushLocalFrame(JNIEnv env, jint cap) { (void)env; (void)cap; return 0; }
static jobject JNICALL jni_PopLocalFrame(JNIEnv env, jobject result)
{
    (void)env; return result;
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
static void JNICALL jni_DeleteLocalRef(JNIEnv env, jobject obj) { (void)env; (void)obj; }
static jboolean JNICALL jni_IsSameObject(JNIEnv env, jobject a, jobject b)
{
    (void)env; return a == b ? JNI_TRUE : JNI_FALSE;
}
static jobject JNICALL jni_NewLocalRef(JNIEnv env, jobject obj) { (void)env; return obj; }
static jint JNICALL jni_EnsureLocalCapacity(JNIEnv env, jint cap) { (void)env; (void)cap; return 0; }

/* --- object creation and class queries ------------------------------------ */

static jobject JNICALL jni_AllocObject(JNIEnv env, jclass cls)
{
    (void)env;
    fake_jni_log(FAKE_JNI_LOG_INFO, "AllocObject(%s)", ref_name(cls));
    return (jobject)object_ref(ref_name(cls), NULL);
}

static int fake_class_eq(const char* a, const char* b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        char ca = (*a == '.') ? '/' : *a;
        char cb = (*b == '.') ? '/' : *b;
        if (ca != cb) return 0;
        ++a; ++b;
    }
    return *a == '\0' && *b == '\0';
}

/* Unity builds Java Strings from UTF-8 byte arrays via
 * new String(byte[], "UTF-8") (used for PlayerPrefs key/value encoding
 * through android.net.Uri.encode).  Decode the byte[] into our string ref. */
static jobject fake_string_from_bytes(jobject bytes)
{
    if (input_bridge_is_object(bytes)) return (jobject)string_ref("");
    const FakeRef* a = (const FakeRef*)bytes;
    if (!a || a->kind != REF_ARRAY || !a->aux || a->value <= 0)
        return (jobject)string_ref("");
    size_t len = (size_t)a->value;
    if (len > (16u << 20)) return (jobject)string_ref("");
    char* buf = (char*)malloc(len + 1);
    if (!buf) return (jobject)string_ref("");
    memcpy(buf, a->aux, len);
    buf[len] = '\0';
    jobject r = (jobject)string_ref(buf);
    free(buf);
    return r;
}

static jobject JNICALL jni_NewObjectV(JNIEnv env, jclass cls, jmethodID mid,
                                      va_list args)
{
    (void)env;
    const FakeRef* m = (const FakeRef*)mid;
    const char* cname = ref_name(cls);
    const char* mname = m && m->name ? m->name : "?";
    const char* msig = m && m->sig ? m->sig : "";

    if (m && m->name && !strcmp(m->name, "<init>") && m->sig &&
        fake_class_eq(cname, "java/lang/String")) {
        if (!strcmp(m->sig, "([BLjava/lang/String;)V")) {
            jobject bytes = va_arg(args, jobject);
            jobject charset = va_arg(args, jobject);
            (void)charset;
            jobject r = fake_string_from_bytes(bytes);
            fake_jni_log(FAKE_JNI_LOG_DEBUG, "NewObject(%s#<init>%s) -> \"%s\"",
                         cname, msig, ref_text(r) ? ref_text(r) : "");
            return r;
        }
        if (!strcmp(m->sig, "([B)V")) {
            jobject bytes = va_arg(args, jobject);
            return fake_string_from_bytes(bytes);
        }
        if (!strcmp(m->sig, "(Ljava/lang/String;)V")) {
            jobject s = va_arg(args, jobject);
            return s ? s : (jobject)string_ref("");
        }
    }
    fake_jni_log(FAKE_JNI_LOG_INFO, "NewObject(%s#%s) -> fake object",
                 cname, mname);
    return (jobject)object_ref(cname, NULL);
}
static jobject JNICALL jni_NewObject(JNIEnv env, jclass cls, jmethodID mid, ...)
{
    va_list ap; va_start(ap, mid);
    jobject r = jni_NewObjectV(env, cls, mid, ap);
    va_end(ap); return r;
}
static jobject JNICALL jni_NewObjectA(JNIEnv env, jclass cls, jmethodID mid,
                                      const jvalue* args)
{
    (void)env;
    const FakeRef* m = (const FakeRef*)mid;
    const char* cname = ref_name(cls);
    if (m && m->name && !strcmp(m->name, "<init>") && m->sig &&
        fake_class_eq(cname, "java/lang/String")) {
        if (!args) return (jobject)string_ref("");
        if (!strcmp(m->sig, "([BLjava/lang/String;)V") || !strcmp(m->sig, "([B)V"))
            return fake_string_from_bytes((jobject)args[0].l);
        if (!strcmp(m->sig, "(Ljava/lang/String;)V"))
            return args[0].l ? (jobject)args[0].l : (jobject)string_ref("");
    }
    return (jobject)object_ref(cname, NULL);
}

static jclass JNICALL jni_GetObjectClass(JNIEnv env, jobject obj)
{
    (void)env;
    return (jclass)class_of_object(obj);
}

static jboolean JNICALL jni_IsInstanceOf(JNIEnv env, jobject obj, jclass cls)
{
    (void)env;
    if (input_bridge_is_object(obj)) {
        const FakeRef* c = (const FakeRef*)cls;
        bool isa = input_bridge_object_isa(obj, c && c->name ? c->name : NULL);
        fake_jni_log(FAKE_JNI_LOG_DEBUG, "IsInstanceOf(%s, %s) -> %s",
                     input_bridge_class_name(obj), ref_name(cls),
                     isa ? "true" : "false");
        return isa ? JNI_TRUE : JNI_FALSE;
    }
    fake_jni_log(FAKE_JNI_LOG_DEBUG, "IsInstanceOf(%s, %s) -> true",
                 ref_name(obj), ref_name(cls));
    return JNI_TRUE;
}

static jmethodID JNICALL jni_GetMethodID(JNIEnv env, jclass cls, const char* name,
                                         const char* sig)
{
    (void)env;
    const char* owner = ref_name(cls);
    fake_jni_log(FAKE_JNI_LOG_INFO, "GetMethodID(%s#%s %s)", owner,
                 name ? name : "?", sig ? sig : "?");
    return (jmethodID)method_ref(owner, name, sig);
}

static jmethodID JNICALL jni_GetStaticMethodID(JNIEnv env, jclass cls, const char* name,
                                               const char* sig)
{
    (void)env;
    const char* owner = ref_name(cls);
    fake_jni_log(FAKE_JNI_LOG_INFO, "GetStaticMethodID(%s#%s %s)", owner,
                 name ? name : "?", sig ? sig : "?");
    return (jmethodID)method_ref(owner, name, sig);
}

/* --- object calls --------------------------------------------------------- */

static jobject dispatch_from_mid(jmethodID mid, jobject self, jobject arg0)
{
    const FakeRef* m = (const FakeRef*)mid;
    if (!m) {
        fake_jni_log(FAKE_JNI_LOG_WARN, "Call*Method with null jmethodID");
        return NULL;
    }
    return dispatch_object_call(m->owner, m->name, m->sig, self, arg0);
}

static int sig_takes_args(const FakeRef* m)
{
    return m && m->sig && m->sig[0] == '(' && m->sig[1] != ')';
}

static jobject JNICALL jni_CallObjectMethodV(JNIEnv env, jobject self, jmethodID mid,
                                             va_list args)
{
    (void)env;
    log_call("CallObjectMethod", self, mid);
    const FakeRef* m = (const FakeRef*)mid;
    jobject bridge_out = NULL;
    if (bridge_try_object(m, self, args, &bridge_out)) return bridge_out;
    if (m && m->owner && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = input_bridge_decode_va_args(m->sig, args, av, 8);
        if (argc >= 0) {
            jobject prefs_out = NULL;
            if (prefs_handle_obj(m->owner, m->name, m->sig, self, av, argc,
                                 &prefs_out)) {
                return prefs_out;
            }
        }
    }
    jobject a0 = NULL;
    if (sig_takes_args(m)) a0 = va_arg(args, jobject);
    return dispatch_from_mid(mid, self, a0);
}
static jobject JNICALL jni_CallObjectMethod(JNIEnv env, jobject self, jmethodID mid, ...)
{
    va_list ap; va_start(ap, mid);
    jobject r = jni_CallObjectMethodV(env, self, mid, ap);
    va_end(ap); return r;
}
static jobject JNICALL jni_CallObjectMethodA(JNIEnv env, jobject self, jmethodID mid,
                                             const jvalue* args)
{
    (void)env;
    log_call("CallObjectMethod", self, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->owner && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = jvalues_to_ib(args, m->sig, av, 8);
        if (argc >= 0) {
            jobject prefs_out = NULL;
            if (prefs_handle_obj(m->owner, m->name, m->sig, self, av, argc,
                                 &prefs_out)) {
                return prefs_out;
            }
        }
    }
    jobject a0 = (args && sig_takes_args(m)) ? args[0].l : NULL;
    return dispatch_from_mid(mid, self, a0);
}

/* Primitive-return call variants.  The V entry points consult the input
 * bridge first (Android KeyEvent/MotionEvent/InputDevice/... objects). */
#define DEFINE_PRIM_CALL(NAME, CTYPE, ZERO, DISPATCH)                                \
    static CTYPE JNICALL jni_Call##NAME##MethodV(JNIEnv env, jobject self,           \
                                                 jmethodID mid, va_list args)        \
    {                                                                                \
        (void)env; (void)args;                                                       \
        log_call("Call" #NAME "Method", self, mid);                                  \
        { const FakeRef* m = (const FakeRef*)mid;                                    \
          return DISPATCH(m ? m->owner : "?", m ? m->name : "?", self); }            \
    }                                                                                \
    static CTYPE JNICALL jni_Call##NAME##Method(JNIEnv env, jobject self,            \
                                                jmethodID mid, ...)                  \
    {                                                                                \
        va_list ap; va_start(ap, mid);                                               \
        CTYPE r = jni_Call##NAME##MethodV(env, self, mid, ap);                       \
        va_end(ap); return r;                                                        \
    }                                                                                \
    static CTYPE JNICALL jni_Call##NAME##MethodA(JNIEnv env, jobject self,           \
                                                 jmethodID mid, const jvalue* a)     \
    {                                                                                \
        (void)env; (void)a;                                                          \
        log_call("Call" #NAME "Method", self, mid);                                  \
        { const FakeRef* m = (const FakeRef*)mid;                                    \
          return DISPATCH(m ? m->owner : "?", m ? m->name : "?", self); }            \
    }

static jboolean prim_boolean(const char* o, const char* n, jobject s)
{ return dispatch_boolean_call(o, n, s); }
static jint prim_int(const char* o, const char* n, jobject s)
{ return dispatch_int_call(o, n, s); }
static jlong prim_long(const char* o, const char* n, jobject s)
{ return dispatch_long_call(o, n, s); }
static jbyte prim_zero_b(const char* o, const char* n, jobject s)
{ (void)n; (void)s; log_unhandled("CallByteMethod", o, n); return 0; }
static jchar prim_zero_c(const char* o, const char* n, jobject s)
{ (void)n; (void)s; log_unhandled("CallCharMethod", o, n); return 0; }
static jshort prim_zero_s(const char* o, const char* n, jobject s)
{ (void)n; (void)s; log_unhandled("CallShortMethod", o, n); return 0; }
static jfloat prim_zero_f(const char* o, const char* n, jobject s)
{ (void)n; (void)s; log_unhandled("CallFloatMethod", o, n); return 0.0f; }
static jdouble prim_zero_d(const char* o, const char* n, jobject s)
{ (void)n; (void)s; log_unhandled("CallDoubleMethod", o, n); return 0.0; }

static jint JNICALL jni_CallIntMethodV(JNIEnv env, jobject self, jmethodID mid,
                                       va_list args)
{
    (void)env;
    log_call("CallIntMethod", self, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->owner && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = input_bridge_decode_va_args(m->sig, args, av, 8);
        int32_t v = 0;
        if (argc >= 0) {
            jint pv = 0;
            if (prefs_handle_int(m->owner, m->name, self, av, argc, &pv))
                return (jint)pv;
            if (input_bridge_handle_jni_int(m->owner, m->name, m->sig, self,
                                            av, argc, &v)) {
                return (jint)v;
            }
        }
    }
    return prim_int(m ? m->owner : "?", m ? m->name : "?", self);
}
static jint JNICALL jni_CallIntMethod(JNIEnv env, jobject self, jmethodID mid, ...)
{
    va_list ap; va_start(ap, mid);
    jint r = jni_CallIntMethodV(env, self, mid, ap);
    va_end(ap); return r;
}
static jint JNICALL jni_CallIntMethodA(JNIEnv env, jobject self, jmethodID mid,
                                       const jvalue* a)
{
    (void)env;
    log_call("CallIntMethod", self, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = jvalues_to_ib(a, m->sig, av, 8);
        if (argc >= 0) {
            jint pv = 0;
            if (prefs_handle_int(m->owner, m->name, self, av, argc, &pv))
                return (jint)pv;
        }
    }
    return prim_int(m ? m->owner : "?", m ? m->name : "?", self);
}

static jlong JNICALL jni_CallLongMethodV(JNIEnv env, jobject self, jmethodID mid,
                                         va_list args)
{
    (void)env;
    log_call("CallLongMethod", self, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->owner && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = input_bridge_decode_va_args(m->sig, args, av, 8);
        int64_t v = 0;
        if (argc >= 0) {
            jlong pv = 0;
            if (prefs_handle_long(m->owner, m->name, self, av, argc, &pv))
                return (jlong)pv;
            if (input_bridge_handle_jni_long(m->owner, m->name, m->sig, self,
                                             av, argc, &v)) {
                return (jlong)v;
            }
        }
    }
    return prim_long(m ? m->owner : "?", m ? m->name : "?", self);
}
static jlong JNICALL jni_CallLongMethod(JNIEnv env, jobject self, jmethodID mid, ...)
{
    va_list ap; va_start(ap, mid);
    jlong r = jni_CallLongMethodV(env, self, mid, ap);
    va_end(ap); return r;
}
static jlong JNICALL jni_CallLongMethodA(JNIEnv env, jobject self, jmethodID mid,
                                         const jvalue* a)
{
    (void)env;
    log_call("CallLongMethod", self, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = jvalues_to_ib(a, m->sig, av, 8);
        if (argc >= 0) {
            jlong pv = 0;
            if (prefs_handle_long(m->owner, m->name, self, av, argc, &pv))
                return (jlong)pv;
        }
    }
    return prim_long(m ? m->owner : "?", m ? m->name : "?", self);
}

static jfloat JNICALL jni_CallFloatMethodV(JNIEnv env, jobject self, jmethodID mid,
                                           va_list args)
{
    (void)env;
    log_call("CallFloatMethod", self, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->owner && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = input_bridge_decode_va_args(m->sig, args, av, 8);
        float v = 0.0f;
        if (argc >= 0) {
            jfloat pv = 0.0f;
            if (prefs_handle_float(m->owner, m->name, self, av, argc, &pv))
                return (jfloat)pv;
            if (input_bridge_handle_jni_float(m->owner, m->name, m->sig, self,
                                              av, argc, &v)) {
                return (jfloat)v;
            }
        }
    }
    return prim_zero_f(m ? m->owner : "?", m ? m->name : "?", self);
}
static jfloat JNICALL jni_CallFloatMethod(JNIEnv env, jobject self, jmethodID mid, ...)
{
    va_list ap; va_start(ap, mid);
    jfloat r = jni_CallFloatMethodV(env, self, mid, ap);
    va_end(ap); return r;
}
static jfloat JNICALL jni_CallFloatMethodA(JNIEnv env, jobject self, jmethodID mid,
                                           const jvalue* a)
{
    (void)env;
    log_call("CallFloatMethod", self, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = jvalues_to_ib(a, m->sig, av, 8);
        if (argc >= 0) {
            jfloat pv = 0.0f;
            if (prefs_handle_float(m->owner, m->name, self, av, argc, &pv))
                return (jfloat)pv;
        }
    }
    return prim_zero_f(m ? m->owner : "?", m ? m->name : "?", self);
}

/* Boolean calls are hand-written (not via DEFINE_PRIM_CALL) because a few of
 * them need the first argument: String.equals(Object), Handler.post*
 * returning true so the engine believes the runnable was queued. */
static jboolean JNICALL jni_CallBooleanMethodV(JNIEnv env, jobject self,
                                               jmethodID mid, va_list args)
{
    (void)env;
    log_call("CallBooleanMethod", self, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->owner && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = input_bridge_decode_va_args(m->sig, args, av, 8);
        bool v = false;
        if (argc >= 0) {
            jboolean pv = JNI_FALSE;
            if (prefs_handle_boolean(m->owner, m->name, self, av, argc, &pv))
                return pv;
            if (input_bridge_handle_jni_boolean(m->owner, m->name, m->sig, self,
                                                av, argc, &v)) {
                return v ? JNI_TRUE : JNI_FALSE;
            }
        }
    }
    jobject a0 = NULL;
    if (sig_takes_args(m)) a0 = va_arg(args, jobject);
    return dispatch_boolean_call_arg(m ? m->owner : "?", m ? m->name : "?", self,
                                     a0);
}
static jboolean JNICALL jni_CallBooleanMethod(JNIEnv env, jobject self,
                                              jmethodID mid, ...)
{
    va_list ap; va_start(ap, mid);
    jboolean r = jni_CallBooleanMethodV(env, self, mid, ap);
    va_end(ap); return r;
}
static jboolean JNICALL jni_CallBooleanMethodA(JNIEnv env, jobject self,
                                               jmethodID mid, const jvalue* a)
{
    (void)env;
    log_call("CallBooleanMethod", self, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = jvalues_to_ib(a, m->sig, av, 8);
        if (argc >= 0) {
            jboolean pv = JNI_FALSE;
            if (prefs_handle_boolean(m->owner, m->name, self, av, argc, &pv))
                return pv;
        }
    }
    jobject a0 = (a && sig_takes_args(m)) ? a[0].l : NULL;
    return dispatch_boolean_call_arg(m ? m->owner : "?", m ? m->name : "?", self,
                                     a0);
}

DEFINE_PRIM_CALL(Byte,    jbyte,    0,         prim_zero_b)
DEFINE_PRIM_CALL(Char,    jchar,    0,         prim_zero_c)
DEFINE_PRIM_CALL(Short,   jshort,   0,         prim_zero_s)
DEFINE_PRIM_CALL(Double,  jdouble,  0.0,       prim_zero_d)

static void JNICALL jni_CallVoidMethodV(JNIEnv env, jobject self, jmethodID mid,
                                        va_list args)
{
    (void)env;
    log_call("CallVoidMethod", self, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->owner && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = input_bridge_decode_va_args(m->sig, args, av, 8);
        if (argc >= 0) {
            if (prefs_handle_void(m->owner, m->name, self, av, argc)) return;
            if (input_bridge_handle_jni_void(m->owner, m->name, m->sig, self,
                                             av, argc)) {
                return;
            }
        }
    }
}
static void JNICALL jni_CallVoidMethod(JNIEnv env, jobject self, jmethodID mid, ...)
{
    va_list ap; va_start(ap, mid);
    jni_CallVoidMethodV(env, self, mid, ap);
    va_end(ap);
}
static void JNICALL jni_CallVoidMethodA(JNIEnv env, jobject self, jmethodID mid,
                                        const jvalue* a)
{
    (void)env;
    log_call("CallVoidMethod", self, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = jvalues_to_ib(a, m->sig, av, 8);
        if (argc >= 0 &&
            prefs_handle_void(m->owner, m->name, self, av, argc)) {
            return;
        }
    }
}

/* Nonvirtual variants: identical policy, extra jclass argument ignored. */
#define DEFINE_NONVIRT_CALL(NAME, CTYPE, ZERO, DISPATCH)                             \
    static CTYPE JNICALL jni_CallNonvirtual##NAME##MethodV(                          \
        JNIEnv env, jobject self, jclass cls, jmethodID mid, va_list args)           \
    {                                                                                \
        (void)env; (void)cls; (void)args;                                            \
        log_call("CallNonvirtual" #NAME "Method", self, mid);                        \
        { const FakeRef* m = (const FakeRef*)mid;                                    \
          return DISPATCH(m ? m->owner : "?", m ? m->name : "?", self); }            \
    }                                                                                \
    static CTYPE JNICALL jni_CallNonvirtual##NAME##Method(                           \
        JNIEnv env, jobject self, jclass cls, jmethodID mid, ...)                    \
    {                                                                                \
        va_list ap; va_start(ap, mid);                                               \
        CTYPE r = jni_CallNonvirtual##NAME##MethodV(env, self, cls, mid, ap);        \
        va_end(ap); return r;                                                        \
    }                                                                                \
    static CTYPE JNICALL jni_CallNonvirtual##NAME##MethodA(                          \
        JNIEnv env, jobject self, jclass cls, jmethodID mid, const jvalue* a)        \
    {                                                                                \
        (void)env; (void)cls; (void)a;                                               \
        log_call("CallNonvirtual" #NAME "Method", self, mid);                        \
        { const FakeRef* m = (const FakeRef*)mid;                                    \
          return DISPATCH(m ? m->owner : "?", m ? m->name : "?", self); }            \
    }

DEFINE_NONVIRT_CALL(Boolean, jboolean, JNI_FALSE, prim_boolean)
DEFINE_NONVIRT_CALL(Byte,    jbyte,    0,         prim_zero_b)
DEFINE_NONVIRT_CALL(Char,    jchar,    0,         prim_zero_c)
DEFINE_NONVIRT_CALL(Short,   jshort,   0,         prim_zero_s)
DEFINE_NONVIRT_CALL(Int,     jint,     0,         prim_int)
DEFINE_NONVIRT_CALL(Long,    jlong,    0,         prim_long)
DEFINE_NONVIRT_CALL(Float,   jfloat,   0.0f,      prim_zero_f)
DEFINE_NONVIRT_CALL(Double,  jdouble,  0.0,       prim_zero_d)

static jobject JNICALL jni_CallNonvirtualObjectMethodV(JNIEnv env, jobject self,
                                                       jclass cls, jmethodID mid,
                                                       va_list args)
{
    (void)env; (void)cls;
    log_call("CallNonvirtualObjectMethod", self, mid);
    jobject a0 = NULL;
    if (sig_takes_args((const FakeRef*)mid)) a0 = va_arg(args, jobject);
    return dispatch_from_mid(mid, self, a0);
}
static jobject JNICALL jni_CallNonvirtualObjectMethod(JNIEnv env, jobject self,
                                                      jclass cls, jmethodID mid, ...)
{
    va_list ap; va_start(ap, mid);
    jobject r = jni_CallNonvirtualObjectMethodV(env, self, cls, mid, ap);
    va_end(ap); return r;
}
static jobject JNICALL jni_CallNonvirtualObjectMethodA(JNIEnv env, jobject self,
                                                       jclass cls, jmethodID mid,
                                                       const jvalue* a)
{
    (void)env; (void)cls;
    log_call("CallNonvirtualObjectMethod", self, mid);
    jobject a0 = (a && sig_takes_args((const FakeRef*)mid)) ? a[0].l : NULL;
    return dispatch_from_mid(mid, self, a0);
}

static void JNICALL jni_CallNonvirtualVoidMethodV(JNIEnv env, jobject self, jclass cls,
                                                  jmethodID mid, va_list args)
{
    (void)env; (void)cls; (void)args;
    log_call("CallNonvirtualVoidMethod", self, mid);
}
static void JNICALL jni_CallNonvirtualVoidMethod(JNIEnv env, jobject self, jclass cls,
                                                 jmethodID mid, ...)
{
    (void)env; (void)cls;
    log_call("CallNonvirtualVoidMethod", self, mid);
}
static void JNICALL jni_CallNonvirtualVoidMethodA(JNIEnv env, jobject self, jclass cls,
                                                  jmethodID mid, const jvalue* a)
{
    (void)env; (void)cls; (void)a;
    log_call("CallNonvirtualVoidMethod", self, mid);
}

/* --- fields --------------------------------------------------------------- */

static jfieldID JNICALL jni_GetFieldID(JNIEnv env, jclass cls, const char* name,
                                       const char* sig)
{
    (void)env;
    fake_jni_log(FAKE_JNI_LOG_INFO, "GetFieldID(%s#%s %s)", ref_name(cls),
                 name ? name : "?", sig ? sig : "?");
    return (jfieldID)field_ref(ref_name(cls), name, sig);
}
static jfieldID JNICALL jni_GetStaticFieldID(JNIEnv env, jclass cls, const char* name,
                                             const char* sig)
{
    (void)env;
    fake_jni_log(FAKE_JNI_LOG_INFO, "GetStaticFieldID(%s#%s %s)", ref_name(cls),
                 name ? name : "?", sig ? sig : "?");
    return (jfieldID)field_ref(ref_name(cls), name, sig);
}

static const char* field_value_string(const FakeRef* f)
{
    const FakeJniConfig* c = &g_ctx->cfg;
    const char* n = f && f->name ? f->name : "";
    if (!strcmp(n, "nativeLibraryDir")) return c->native_library_dir;
    if (!strcmp(n, "sourceDir") || !strcmp(n, "publicSourceDir")) return c->source_dir;
    if (!strcmp(n, "dataDir")) return c->files_dir;
    if (!strcmp(n, "packageName")) return c->package_name;
    return NULL;
}

static int field_is_string(const FakeRef* f)
{
    return f && f->sig && !strcmp(f->sig, "Ljava/lang/String;");
}

static jobject JNICALL jni_GetObjectField(JNIEnv env, jobject obj, jfieldID fid)
{
    (void)env;
    const FakeRef* f = (const FakeRef*)fid;
    const char* v = field_value_string(f);
    if (v == NULL && field_is_string(f)) {
        /* Unmodelled String field: return "" rather than NULL.  Unity
         * frequently calls strlen()/std::string on these without a null
         * check (seen for Build.MANUFACTURER during nativeRender). */
        v = "";
    }
    fake_jni_log(FAKE_JNI_LOG_INFO, "GetObjectField(%s#%s) -> %s", ref_name(obj),
                 f && f->name ? f->name : "?", v ? v : "null");
    return v ? (jobject)string_ref(v) : NULL;
}
static jboolean JNICALL jni_GetBooleanField(JNIEnv env, jobject o, jfieldID f)
{ (void)env; (void)o; (void)f; return JNI_FALSE; }
static jbyte JNICALL jni_GetByteField(JNIEnv env, jobject o, jfieldID f)
{ (void)env; (void)o; (void)f; return 0; }
static jchar JNICALL jni_GetCharField(JNIEnv env, jobject o, jfieldID f)
{ (void)env; (void)o; (void)f; return 0; }
static jshort JNICALL jni_GetShortField(JNIEnv env, jobject o, jfieldID f)
{ (void)env; (void)o; (void)f; return 0; }
static jint JNICALL jni_GetIntField(JNIEnv env, jobject o, jfieldID f)
{
    (void)env; (void)o;
    const FakeRef* fr = (const FakeRef*)f;
    if (fr && fr->owner && fr->name && strstr(fr->owner, "DisplayMetrics")) {
        typedef int32_t (*scaled_dims_fn)(int32_t*, int32_t*);
        static scaled_dims_fn fn;
        static int tried;
        if (!tried) {
            tried = 1;
            fn = (scaled_dims_fn)dlsym(RTLD_DEFAULT, "silksong_get_scaled_dims");
        }
        int32_t w = 0, h = 0;
        if (fn && fn(&w, &h) == 0) {
            if (!strcmp(fr->name, "widthPixels")) return (jint)w;
            if (!strcmp(fr->name, "heightPixels")) return (jint)h;
        }
    }
    return 0;
}
static jlong JNICALL jni_GetLongField(JNIEnv env, jobject o, jfieldID f)
{ (void)env; (void)o; (void)f; return 0; }
static jfloat JNICALL jni_GetFloatField(JNIEnv env, jobject o, jfieldID f)
{ (void)env; (void)o; (void)f; return 0.0f; }
static jdouble JNICALL jni_GetDoubleField(JNIEnv env, jobject o, jfieldID f)
{ (void)env; (void)o; (void)f; return 0.0; }

#define DEFINE_SET_FIELD(NAME, TYPE, ARG)                                            \
    static void JNICALL jni_Set##NAME##Field(JNIEnv env, jobject o, jfieldID f, ARG) \
    { (void)env; (void)o; (void)f; (void)v; }
DEFINE_SET_FIELD(Object, jobject, jobject v)
DEFINE_SET_FIELD(Boolean, jboolean, jboolean v)
DEFINE_SET_FIELD(Byte, jbyte, jbyte v)
DEFINE_SET_FIELD(Char, jchar, jchar v)
DEFINE_SET_FIELD(Short, jshort, jshort v)
DEFINE_SET_FIELD(Int, jint, jint v)
DEFINE_SET_FIELD(Long, jlong, jlong v)
DEFINE_SET_FIELD(Float, jfloat, jfloat v)
DEFINE_SET_FIELD(Double, jdouble, jdouble v)

#define DEFINE_STATIC_FIELD(NAME, TYPE, ARG, RET)                                    \
    static RET JNICALL jni_GetStatic##NAME##Field(JNIEnv env, jclass c, jfieldID f)  \
    { (void)env; (void)c; (void)f; return 0; }                                       \
    static void JNICALL jni_SetStatic##NAME##Field(JNIEnv env, jclass c, jfieldID f, \
                                                   ARG v)                            \
    { (void)env; (void)c; (void)f; (void)v; }

/* Static String fields are read without a null check by the engine (e.g.
 * android.os.Build.MANUFACTURER during nativeRender), so never return NULL
 * for a `Ljava/lang/String;` field. */
static jobject JNICALL jni_GetStaticObjectField(JNIEnv env, jclass cls, jfieldID fid)
{
    (void)env; (void)cls;
    const FakeRef* f = (const FakeRef*)fid;
    const char* n = f && f->name ? f->name : "";
    const char* v = NULL;
    if (!strcmp(n, "MANUFACTURER") || !strcmp(n, "BRAND")) v = "Huawei";
    else if (!strcmp(n, "MODEL") || !strcmp(n, "DEVICE") || !strcmp(n, "HARDWARE"))
        v = "MOR-M1";
    else if (!strcmp(n, "RELEASE")) v = "7.0.0";
    /* Context service names: getSystemService(<field>) switches on these
     * strings, so an empty string made every lookup fail. */
    else if (!strcmp(n, "MEDIA_ROUTER_SERVICE")) v = "media_router";
    else if (!strcmp(n, "DISPLAY_SERVICE")) v = "display";
    else if (!strcmp(n, "WINDOW_SERVICE")) v = "window";
    else if (!strcmp(n, "INPUT_SERVICE")) v = "input";
    else if (!strcmp(n, "AUDIO_SERVICE")) v = "audio";
    else if (!strcmp(n, "CONNECTIVITY_SERVICE")) v = "connectivity";
    else if (!strcmp(n, "WIFI_SERVICE")) v = "wifi";
    else if (!strcmp(n, "SENSOR_SERVICE")) v = "sensor";
    else if (!strcmp(n, "CAMERA_SERVICE")) v = "camera";
    else if (field_is_string(f)) v = "";
    fake_jni_log(FAKE_JNI_LOG_INFO, "GetStaticObjectField(%s#%s) -> %s",
                 f && f->owner ? f->owner : "?",
                 f && f->name ? f->name : "?", v ? v : "null");
    return v ? (jobject)string_ref(v) : NULL;
}
static void JNICALL jni_SetStaticObjectField(JNIEnv env, jclass cls, jfieldID fid,
                                             jobject val)
{
    (void)env; (void)cls; (void)fid; (void)val;
}

/* Owner match that treats '.' and '/' as equivalent (FindClass may pass
 * either the slashed or dotted form). */
static int jni_class_name_matches(const char* a, const char* b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        char ca = (*a == '.') ? '/' : *a;
        char cb = (*b == '.') ? '/' : *b;
        if (ca != cb) return 0;
        ++a; ++b;
    }
    return *a == '\0' && *b == '\0';
}

/* Build.VERSION.SDK_INT: 34 matches the bionic shim's ro.build.version.sdk.
 * MediaCodecInfo$CodecCapabilities color-format constants are read by
 * libunity's software video frame converter to identify decoder output
 * layout (docs/M4_VIDEO_DESIGN.md §2.6). */
static jint JNICALL jni_GetStaticIntField(JNIEnv env, jclass cls, jfieldID fid)
{
    (void)env; (void)cls;
    const FakeRef* f = (const FakeRef*)fid;
    int32_t v = 0;
    if (f && input_bridge_get_static_int_field(f->owner, f->name, &v))
        return (jint)v;
    if (f && f->name &&
        jni_class_name_matches(f->owner,
                               "android/media/MediaCodecInfo$CodecCapabilities")) {
        if (!strcmp(f->name, "COLOR_FormatYUV420Planar")) return 19;
        if (!strcmp(f->name, "COLOR_FormatYUV420SemiPlanar")) return 21;
        if (!strcmp(f->name, "COLOR_QCOM_FormatYUV420SemiPlanar")) return 0x7FA30C00;
    }
    if (f && f->name && !strcmp(f->name, "SDK_INT")) return 34;
    return 0;
}
static void JNICALL jni_SetStaticIntField(JNIEnv env, jclass cls, jfieldID fid,
                                          jint val)
{
    (void)env; (void)cls; (void)fid; (void)val;
}

DEFINE_STATIC_FIELD(Boolean, jboolean, jboolean, jboolean)
DEFINE_STATIC_FIELD(Byte, jbyte, jbyte, jbyte)
DEFINE_STATIC_FIELD(Char, jchar, jchar, jchar)
DEFINE_STATIC_FIELD(Short, jshort, jshort, jshort)
DEFINE_STATIC_FIELD(Long, jlong, jlong, jlong)
DEFINE_STATIC_FIELD(Float, jfloat, jfloat, jfloat)
DEFINE_STATIC_FIELD(Double, jdouble, jdouble, jdouble)

/* --- static calls --------------------------------------------------------- */

static jobject JNICALL jni_CallStaticObjectMethodV(JNIEnv env, jclass cls, jmethodID mid,
                                                   va_list args)
{
    (void)env;
    log_call("CallStaticObjectMethod", cls, mid);
    const FakeRef* m = (const FakeRef*)mid;
    jobject bridge_out = NULL;
    if (bridge_try_object(m, cls, args, &bridge_out)) return bridge_out;
    jobject a0 = NULL;
    if (sig_takes_args(m)) a0 = va_arg(args, jobject);
    return dispatch_from_mid(mid, cls, a0);
}
static jobject JNICALL jni_CallStaticObjectMethod(JNIEnv env, jclass cls, jmethodID mid,
                                                  ...)
{
    va_list ap; va_start(ap, mid);
    jobject r = jni_CallStaticObjectMethodV(env, cls, mid, ap);
    va_end(ap); return r;
}
static jobject JNICALL jni_CallStaticObjectMethodA(JNIEnv env, jclass cls, jmethodID mid,
                                                   const jvalue* a)
{
    (void)env;
    log_call("CallStaticObjectMethod", cls, mid);
    jobject a0 = (a && sig_takes_args((const FakeRef*)mid)) ? a[0].l : NULL;
    return dispatch_from_mid(mid, cls, a0);
}

#define DEFINE_STATIC_PRIM_CALL(NAME, CTYPE, DISPATCH)                               \
    static CTYPE JNICALL jni_CallStatic##NAME##MethodV(                              \
        JNIEnv env, jclass cls, jmethodID mid, va_list args)                         \
    {                                                                                \
        (void)env; (void)args;                                                       \
        log_call("CallStatic" #NAME "Method", cls, mid);                             \
        { const FakeRef* m = (const FakeRef*)mid;                                    \
          return DISPATCH(m ? m->owner : "?", m ? m->name : "?", cls); }             \
    }                                                                                \
    static CTYPE JNICALL jni_CallStatic##NAME##Method(                               \
        JNIEnv env, jclass cls, jmethodID mid, ...)                                  \
    {                                                                                \
        va_list ap; va_start(ap, mid);                                               \
        CTYPE r = jni_CallStatic##NAME##MethodV(env, cls, mid, ap);                  \
        va_end(ap); return r;                                                        \
    }                                                                                \
    static CTYPE JNICALL jni_CallStatic##NAME##MethodA(                              \
        JNIEnv env, jclass cls, jmethodID mid, const jvalue* a)                      \
    {                                                                                \
        (void)env; (void)a;                                                          \
        log_call("CallStatic" #NAME "Method", cls, mid);                             \
        { const FakeRef* m = (const FakeRef*)mid;                                    \
          return DISPATCH(m ? m->owner : "?", m ? m->name : "?", cls); }             \
    }

DEFINE_STATIC_PRIM_CALL(Byte,    jbyte,    prim_zero_b)
DEFINE_STATIC_PRIM_CALL(Char,    jchar,    prim_zero_c)
DEFINE_STATIC_PRIM_CALL(Short,   jshort,   prim_zero_s)
DEFINE_STATIC_PRIM_CALL(Double,  jdouble,  prim_zero_d)

static jint JNICALL jni_CallStaticIntMethodV(JNIEnv env, jclass cls, jmethodID mid,
                                             va_list args)
{
    (void)env;
    log_call("CallStaticIntMethod", cls, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->owner && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = input_bridge_decode_va_args(m->sig, args, av, 8);
        int32_t v = 0;
        if (argc >= 0 &&
            input_bridge_handle_jni_int(m->owner, m->name, m->sig, cls,
                                        av, argc, &v)) {
            return (jint)v;
        }
    }
    return prim_int(m ? m->owner : "?", m ? m->name : "?", cls);
}
static jint JNICALL jni_CallStaticIntMethod(JNIEnv env, jclass cls, jmethodID mid, ...)
{
    va_list ap; va_start(ap, mid);
    jint r = jni_CallStaticIntMethodV(env, cls, mid, ap);
    va_end(ap); return r;
}
static jint JNICALL jni_CallStaticIntMethodA(JNIEnv env, jclass cls, jmethodID mid,
                                             const jvalue* a)
{
    (void)env; (void)a;
    log_call("CallStaticIntMethod", cls, mid);
    const FakeRef* m = (const FakeRef*)mid;
    return prim_int(m ? m->owner : "?", m ? m->name : "?", cls);
}

static jlong JNICALL jni_CallStaticLongMethodV(JNIEnv env, jclass cls, jmethodID mid,
                                               va_list args)
{
    (void)env;
    log_call("CallStaticLongMethod", cls, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->owner && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = input_bridge_decode_va_args(m->sig, args, av, 8);
        int64_t v = 0;
        if (argc >= 0 &&
            input_bridge_handle_jni_long(m->owner, m->name, m->sig, cls,
                                         av, argc, &v)) {
            return (jlong)v;
        }
    }
    return prim_long(m ? m->owner : "?", m ? m->name : "?", cls);
}
static jlong JNICALL jni_CallStaticLongMethod(JNIEnv env, jclass cls, jmethodID mid, ...)
{
    va_list ap; va_start(ap, mid);
    jlong r = jni_CallStaticLongMethodV(env, cls, mid, ap);
    va_end(ap); return r;
}
static jlong JNICALL jni_CallStaticLongMethodA(JNIEnv env, jclass cls, jmethodID mid,
                                               const jvalue* a)
{
    (void)env; (void)a;
    log_call("CallStaticLongMethod", cls, mid);
    const FakeRef* m = (const FakeRef*)mid;
    return prim_long(m ? m->owner : "?", m ? m->name : "?", cls);
}

static jfloat JNICALL jni_CallStaticFloatMethodV(JNIEnv env, jclass cls, jmethodID mid,
                                                 va_list args)
{
    (void)env;
    log_call("CallStaticFloatMethod", cls, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->owner && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = input_bridge_decode_va_args(m->sig, args, av, 8);
        float v = 0.0f;
        if (argc >= 0 &&
            input_bridge_handle_jni_float(m->owner, m->name, m->sig, cls,
                                          av, argc, &v)) {
            return (jfloat)v;
        }
    }
    return prim_zero_f(m ? m->owner : "?", m ? m->name : "?", cls);
}
static jfloat JNICALL jni_CallStaticFloatMethod(JNIEnv env, jclass cls, jmethodID mid, ...)
{
    va_list ap; va_start(ap, mid);
    jfloat r = jni_CallStaticFloatMethodV(env, cls, mid, ap);
    va_end(ap); return r;
}
static jfloat JNICALL jni_CallStaticFloatMethodA(JNIEnv env, jclass cls, jmethodID mid,
                                                 const jvalue* a)
{
    (void)env; (void)a;
    log_call("CallStaticFloatMethod", cls, mid);
    const FakeRef* m = (const FakeRef*)mid;
    return prim_zero_f(m ? m->owner : "?", m ? m->name : "?", cls);
}

static jboolean JNICALL jni_CallStaticBooleanMethodV(JNIEnv env, jclass cls,
                                                     jmethodID mid, va_list args)
{
    (void)env;
    log_call("CallStaticBooleanMethod", cls, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->owner && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = input_bridge_decode_va_args(m->sig, args, av, 8);
        bool v = false;
        if (argc >= 0 &&
            input_bridge_handle_jni_boolean(m->owner, m->name, m->sig, cls,
                                            av, argc, &v)) {
            return v ? JNI_TRUE : JNI_FALSE;
        }
    }
    jobject a0 = NULL;
    if (sig_takes_args(m)) a0 = va_arg(args, jobject);
    return dispatch_boolean_call_arg(m ? m->owner : "?", m ? m->name : "?", cls, a0);
}
static jboolean JNICALL jni_CallStaticBooleanMethod(JNIEnv env, jclass cls,
                                                    jmethodID mid, ...)
{
    va_list ap; va_start(ap, mid);
    jboolean r = jni_CallStaticBooleanMethodV(env, cls, mid, ap);
    va_end(ap); return r;
}
static jboolean JNICALL jni_CallStaticBooleanMethodA(JNIEnv env, jclass cls,
                                                     jmethodID mid, const jvalue* a)
{
    (void)env; (void)a;
    log_call("CallStaticBooleanMethod", cls, mid);
    const FakeRef* m = (const FakeRef*)mid;
    jobject a0 = (a && sig_takes_args(m)) ? a[0].l : NULL;
    return dispatch_boolean_call_arg(m ? m->owner : "?", m ? m->name : "?", cls, a0);
}

static int class_name_eq_dotslash(const char* a, const char* b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        char ca = (*a == '.') ? '/' : *a;
        char cb = (*b == '.') ? '/' : *b;
        if (ca != cb) return 0;
        ++a; ++b;
    }
    return *a == '\0' && *b == '\0';
}

static void dispatch_static_void_call(const char* owner, const char* name,
                                      const input_bridge_jvalue* av, int argc)
{
    if (class_name_eq_dotslash(owner, "android/os/Process") && name &&
        !strcmp(name, "setThreadPriority")) {
        int tid = 0;
        int pri = 0;
        if (argc >= 2) { tid = av[0].i; pri = av[1].i; }
        else if (argc == 1) { pri = av[0].i; }
        int nice = pri;
        if (nice < -20) nice = -20;
        if (nice > 19) nice = 19;
        errno = 0;
        int rc = setpriority(PRIO_PROCESS, (id_t)tid, nice);
        if (rc != 0) {
            static int logged_errno = 0;
            int e = errno;
            if (logged_errno != e) {
                logged_errno = e;
                fake_jni_log(FAKE_JNI_LOG_WARN,
                             "Process.setThreadPriority(tid=%d pri=%d) nice=%d "
                             "failed rc=%d errno=%d", tid, pri, nice, rc, e);
            }
        } else {
            fake_jni_log(FAKE_JNI_LOG_INFO,
                         "Process.setThreadPriority(tid=%d pri=%d) -> nice=%d ok",
                         tid, pri, nice);
        }
    }
}

static void JNICALL jni_CallStaticVoidMethodV(JNIEnv env, jclass cls, jmethodID mid,
                                              va_list args)
{
    (void)env;
    log_call("CallStaticVoidMethod", cls, mid);
    const FakeRef* m = (const FakeRef*)mid;
    if (m && m->owner && m->name && m->sig) {
        input_bridge_jvalue av[8];
        int argc = input_bridge_decode_va_args(m->sig, args, av, 8);
        if (argc >= 0 &&
            input_bridge_handle_jni_void(m->owner, m->name, m->sig, cls,
                                         av, argc)) {
            return;
        }
        if (argc >= 0) dispatch_static_void_call(m->owner, m->name, av, argc);
    }
}
static void JNICALL jni_CallStaticVoidMethod(JNIEnv env, jclass cls, jmethodID mid, ...)
{
    va_list ap; va_start(ap, mid);
    jni_CallStaticVoidMethodV(env, cls, mid, ap);
    va_end(ap);
}
static void JNICALL jni_CallStaticVoidMethodA(JNIEnv env, jclass cls, jmethodID mid,
                                              const jvalue* a)
{
    (void)env; (void)a;
    log_call("CallStaticVoidMethod", cls, mid);
}

/* --- strings -------------------------------------------------------------- */

static jstring JNICALL jni_NewString(JNIEnv env, const jchar* u, jsize len)
{
    (void)env;
    char* tmp = (char*)malloc((size_t)len + 1);
    if (!tmp) return NULL;
    for (jsize i = 0; i < len; ++i) tmp[i] = (char)(u[i] & 0x7f);
    tmp[len] = '\0';
    jstring s = (jstring)string_ref(tmp);
    free(tmp);
    return s;
}
static jsize JNICALL jni_GetStringLength(JNIEnv env, jstring str)
{
    (void)env;
    const char* t = ref_text(str);
    return t ? (jsize)strlen(t) : 0;
}
static const jchar* JNICALL jni_GetStringChars(JNIEnv env, jstring str, jboolean* isCopy)
{
    (void)env;
    const char* t = ref_text(str);
    size_t n = t ? strlen(t) : 0;
    jchar* out = (jchar*)malloc((n + 1) * sizeof(jchar));
    if (!out) return NULL;
    for (size_t i = 0; i < n; ++i) out[i] = (jchar)(unsigned char)t[i];
    out[n] = 0;
    if (isCopy) *isCopy = JNI_TRUE;
    return out;
}
static void JNICALL jni_ReleaseStringChars(JNIEnv env, jstring str, const jchar* chars)
{
    (void)env; (void)str; free((void*)chars);
}
static jstring JNICALL jni_NewStringUTF(JNIEnv env, const char* utf)
{
    (void)env;
    fake_jni_log(FAKE_JNI_LOG_DEBUG, "NewStringUTF(\"%s\")", utf ? utf : "null");
    return (jstring)string_ref(utf);
}
static jsize JNICALL jni_GetStringUTFLength(JNIEnv env, jstring str)
{
    (void)env;
    const char* t = ref_text(str);
    return t ? (jsize)strlen(t) : 0;
}
static const char* JNICALL jni_GetStringUTFChars(JNIEnv env, jstring str, jboolean* isCopy)
{
    (void)env;
    if (isCopy) *isCopy = JNI_FALSE;
    return ref_text(str);
}
static void JNICALL jni_ReleaseStringUTFChars(JNIEnv env, jstring str, const char* chars)
{
    (void)env; (void)str; (void)chars;
}
static void JNICALL jni_GetStringRegion(JNIEnv env, jstring str, jsize start, jsize len,
                                        jchar* buf)
{
    (void)env;
    const char* t = ref_text(str);
    if (!t || !buf) return;
    for (jsize i = 0; i < len && t[start + i]; ++i)
        buf[i] = (jchar)(unsigned char)t[start + i];
}
static void JNICALL jni_GetStringUTFRegion(JNIEnv env, jstring str, jsize start,
                                           jsize len, char* buf)
{
    (void)env;
    const char* t = ref_text(str);
    if (!t || !buf) return;
    size_t n = strlen(t);
    if ((size_t)start > n) return;
    size_t avail = n - (size_t)start;
    if (avail > (size_t)len) avail = (size_t)len;
    memcpy(buf, t + start, avail);
}

/* --- arrays --------------------------------------------------------------- */

static jarray array_new(jsize len, size_t elem)
{
    FakeRef* r = ref_new(REF_ARRAY);
    if (!r) return NULL;
    r->value = len;
    r->aux = calloc((size_t)(len > 0 ? len : 1), elem);
    return (jarray)r;
}

static jsize JNICALL jni_GetArrayLength(JNIEnv env, jarray array)
{
    (void)env;
    return (jsize)((const FakeRef*)array ? ((const FakeRef*)array)->value : 0);
}

static jobjectArray JNICALL jni_NewObjectArray(JNIEnv env, jsize len, jclass cls,
                                               jobject init)
{
    (void)env; (void)cls;
    FakeRef* r = ref_new(REF_ARRAY);
    if (!r) return NULL;
    r->value = len;
    r->aux = calloc((size_t)(len > 0 ? len : 1), sizeof(jobject));
    for (jsize i = 0; i < len; ++i) ((jobject*)r->aux)[i] = init;
    return (jobjectArray)r;
}
static jobject JNICALL jni_GetObjectArrayElement(JNIEnv env, jobjectArray a, jsize i)
{
    (void)env;
    const FakeRef* r = (const FakeRef*)a;
    if (!r || !r->aux || i < 0 || i >= (jsize)r->value) return NULL;
    return ((jobject*)r->aux)[i];
}
static void JNICALL jni_SetObjectArrayElement(JNIEnv env, jobjectArray a, jsize i,
                                              jobject v)
{
    (void)env;
    FakeRef* r = (FakeRef*)a;
    if (!r || !r->aux || i < 0 || i >= (jsize)r->value) return;
    ((jobject*)r->aux)[i] = v;
}

static jbooleanArray JNICALL jni_NewBooleanArray(JNIEnv e, jsize n)
{ (void)e; return (jbooleanArray)array_new(n, sizeof(jboolean)); }
static jbyteArray JNICALL jni_NewByteArray(JNIEnv e, jsize n)
{ (void)e; return (jbyteArray)array_new(n, sizeof(jbyte)); }
static jcharArray JNICALL jni_NewCharArray(JNIEnv e, jsize n)
{ (void)e; return (jcharArray)array_new(n, sizeof(jchar)); }
static jshortArray JNICALL jni_NewShortArray(JNIEnv e, jsize n)
{ (void)e; return (jshortArray)array_new(n, sizeof(jshort)); }
static jintArray JNICALL jni_NewIntArray(JNIEnv e, jsize n)
{ (void)e; return (jintArray)array_new(n, sizeof(jint)); }
static jlongArray JNICALL jni_NewLongArray(JNIEnv e, jsize n)
{ (void)e; return (jlongArray)array_new(n, sizeof(jlong)); }
static jfloatArray JNICALL jni_NewFloatArray(JNIEnv e, jsize n)
{ (void)e; return (jfloatArray)array_new(n, sizeof(jfloat)); }
static jdoubleArray JNICALL jni_NewDoubleArray(JNIEnv e, jsize n)
{ (void)e; return (jdoubleArray)array_new(n, sizeof(jdouble)); }

#define DEFINE_ARRAY_ELEMS(NAME, CTYPE)                                              \
    static CTYPE* JNICALL jni_Get##NAME##ArrayElements(JNIEnv e, jarray a,            \
                                                       jboolean* isCopy)             \
    { (void)e; if (isCopy) *isCopy = JNI_FALSE;                                       \
      return (CTYPE*)(((FakeRef*)a) ? ((FakeRef*)a)->aux : NULL); }                   \
    static void JNICALL jni_Release##NAME##ArrayElements(JNIEnv e, jarray a,          \
                                                         CTYPE* p, jint mode)         \
    { (void)e; (void)a; (void)p; (void)mode; }

DEFINE_ARRAY_ELEMS(Boolean, jboolean)
DEFINE_ARRAY_ELEMS(Byte, jbyte)
DEFINE_ARRAY_ELEMS(Char, jchar)
DEFINE_ARRAY_ELEMS(Short, jshort)
DEFINE_ARRAY_ELEMS(Int, jint)
DEFINE_ARRAY_ELEMS(Long, jlong)
DEFINE_ARRAY_ELEMS(Float, jfloat)
DEFINE_ARRAY_ELEMS(Double, jdouble)

#define DEFINE_ARRAY_REGION(NAME, CTYPE)                                              \
    static void JNICALL jni_Get##NAME##ArrayRegion(JNIEnv e, jarray a, jsize start,   \
                                                   jsize len, CTYPE* buf)             \
    { (void)e; const FakeRef* r = (const FakeRef*)a;                                  \
      if (!r || !r->aux || !buf || start < 0 || len < 0) return;                      \
      if ((jlong)start + len > r->value) return;                                      \
      memcpy(buf, (CTYPE*)r->aux + start, (size_t)len * sizeof(CTYPE)); }             \
    static void JNICALL jni_Set##NAME##ArrayRegion(JNIEnv e, jarray a, jsize start,   \
                                                   jsize len, const CTYPE* buf)       \
    { (void)e; FakeRef* r = (FakeRef*)a;                                              \
      if (!r || !r->aux || !buf || start < 0 || len < 0) return;                      \
      if ((jlong)start + len > r->value) return;                                      \
      memcpy((CTYPE*)r->aux + start, buf, (size_t)len * sizeof(CTYPE)); }

DEFINE_ARRAY_REGION(Boolean, jboolean)
DEFINE_ARRAY_REGION(Byte, jbyte)
DEFINE_ARRAY_REGION(Char, jchar)
DEFINE_ARRAY_REGION(Short, jshort)
DEFINE_ARRAY_REGION(Int, jint)
DEFINE_ARRAY_REGION(Long, jlong)
DEFINE_ARRAY_REGION(Float, jfloat)
DEFINE_ARRAY_REGION(Double, jdouble)

static void* JNICALL jni_GetPrimitiveArrayCritical(JNIEnv e, jarray a, jboolean* isCopy)
{ (void)e; if (isCopy) *isCopy = JNI_FALSE; return ((FakeRef*)a) ? ((FakeRef*)a)->aux : NULL; }
static void JNICALL jni_ReleasePrimitiveArrayCritical(JNIEnv e, jarray a, void* p,
                                                      jint mode)
{ (void)e; (void)a; (void)p; (void)mode; }

static const jchar* JNICALL jni_GetStringCritical(JNIEnv e, jstring s, jboolean* isCopy)
{ return jni_GetStringChars(e, s, isCopy); }
static void JNICALL jni_ReleaseStringCritical(JNIEnv e, jstring s, const jchar* c)
{ jni_ReleaseStringChars(e, s, c); }

/* --- registration / monitors / VM ---------------------------------------- */

static jint JNICALL jni_RegisterNatives(JNIEnv env, jclass cls,
                                        const JNINativeMethod* methods, jint n)
{
    (void)env;
    const char* owner = ref_name(cls);
    fake_jni_log(FAKE_JNI_LOG_INFO, "RegisterNatives(%s, %d method%s)", owner, n,
                 n == 1 ? "" : "s");
    if (g_ctx) {
        g_ctx->registered_classes += 1;
        g_ctx->registered_methods += n;
    }
    for (jint i = 0; i < n; ++i) {
        fake_jni_log(FAKE_JNI_LOG_INFO, "  [%2d] %-42s %-46s fn=%p", i,
                     methods[i].name ? methods[i].name : "?",
                     methods[i].signature ? methods[i].signature : "?",
                     methods[i].fnPtr);
        if (!g_ctx) continue;
        FakeNative* e = (FakeNative*)calloc(1, sizeof(FakeNative));
        if (!e) continue;
        e->owner = dupstr(owner);
        e->name = dupstr(methods[i].name);
        e->sig = dupstr(methods[i].signature);
        e->fn = methods[i].fnPtr;
        e->next = g_ctx->natives;
        g_ctx->natives = e;
    }
    return JNI_OK;
}
static jint JNICALL jni_UnregisterNatives(JNIEnv env, jclass cls)
{
    (void)env;
    fake_jni_log(FAKE_JNI_LOG_INFO, "UnregisterNatives(%s)", ref_name(cls));
    return JNI_OK;
}

static jint JNICALL jni_MonitorEnter(JNIEnv env, jobject o) { (void)env; (void)o; return 0; }
static jint JNICALL jni_MonitorExit(JNIEnv env, jobject o) { (void)env; (void)o; return 0; }

static jint JNICALL jni_GetJavaVM(JNIEnv env, JavaVM* vm)
{
    (void)env;
    if (vm) *vm = (JavaVM)&g_ctx->vm;
    return JNI_OK;
}

/* --- weak refs, buffers, misc -------------------------------------------- */

static jweak JNICALL jni_NewWeakGlobalRef(JNIEnv env, jobject o) { (void)env; return o; }
static void JNICALL jni_DeleteWeakGlobalRef(JNIEnv env, jweak o) { (void)env; (void)o; }
static jboolean JNICALL jni_ExceptionCheck(JNIEnv env) { (void)env; return JNI_FALSE; }

static jobject JNICALL jni_NewDirectByteBuffer(JNIEnv env, void* address, jlong capacity)
{
    (void)env;
    FakeRef* r = ref_new(REF_OBJECT);
    if (!r) return NULL;
    r->name = dupstr("java/nio/ByteBuffer");
    r->aux = address;
    r->value = capacity;
    return (jobject)r;
}
static void* JNICALL jni_GetDirectBufferAddress(JNIEnv env, jobject buf)
{
    (void)env;
    return ((FakeRef*)buf) ? ((FakeRef*)buf)->aux : NULL;
}
static jlong JNICALL jni_GetDirectBufferCapacity(JNIEnv env, jobject buf)
{
    (void)env;
    return ((FakeRef*)buf) ? ((FakeRef*)buf)->value : -1;
}

static jobjectRefType JNICALL jni_GetObjectRefType(JNIEnv env, jobject o)
{
    (void)env;
    return o ? JNI_GLOBAL_REF_TYPE : 0;
}

static jobject JNICALL jni_GetModule(JNIEnv env, jclass cls)
{
    (void)env; (void)cls;
    fake_jni_log(FAKE_JNI_LOG_WARN, "GetModule not supported");
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* JavaVM implementation                                                      */
/* ------------------------------------------------------------------------- */

static jint JNICALL jvm_DestroyJavaVM(JavaVM vm) { (void)vm; return JNI_OK; }

static jint JNICALL jvm_AttachCurrentThread(JavaVM vm, void** penv, void* args)
{
    (void)args;
    if (penv) *penv = (void*)&g_ctx->env;
    if (g_ctx && !g_ctx->attach_logged) {
        g_ctx->attach_logged = 1;
        fake_jni_log(FAKE_JNI_LOG_INFO, "JavaVM.AttachCurrentThread -> fake JNIEnv %p",
                     (void*)&g_ctx->env);
    }
    (void)vm;
    return JNI_OK;
}
static jint JNICALL jvm_DetachCurrentThread(JavaVM vm) { (void)vm; return JNI_OK; }
static jint JNICALL jvm_GetEnv(JavaVM vm, void** penv, jint version)
{
    (void)vm; (void)version;
    if (penv) *penv = (void*)&g_ctx->env;
    return JNI_OK;
}
static jint JNICALL jvm_AttachCurrentThreadAsDaemon(JavaVM vm, void** penv, void* args)
{
    return jvm_AttachCurrentThread(vm, penv, args);
}

/* ------------------------------------------------------------------------- */
/* Table assembly                                                             */
/* ------------------------------------------------------------------------- */

static void JNICALL jni_unimplemented(void)
{
    fake_jni_log(FAKE_JNI_LOG_WARN,
                 "UNIMPLEMENTED JNI slot called (table slot has no specific stub)");
}

static struct JNINativeInterface_ g_jni_table;
static struct JNIInvokeInterface_ g_vm_table;

/*
 * ABI guards.  These are the offsets libunity.so actually uses, read from its
 * disassembly (see docs/UNITY_BOOT_AND_VULKAN.md §3.2):
 *   FindClass         @ [env+48]    JNIEnv index 6
 *   GetMethodID       @ [env+264]   index 33
 *   GetStaticMethodID @ [env+904]   index 113
 *   RegisterNatives   @ [env+1720]  index 215
 *   GetObjectClass    @ [env+248]   index 31
 *   AttachCurrentThread @ [vm+32]   JavaVM index 4
 * If any of these fail to compile, the table order is wrong and every JNI
 * call from the engine would go through the wrong slot.
 */
_Static_assert(offsetof(struct JNINativeInterface_, FindClass) == 48,
               "JNIEnv.FindClass must be at offset 48");
_Static_assert(offsetof(struct JNINativeInterface_, GetObjectClass) == 248,
               "JNIEnv.GetObjectClass must be at offset 248");
_Static_assert(offsetof(struct JNINativeInterface_, GetMethodID) == 264,
               "JNIEnv.GetMethodID must be at offset 264");
_Static_assert(offsetof(struct JNINativeInterface_, GetStaticMethodID) == 904,
               "JNIEnv.GetStaticMethodID must be at offset 904");
_Static_assert(offsetof(struct JNINativeInterface_, RegisterNatives) == 1720,
               "JNIEnv.RegisterNatives must be at offset 1720");
_Static_assert(offsetof(struct JNINativeInterface_, GetJavaVM) == 1752,
               "JNIEnv.GetJavaVM must be at offset 1752");
_Static_assert(offsetof(struct JNIInvokeInterface_, AttachCurrentThread) == 32,
               "JavaVM.AttachCurrentThread must be at offset 32");

static void fill_unimplemented(void)
{
    void** p = (void**)&g_jni_table;
    size_t n = sizeof(g_jni_table) / sizeof(void*);
    for (size_t i = 0; i < n; ++i) p[i] = (void*)jni_unimplemented;
}

static void build_tables(void)
{
    fill_unimplemented();

    g_jni_table.GetVersion = jni_GetVersion;
    g_jni_table.DefineClass = jni_DefineClass;
    g_jni_table.FindClass = jni_FindClass;
    g_jni_table.FromReflectedMethod = jni_FromReflectedMethod;
    g_jni_table.FromReflectedField = jni_FromReflectedField;
    g_jni_table.ToReflectedMethod = jni_ToReflectedMethod;
    g_jni_table.GetSuperclass = jni_GetSuperclass;
    g_jni_table.IsAssignableFrom = jni_IsAssignableFrom;
    g_jni_table.ToReflectedField = jni_ToReflectedField;

    g_jni_table.Throw = jni_Throw;
    g_jni_table.ThrowNew = jni_ThrowNew;
    g_jni_table.ExceptionOccurred = jni_ExceptionOccurred;
    g_jni_table.ExceptionDescribe = jni_ExceptionDescribe;
    g_jni_table.ExceptionClear = jni_ExceptionClear;
    g_jni_table.FatalError = jni_FatalError;

    g_jni_table.PushLocalFrame = jni_PushLocalFrame;
    g_jni_table.PopLocalFrame = jni_PopLocalFrame;

    g_jni_table.NewGlobalRef = jni_NewGlobalRef;
    g_jni_table.DeleteGlobalRef = jni_DeleteGlobalRef;
    g_jni_table.DeleteLocalRef = jni_DeleteLocalRef;
    g_jni_table.IsSameObject = jni_IsSameObject;
    g_jni_table.NewLocalRef = jni_NewLocalRef;
    g_jni_table.EnsureLocalCapacity = jni_EnsureLocalCapacity;

    g_jni_table.AllocObject = jni_AllocObject;
    g_jni_table.NewObject = jni_NewObject;
    g_jni_table.NewObjectV = jni_NewObjectV;
    g_jni_table.NewObjectA = jni_NewObjectA;

    g_jni_table.GetObjectClass = jni_GetObjectClass;
    g_jni_table.IsInstanceOf = jni_IsInstanceOf;

    g_jni_table.GetMethodID = jni_GetMethodID;
    g_jni_table.GetStaticMethodID = jni_GetStaticMethodID;

    g_jni_table.CallObjectMethod = jni_CallObjectMethod;
    g_jni_table.CallObjectMethodV = jni_CallObjectMethodV;
    g_jni_table.CallObjectMethodA = jni_CallObjectMethodA;

#define ASSIGN_PRIM(NAME)                                                            \
    g_jni_table.Call##NAME##Method = jni_Call##NAME##Method;                         \
    g_jni_table.Call##NAME##MethodV = jni_Call##NAME##MethodV;                       \
    g_jni_table.Call##NAME##MethodA = jni_Call##NAME##MethodA;                       \
    g_jni_table.CallNonvirtual##NAME##Method = jni_CallNonvirtual##NAME##Method;     \
    g_jni_table.CallNonvirtual##NAME##MethodV = jni_CallNonvirtual##NAME##MethodV;   \
    g_jni_table.CallNonvirtual##NAME##MethodA = jni_CallNonvirtual##NAME##MethodA;   \
    g_jni_table.CallStatic##NAME##Method = jni_CallStatic##NAME##Method;             \
    g_jni_table.CallStatic##NAME##MethodV = jni_CallStatic##NAME##MethodV;           \
    g_jni_table.CallStatic##NAME##MethodA = jni_CallStatic##NAME##MethodA;

    ASSIGN_PRIM(Boolean)
    ASSIGN_PRIM(Byte)
    ASSIGN_PRIM(Char)
    ASSIGN_PRIM(Short)
    ASSIGN_PRIM(Int)
    ASSIGN_PRIM(Long)
    ASSIGN_PRIM(Float)
    ASSIGN_PRIM(Double)

    g_jni_table.CallVoidMethod = jni_CallVoidMethod;
    g_jni_table.CallVoidMethodV = jni_CallVoidMethodV;
    g_jni_table.CallVoidMethodA = jni_CallVoidMethodA;
    g_jni_table.CallNonvirtualVoidMethod = jni_CallNonvirtualVoidMethod;
    g_jni_table.CallNonvirtualVoidMethodV = jni_CallNonvirtualVoidMethodV;
    g_jni_table.CallNonvirtualVoidMethodA = jni_CallNonvirtualVoidMethodA;
    g_jni_table.CallStaticVoidMethod = jni_CallStaticVoidMethod;
    g_jni_table.CallStaticVoidMethodV = jni_CallStaticVoidMethodV;
    g_jni_table.CallStaticVoidMethodA = jni_CallStaticVoidMethodA;

    g_jni_table.CallNonvirtualObjectMethod = jni_CallNonvirtualObjectMethod;
    g_jni_table.CallNonvirtualObjectMethodV = jni_CallNonvirtualObjectMethodV;
    g_jni_table.CallNonvirtualObjectMethodA = jni_CallNonvirtualObjectMethodA;
    g_jni_table.CallStaticObjectMethod = jni_CallStaticObjectMethod;
    g_jni_table.CallStaticObjectMethodV = jni_CallStaticObjectMethodV;
    g_jni_table.CallStaticObjectMethodA = jni_CallStaticObjectMethodA;

    g_jni_table.GetFieldID = jni_GetFieldID;
    g_jni_table.GetStaticFieldID = jni_GetStaticFieldID;

    g_jni_table.GetObjectField = jni_GetObjectField;
    g_jni_table.GetBooleanField = jni_GetBooleanField;
    g_jni_table.GetByteField = jni_GetByteField;
    g_jni_table.GetCharField = jni_GetCharField;
    g_jni_table.GetShortField = jni_GetShortField;
    g_jni_table.GetIntField = jni_GetIntField;
    g_jni_table.GetLongField = jni_GetLongField;
    g_jni_table.GetFloatField = jni_GetFloatField;
    g_jni_table.GetDoubleField = jni_GetDoubleField;

    g_jni_table.SetObjectField = jni_SetObjectField;
    g_jni_table.SetBooleanField = jni_SetBooleanField;
    g_jni_table.SetByteField = jni_SetByteField;
    g_jni_table.SetCharField = jni_SetCharField;
    g_jni_table.SetShortField = jni_SetShortField;
    g_jni_table.SetIntField = jni_SetIntField;
    g_jni_table.SetLongField = jni_SetLongField;
    g_jni_table.SetFloatField = jni_SetFloatField;
    g_jni_table.SetDoubleField = jni_SetDoubleField;

    g_jni_table.GetStaticObjectField = jni_GetStaticObjectField;
    g_jni_table.GetStaticBooleanField = jni_GetStaticBooleanField;
    g_jni_table.GetStaticByteField = jni_GetStaticByteField;
    g_jni_table.GetStaticCharField = jni_GetStaticCharField;
    g_jni_table.GetStaticShortField = jni_GetStaticShortField;
    g_jni_table.GetStaticIntField = jni_GetStaticIntField;
    g_jni_table.GetStaticLongField = jni_GetStaticLongField;
    g_jni_table.GetStaticFloatField = jni_GetStaticFloatField;
    g_jni_table.GetStaticDoubleField = jni_GetStaticDoubleField;

    g_jni_table.SetStaticObjectField = jni_SetStaticObjectField;
    g_jni_table.SetStaticBooleanField = jni_SetStaticBooleanField;
    g_jni_table.SetStaticByteField = jni_SetStaticByteField;
    g_jni_table.SetStaticCharField = jni_SetStaticCharField;
    g_jni_table.SetStaticShortField = jni_SetStaticShortField;
    g_jni_table.SetStaticIntField = jni_SetStaticIntField;
    g_jni_table.SetStaticLongField = jni_SetStaticLongField;
    g_jni_table.SetStaticFloatField = jni_SetStaticFloatField;
    g_jni_table.SetStaticDoubleField = jni_SetStaticDoubleField;

    g_jni_table.NewString = jni_NewString;
    g_jni_table.GetStringLength = jni_GetStringLength;
    g_jni_table.GetStringChars = jni_GetStringChars;
    g_jni_table.ReleaseStringChars = jni_ReleaseStringChars;
    g_jni_table.NewStringUTF = jni_NewStringUTF;
    g_jni_table.GetStringUTFLength = jni_GetStringUTFLength;
    g_jni_table.GetStringUTFChars = jni_GetStringUTFChars;
    g_jni_table.ReleaseStringUTFChars = jni_ReleaseStringUTFChars;
    g_jni_table.GetStringRegion = jni_GetStringRegion;
    g_jni_table.GetStringUTFRegion = jni_GetStringUTFRegion;

    g_jni_table.GetArrayLength = jni_GetArrayLength;
    g_jni_table.NewObjectArray = jni_NewObjectArray;
    g_jni_table.GetObjectArrayElement = jni_GetObjectArrayElement;
    g_jni_table.SetObjectArrayElement = jni_SetObjectArrayElement;

    g_jni_table.NewBooleanArray = jni_NewBooleanArray;
    g_jni_table.NewByteArray = jni_NewByteArray;
    g_jni_table.NewCharArray = jni_NewCharArray;
    g_jni_table.NewShortArray = jni_NewShortArray;
    g_jni_table.NewIntArray = jni_NewIntArray;
    g_jni_table.NewLongArray = jni_NewLongArray;
    g_jni_table.NewFloatArray = jni_NewFloatArray;
    g_jni_table.NewDoubleArray = jni_NewDoubleArray;

#define ASSIGN_ARRAY(NAME)                                                           \
    g_jni_table.Get##NAME##ArrayElements = jni_Get##NAME##ArrayElements;             \
    g_jni_table.Release##NAME##ArrayElements = jni_Release##NAME##ArrayElements;     \
    g_jni_table.Get##NAME##ArrayRegion = jni_Get##NAME##ArrayRegion;                 \
    g_jni_table.Set##NAME##ArrayRegion = jni_Set##NAME##ArrayRegion;

    ASSIGN_ARRAY(Boolean)
    ASSIGN_ARRAY(Byte)
    ASSIGN_ARRAY(Char)
    ASSIGN_ARRAY(Short)
    ASSIGN_ARRAY(Int)
    ASSIGN_ARRAY(Long)
    ASSIGN_ARRAY(Float)
    ASSIGN_ARRAY(Double)

    g_jni_table.GetPrimitiveArrayCritical = jni_GetPrimitiveArrayCritical;
    g_jni_table.ReleasePrimitiveArrayCritical = jni_ReleasePrimitiveArrayCritical;
    g_jni_table.GetStringCritical = jni_GetStringCritical;
    g_jni_table.ReleaseStringCritical = jni_ReleaseStringCritical;

    g_jni_table.RegisterNatives = jni_RegisterNatives;
    g_jni_table.UnregisterNatives = jni_UnregisterNatives;
    g_jni_table.MonitorEnter = jni_MonitorEnter;
    g_jni_table.MonitorExit = jni_MonitorExit;
    g_jni_table.GetJavaVM = jni_GetJavaVM;

    g_jni_table.NewWeakGlobalRef = jni_NewWeakGlobalRef;
    g_jni_table.DeleteWeakGlobalRef = jni_DeleteWeakGlobalRef;
    g_jni_table.ExceptionCheck = jni_ExceptionCheck;

    g_jni_table.NewDirectByteBuffer = jni_NewDirectByteBuffer;
    g_jni_table.GetDirectBufferAddress = jni_GetDirectBufferAddress;
    g_jni_table.GetDirectBufferCapacity = jni_GetDirectBufferCapacity;

    g_jni_table.GetObjectRefType = jni_GetObjectRefType;
    g_jni_table.GetModule = jni_GetModule;

    g_vm_table.DestroyJavaVM = jvm_DestroyJavaVM;
    g_vm_table.AttachCurrentThread = jvm_AttachCurrentThread;
    g_vm_table.DetachCurrentThread = jvm_DetachCurrentThread;
    g_vm_table.GetEnv = jvm_GetEnv;
    g_vm_table.AttachCurrentThreadAsDaemon = jvm_AttachCurrentThreadAsDaemon;
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                 */
/* ------------------------------------------------------------------------- */

static void copy_config(FakeJniConfig* dst, const FakeJniConfig* src)
{
    memset(dst, 0, sizeof(*dst));
    if (!src) return;
    dst->il2cpp_path = dupstr(src->il2cpp_path);
    dst->unity_path = dupstr(src->unity_path);
    dst->main_path = dupstr(src->main_path);
    dst->data_apk_path = dupstr(src->data_apk_path);
    dst->native_library_dir = dupstr(src->native_library_dir);
    dst->source_dir = dupstr(src->source_dir);
    dst->files_dir = dupstr(src->files_dir);
    dst->cache_dir = dupstr(src->cache_dir);
    dst->external_files_dir = dupstr(src->external_files_dir);
    dst->obb_dir = dupstr(src->obb_dir);
    dst->package_name = dupstr(src->package_name);
    dst->logger = src->logger;
}

FakeJniContext* fake_jni_create(const FakeJniConfig* cfg, JavaVM* out_vm, JNIEnv* out_env)
{
    if (g_ctx) fake_jni_destroy(g_ctx);

    FakeJniContext* ctx = (FakeJniContext*)calloc(1, sizeof(FakeJniContext));
    if (!ctx) return NULL;
    g_ctx = ctx;

    copy_config(&ctx->cfg, cfg);
    if (ctx->cfg.logger) g_logger = ctx->cfg.logger;
    else if (!g_logger) g_logger = NULL;

    build_tables();

    ctx->vm.functions = &g_vm_table;
    ctx->env.functions = &g_jni_table;

    ctx->class_loader = ref_new(REF_CLASSLOADER);
    if (ctx->class_loader) {
        ctx->class_loader->name = dupstr("java/lang/ClassLoader");
    }
    ctx->application_info = object_ref("android/content/pm/ApplicationInfo", NULL);
    ctx->assets = object_ref("android/content/res/AssetManager", NULL);
    ctx->package_manager = object_ref("android/content/pm/PackageManager", NULL);
    ctx->context = object_ref("android/app/Activity", NULL);

    /* Intern the classes the engine asks for before it has a classloader. */
    class_ref("java/lang/Class");
    class_ref("java/lang/ClassLoader");
    class_ref("java/lang/String");
    class_ref("com/unity3d/player/UnityPlayer");
    class_ref("com/unity3d/player/UnityPlayerForActivityOrService");
    class_ref("com/unity3d/player/UnityPlayerForGameActivity");

    fake_jni_log(FAKE_JNI_LOG_INFO, "fake JNI runtime ready (JNI 1.6)");
    if (out_vm) *out_vm = (JavaVM)&ctx->vm;
    if (out_env) *out_env = (JNIEnv)&ctx->env;
    return ctx;
}

void fake_jni_destroy(FakeJniContext* ctx)
{
    if (!ctx) return;
    /* The probe is short-lived; leaks are intentional and cheap.  If this ever
     * needs to run repeatedly, walk ctx->refs and free it properly. */
    if (g_ctx == ctx) g_ctx = NULL;
    free(ctx);
}

JavaVM fake_jni_vm(void) { return g_ctx ? (JavaVM)&g_ctx->vm : NULL; }
JNIEnv fake_jni_env(void) { return g_ctx ? (JNIEnv)&g_ctx->env : NULL; }

void* fake_jni_lookup_native(const char* class_name, const char* name,
                             const char* signature)
{
    if (!g_ctx || !name || !signature) return NULL;
    for (FakeNative* e = g_ctx->natives; e; e = e->next) {
        if (!e->name || strcmp(e->name, name) != 0) continue;
        if (!e->sig || strcmp(e->sig, signature) != 0) continue;
        if (class_name && (!e->owner || strcmp(e->owner, class_name) != 0)) continue;
        return e->fn;
    }
    return NULL;
}

void fake_jni_stats(int* out_classes, int* out_methods)
{
    if (out_classes) *out_classes = g_ctx ? g_ctx->registered_classes : 0;
    if (out_methods) *out_methods = g_ctx ? g_ctx->registered_methods : 0;
}

void fake_jni_set_config(const FakeJniConfig* cfg)
{
    if (!g_ctx) return;
    copy_config(&g_ctx->cfg, cfg);
    if (cfg && cfg->logger) g_logger = cfg->logger;
}

/* ------------------------------------------------------------------------- */
/* Surface bridge (for native/shim/android_shim.c)                            */
/* ------------------------------------------------------------------------- */

void fake_jni_set_surface(jobject surface_token, void* ohnativewindow)
{
    if (!g_ctx) return;
    g_ctx->last_surface = (FakeRef*)surface_token;
    g_ctx->last_surface_window = ohnativewindow;
    fake_jni_log(FAKE_JNI_LOG_INFO, "surface token %p -> OHNativeWindow %p",
                 (void*)surface_token, ohnativewindow);
}

void* fake_jni_get_surface_window(jobject surface_token)
{
    if (!g_ctx) return NULL;
    if (surface_token && g_ctx->last_surface &&
        (FakeRef*)surface_token != g_ctx->last_surface) {
        fake_jni_log(FAKE_JNI_LOG_WARN,
                     "ANativeWindow_fromSurface: unknown surface token %p "
                     "(using latest %p)", (void*)surface_token,
                     (void*)g_ctx->last_surface);
    }
    return g_ctx->last_surface_window;
}

void* silksong_anative_window_from_surface(void* env, void* surface_token)
{
    (void)env;
    void* w = fake_jni_get_surface_window((jobject)surface_token);
    fake_jni_log(FAKE_JNI_LOG_INFO,
                 "ANativeWindow_fromSurface -> %p (OHNativeWindow passthrough)", w);
    return w;
}
