/*
 * MPV JNI 桥（自写，随按需模块分发，不进主包）。
 *
 * 形态学默影视/mpv-android 的 MPVLib：单 mpv 实例、事件线程转发
 * MPV_EVENT_* 与已观察属性到 Java MpvNative.dispatch*。
 * Surface 契约：wid 必须是 Java Surface 的 GlobalRef 强转 int64，
 * libmpv Android VO 内部经 av_jni_get_java_vm() 取 JVM 后
 * ANativeWindow_fromSurface；传 ANativeWindow* 会黑屏/崩溃。
 * 因此 create 时先 dlsym av_jni_set_java_vm 喂 JVM（FFmpeg 改名库
 * 符号名不变），attach 时 NewGlobalRef 后设 wid，detach 先清 wid
 * 再删 GlobalRef，成对持有/释放。
 *
 * 批D硬化：所有 JNI 入参查空；字符串走真 UTF-8（UTF-16<->UTF-8
 * 手工转换，不用 GetStringUTFChars/NewStringUTF 的 Modified UTF-8，
 * 补充平面字符如 emoji 在 URL/路径/标题里不再变 CESU-8 乱码，
 * mpv 回的非法 UTF-8 字节以 U+FFFD 替换不崩）；属性观察走注册表
 * 去重 + unobserveProperty 注销（旧模块无此符号时 Java 侧捕获
 * UnsatisfiedLinkError 回落 destroy 全注销）。
 *
 * 构建：scripts/build_mpv_jni.sh（需 NDK + 模块 prefix 的 mpv 头/库）。
 */
#include <jni.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dlfcn.h>
#include <android/log.h>
#include <mpv/client.h>

#define LOG_TAG "mpv-jni"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

static JavaVM *g_vm;
static mpv_handle *g_mpv;
static jobject g_surface; /* GlobalRef，wid 指向它 */
static pthread_t g_event_thread;
static volatile int g_event_running;
static int g_event_started;
static jclass g_native_cls;
static jmethodID g_dispatch_event;
static jmethodID g_dispatch_property;

/* ---- 真 UTF-8 转换（Modified UTF-8 会把补充平面字符拆成代理对
 * CESU-8，mpv/FFmpeg 按标准 UTF-8 解析即乱码/拒播） ---- */

/* jstring -> malloc 的标准 UTF-8（调用方 free）；空入参/OOM 返回 NULL。
 * 孤代理与内嵌 NUL 以 U+FFFD 替换，绝不产出截断的 C 字符串。 */
static char *jstring_to_utf8(JNIEnv *env, jstring str) {
    if (!env || !str) return NULL;
    jsize len = (*env)->GetStringLength(env, str);
    const jchar *chars = (*env)->GetStringChars(env, str, NULL);
    if (!chars) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        return NULL;
    }
    char *out = malloc((size_t) len * 3 + 1);
    if (!out) {
        (*env)->ReleaseStringChars(env, str, chars);
        return NULL;
    }
    size_t o = 0;
    for (jsize i = 0; i < len; i++) {
        uint32_t cp = chars[i];
        if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (i + 1 < len && chars[i + 1] >= 0xDC00 && chars[i + 1] <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (chars[i + 1] - 0xDC00);
                i++;
            } else cp = 0xFFFD;
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) cp = 0xFFFD;
        else if (cp == 0) cp = 0xFFFD;
        if (cp < 0x80) {
            out[o++] = (char) cp;
        } else if (cp < 0x800) {
            out[o++] = (char) (0xC0 | (cp >> 6));
            out[o++] = (char) (0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            out[o++] = (char) (0xE0 | (cp >> 12));
            out[o++] = (char) (0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char) (0x80 | (cp & 0x3F));
        } else {
            out[o++] = (char) (0xF0 | (cp >> 18));
            out[o++] = (char) (0x80 | ((cp >> 12) & 0x3F));
            out[o++] = (char) (0x80 | ((cp >> 6) & 0x3F));
            out[o++] = (char) (0x80 | (cp & 0x3F));
        }
    }
    out[o] = '\0';
    (*env)->ReleaseStringChars(env, str, chars);
    return out;
}

/* 标准 UTF-8 -> jstring；非法/超长/代理编码字节以 U+FFFD 替换逐字节
 * 推进，mpv 回的脏标题/日志不崩不截断。空入参返回 NULL。 */
static jstring utf8_to_jstring(JNIEnv *env, const char *str) {
    if (!env || !str) return NULL;
    size_t len = strlen(str);
    jchar *out = malloc((len + 1) * sizeof(jchar));
    if (!out) return NULL;
    size_t o = 0;
    size_t i = 0;
    while (i < len) {
        unsigned char c = (unsigned char) str[i];
        uint32_t cp;
        size_t need;
        if (c < 0x80) { cp = c; need = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; need = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; need = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; need = 4; }
        else { cp = 0xFFFD; need = 1; }
        if (need > 1) {
            int ok = i + need <= len;
            uint32_t v = cp;
            for (size_t k = 1; ok && k < need; k++) {
                unsigned char cc = (unsigned char) str[i + k];
                if ((cc & 0xC0) != 0x80) ok = 0;
                else v = (v << 6) | (cc & 0x3F);
            }
            /* 超长编码/代理/越界一律替换 */
            if (ok && ((need == 2 && v < 0x80) || (need == 3 && v < 0x800)
                       || (need == 4 && (v < 0x10000 || v > 0x10FFFF))
                       || (v >= 0xD800 && v <= 0xDFFF))) ok = 0;
            if (ok) { cp = v; i += need; }
            else { cp = 0xFFFD; i += 1; }
        } else i += 1;
        if (cp == 0) cp = 0xFFFD;
        if (cp < 0x10000) {
            out[o++] = (jchar) cp;
        } else {
            cp -= 0x10000;
            out[o++] = (jchar) (0xD800 + (cp >> 10));
            out[o++] = (jchar) (0xDC00 + (cp & 0x3FF));
        }
    }
    jstring result = (*env)->NewString(env, out, (jsize) o);
    free(out);
    if (!result && (*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    return result;
}

/* ---- 属性观察注册表：去重 + 按 userdata 注销 ----
 * mpv_unobserve_property 按 reply_userdata 整组注销，故每属性分配
 * 唯一 id；重复 observe 同名直接忽略（切集/重开不再叠加观察者）。 */
#define MAX_OBSERVED 32
static struct { char *name; uint64_t id; } g_observed[MAX_OBSERVED];
static int g_observed_count;
static uint64_t g_next_observe_id = 1;

static void clear_observed_registry(void) {
    for (int i = 0; i < g_observed_count; i++) free(g_observed[i].name);
    g_observed_count = 0;
}

static JNIEnv *attach_env(int *attached) {
    JNIEnv *env = NULL;
    *attached = 0;
    if (!g_vm) return NULL;
    if ((*g_vm)->GetEnv(g_vm, (void **) &env, JNI_VERSION_1_6) == JNI_EDETACHED) {
        if ((*g_vm)->AttachCurrentThread(g_vm, &env, NULL) == 0) *attached = 1;
        else return NULL;
    }
    return env;
}

static void detach_env(int attached) {
    if (attached && g_vm) (*g_vm)->DetachCurrentThread(g_vm);
}

static void *event_loop(void *unused) {
    (void) unused;
    while (g_event_running && g_mpv) {
        mpv_event *event = mpv_wait_event(g_mpv, 1.0);
        if (!event || event->event_id == MPV_EVENT_NONE) continue;
        long data = 0;
        const char *text = NULL;
        if (event->event_id == MPV_EVENT_START_FILE && event->data) {
            data = ((mpv_event_start_file *) event->data)->playlist_entry_id;
        } else if (event->event_id == MPV_EVENT_END_FILE && event->data) {
            mpv_event_end_file *ef = (mpv_event_end_file *) event->data;
            data = ef->reason;
            if (ef->error < 0) text = mpv_error_string(ef->error);
        } else if (event->event_id == MPV_EVENT_LOG_MESSAGE && event->data) {
            mpv_event_log_message *lm = (mpv_event_log_message *) event->data;
            text = lm->text;
        }
        if (!g_native_cls || !g_dispatch_event || !g_dispatch_property) {
            if (event->event_id == MPV_EVENT_SHUTDOWN) break;
            continue;
        }
        int attached;
        JNIEnv *env = attach_env(&attached);
        if (!env) continue;
        if (event->event_id == MPV_EVENT_PROPERTY_CHANGE && event->data) {
            mpv_event_property *prop = (mpv_event_property *) event->data;
            const char *value = (prop->format == MPV_FORMAT_STRING && prop->data)
                    ? *(char **) prop->data : NULL;
            if (prop->name && value) {
                jstring name = utf8_to_jstring(env, prop->name);
                jstring jvalue = utf8_to_jstring(env, value);
                if (name && jvalue) {
                    (*env)->CallStaticVoidMethod(env, g_native_cls,
                                                 g_dispatch_property, name, jvalue);
                }
                if (name) (*env)->DeleteLocalRef(env, name);
                if (jvalue) (*env)->DeleteLocalRef(env, jvalue);
            }
        } else {
            jstring jtext = text ? utf8_to_jstring(env, text) : NULL;
            (*env)->CallStaticVoidMethod(env, g_native_cls, g_dispatch_event,
                                         (jint) event->event_id, (jlong) data, jtext);
            if (jtext) (*env)->DeleteLocalRef(env, jtext);
        }
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        detach_env(attached);
        if (event->event_id == MPV_EVENT_SHUTDOWN) break;
    }
    return NULL;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void) reserved;
    if (!vm) return JNI_ERR;
    g_vm = vm;
    JNIEnv *env = NULL;
    if ((*vm)->GetEnv(vm, (void **) &env, JNI_VERSION_1_6) != JNI_OK || !env) return JNI_ERR;
    jclass cls = (*env)->FindClass(env, "com/fongmi/android/tv/player/engine/MpvNative");
    if (!cls) { (*env)->ExceptionClear(env); return JNI_ERR; }
    g_native_cls = (*env)->NewGlobalRef(env, cls);
    g_dispatch_event = (*env)->GetStaticMethodID(env, cls, "dispatchEvent", "(IJLjava/lang/String;)V");
    g_dispatch_property = (*env)->GetStaticMethodID(env, cls, "dispatchProperty",
                                                     "(Ljava/lang/String;Ljava/lang/String;)V");
    (*env)->DeleteLocalRef(env, cls);
    if (!g_native_cls || !g_dispatch_event || !g_dispatch_property) {
        (*env)->ExceptionClear(env);
        if (g_native_cls) (*env)->DeleteGlobalRef(env, g_native_cls);
        g_native_cls = NULL;
        g_dispatch_event = NULL;
        g_dispatch_property = NULL;
        return JNI_ERR;
    }
    /* FFmpeg 层需要 JVM 才能 ANativeWindow_fromSurface（见文件头契约） */
    typedef int (*set_vm_fn)(void *);
    set_vm_fn set_vm = (set_vm_fn) dlsym(RTLD_DEFAULT, "av_jni_set_java_vm");
    if (set_vm) set_vm(vm);
    else LOGE("av_jni_set_java_vm not found, surface VO may fail");
    return JNI_VERSION_1_6;
}

JNIEXPORT jboolean JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_create(JNIEnv *env, jclass cls,
                                                          jstring config_dir, jstring cache_dir) {
    (void) cls;
    if (g_mpv) return JNI_TRUE;
    if (!env || !config_dir || !cache_dir) return JNI_FALSE;
    char *config = jstring_to_utf8(env, config_dir);
    char *cache = jstring_to_utf8(env, cache_dir);
    if (!config || !cache) { free(config); free(cache); return JNI_FALSE; }
    g_mpv = mpv_create();
    if (!g_mpv) { free(config); free(cache); return JNI_FALSE; }
    mpv_set_option_string(g_mpv, "config-dir", config);
    mpv_set_option_string(g_mpv, "gpu-shader-cache-dir", cache);
    mpv_set_option_string(g_mpv, "vo", "gpu");
    mpv_set_option_string(g_mpv, "gpu-context", "android");
    /* 渲染档位 init 前定版：Java 在 create 前写 config-dir/render-options.txt，
       此处 mpv_initialize 前按白名单覆盖 vo/gpu-api/gpu-context/scale 等。
       文件缺失/非法行忽略，保持上面稳定档默认；不新增 JNI 符号，
       旧模块忽略该文件由 Java 运行期纠正。 */
    {
        char path[1024];
        snprintf(path, sizeof(path), "%s/render-options.txt", config);
        FILE *f = fopen(path, "r");
        if (f) {
            char line[256];
            while (fgets(line, sizeof(line), f)) {
                char *eq = strchr(line, '=');
                if (!eq) continue;
                *eq = '\0';
                char *value = eq + 1;
                value[strcspn(value, "\r\n")] = '\0';
                const char *keys[] = {"vo", "gpu-api", "gpu-context",
                                      "scale", "cscale", "dscale"};
                for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
                    if (strcmp(line, keys[i]) == 0 && value[0]) {
                        int rc = mpv_set_option_string(g_mpv, line, value);
                        LOGI("render option %s=%s rc=%d", line, value, rc);
                    }
                }
            }
            fclose(f);
        }
    }
    mpv_set_option_string(g_mpv, "opengl-es", "yes");
    mpv_set_option_string(g_mpv, "ao", "audiotrack,opensles");
    mpv_set_option_string(g_mpv, "hwdec", "mediacodec-copy");
    mpv_set_option_string(g_mpv, "keep-open", "yes");
    mpv_set_option_string(g_mpv, "force-window", "yes");
    mpv_request_log_messages(g_mpv, "warn");
    free(config);
    free(cache);
    if (mpv_initialize(g_mpv) < 0) {
        mpv_terminate_destroy(g_mpv);
        g_mpv = NULL;
        return JNI_FALSE;
    }
    g_event_running = 1;
    if (pthread_create(&g_event_thread, NULL, event_loop, NULL) != 0) {
        g_event_running = 0;
        mpv_terminate_destroy(g_mpv);
        g_mpv = NULL;
        LOGE("event thread create failed");
        return JNI_FALSE;
    }
    g_event_started = 1;
    char *version = mpv_get_property_string(g_mpv, "mpv-version");
    LOGI("mpv created: %s", version ? version : "unknown");
    if (version) mpv_free(version);
    return JNI_TRUE;
}

JNIEXPORT void JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_destroy(JNIEnv *env, jclass cls) {
    (void) cls;
    if (!g_mpv) { clear_observed_registry(); return; }
    /* 注销全部观察者再停事件线程，销毁后无属性回调残留 */
    for (int i = 0; i < g_observed_count; i++)
        mpv_unobserve_property(g_mpv, g_observed[i].id);
    clear_observed_registry();
    g_event_running = 0;
    mpv_wakeup(g_mpv);
    if (g_event_started) {
        pthread_join(g_event_thread, NULL);
        g_event_started = 0;
    }
    /* 先清 wid 并销毁 mpv（VO 线程随之停用 Surface），最后才删 GlobalRef */
    if (g_surface) {
        int64_t wid = 0;
        mpv_set_property(g_mpv, "wid", MPV_FORMAT_INT64, &wid);
    }
    mpv_terminate_destroy(g_mpv);
    g_mpv = NULL;
    if (g_surface && env) {
        (*env)->DeleteGlobalRef(env, g_surface);
        g_surface = NULL;
    }
}

JNIEXPORT jint JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_command(JNIEnv *env, jclass cls,
                                                           jobjectArray args) {
    (void) cls;
    if (!g_mpv || !env || !args) return -1;
    jsize n = (*env)->GetArrayLength(env, args);
    if (n <= 0) return -1;
    const char **argv = calloc((size_t) n + 1, sizeof(char *));
    jstring *held = calloc((size_t) n, sizeof(jstring));
    if (!argv || !held) { free(argv); free(held); return -1; }
    int bad = 0;
    for (jsize i = 0; i < n; i++) {
        held[i] = (jstring) (*env)->GetObjectArrayElement(env, args, i);
        if (!held[i]) { bad = 1; break; }
        argv[i] = jstring_to_utf8(env, held[i]);
        if (!argv[i]) { bad = 1; break; }
    }
    int rc = bad ? -1 : mpv_command(g_mpv, argv);
    for (jsize i = 0; i < n; i++) {
        free((void *) argv[i]);
        if (held[i]) (*env)->DeleteLocalRef(env, held[i]);
    }
    free(argv);
    free(held);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    return rc;
}

static jint set_string(JNIEnv *env, jstring name, jstring value, int is_option) {
    if (!g_mpv || !env || !name || !value) return -1;
    char *n = jstring_to_utf8(env, name);
    char *v = jstring_to_utf8(env, value);
    if (!n || !v) { free(n); free(v); return -1; }
    int rc = is_option ? mpv_set_option_string(g_mpv, n, v)
                       : mpv_set_property_string(g_mpv, n, v);
    free(n);
    free(v);
    return rc;
}

JNIEXPORT jint JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_setOptionString(JNIEnv *env, jclass cls,
                                                                   jstring name, jstring value) {
    (void) cls;
    return set_string(env, name, value, 1);
}

JNIEXPORT jint JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_setPropertyString(JNIEnv *env, jclass cls,
                                                                     jstring name, jstring value) {
    (void) cls;
    return set_string(env, name, value, 0);
}

JNIEXPORT jint JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_setPropertyDouble(JNIEnv *env, jclass cls,
                                                                     jstring name, jdouble value) {
    (void) cls;
    if (!g_mpv || !env || !name) return -1;
    char *n = jstring_to_utf8(env, name);
    if (!n) return -1;
    double v = value;
    int rc = mpv_set_property(g_mpv, n, MPV_FORMAT_DOUBLE, &v);
    free(n);
    return rc;
}

JNIEXPORT jint JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_setPropertyBoolean(JNIEnv *env, jclass cls,
                                                                      jstring name, jboolean value) {
    (void) cls;
    if (!g_mpv || !env || !name) return -1;
    char *n = jstring_to_utf8(env, name);
    if (!n) return -1;
    int v = value ? 1 : 0;
    int rc = mpv_set_property(g_mpv, n, MPV_FORMAT_FLAG, &v);
    free(n);
    return rc;
}

JNIEXPORT jstring JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_getPropertyString(JNIEnv *env, jclass cls,
                                                                     jstring name) {
    (void) cls;
    if (!g_mpv || !env || !name) return NULL;
    char *n = jstring_to_utf8(env, name);
    if (!n) return NULL;
    char *v = mpv_get_property_string(g_mpv, n);
    free(n);
    if (!v) return NULL;
    jstring out = utf8_to_jstring(env, v);
    mpv_free(v);
    return out;
}

JNIEXPORT jdouble JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_getPropertyDouble(JNIEnv *env, jclass cls,
                                                                     jstring name) {
    (void) cls;
    if (!g_mpv || !env || !name) return 0;
    char *n = jstring_to_utf8(env, name);
    if (!n) return 0;
    double v = 0;
    mpv_get_property(g_mpv, n, MPV_FORMAT_DOUBLE, &v);
    free(n);
    return v;
}

JNIEXPORT void JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_observeProperty(JNIEnv *env, jclass cls,
                                                                   jstring name) {
    (void) cls;
    if (!g_mpv || !env || !name) return;
    char *n = jstring_to_utf8(env, name);
    if (!n) return;
    for (int i = 0; i < g_observed_count; i++) {
        if (strcmp(g_observed[i].name, n) == 0) { free(n); return; } /* 去重 */
    }
    if (g_observed_count >= MAX_OBSERVED) {
        LOGE("observe registry full, skip %s", n);
        free(n);
        return;
    }
    uint64_t id = g_next_observe_id++;
    if (mpv_observe_property(g_mpv, id, n, MPV_FORMAT_STRING) < 0) {
        LOGE("observe %s failed", n);
        free(n);
        return;
    }
    g_observed[g_observed_count].name = n; /* 注册表接管 */
    g_observed[g_observed_count].id = id;
    g_observed_count++;
}

JNIEXPORT void JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_unobserveProperty(JNIEnv *env, jclass cls,
                                                                     jstring name) {
    (void) cls;
    if (!env || !name) return;
    char *n = jstring_to_utf8(env, name);
    if (!n) return;
    for (int i = 0; i < g_observed_count; i++) {
        if (strcmp(g_observed[i].name, n) == 0) {
            if (g_mpv) mpv_unobserve_property(g_mpv, g_observed[i].id);
            free(g_observed[i].name);
            g_observed[i] = g_observed[--g_observed_count];
            break;
        }
    }
    free(n);
}

JNIEXPORT void JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_attachSurface(JNIEnv *env, jclass cls,
                                                                 jobject surface) {
    (void) cls;
    if (!g_mpv || !env || !surface) return;
    jobject fresh = (*env)->NewGlobalRef(env, surface);
    if (!fresh) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        LOGE("attach surface global ref failed, keep old");
        return;
    }
    jobject old = g_surface;
    g_surface = fresh;
    int64_t wid = (int64_t) (intptr_t) g_surface;
    /* 先把 wid 改指向新引用，确认后再删旧引用，消除 use-after-free 窗口 */
    if (mpv_set_property(g_mpv, "wid", MPV_FORMAT_INT64, &wid) < 0 && old) {
        int64_t old_wid = (int64_t) (intptr_t) old;
        mpv_set_property(g_mpv, "wid", MPV_FORMAT_INT64, &old_wid);
        (*env)->DeleteGlobalRef(env, g_surface);
        g_surface = old;
        return;
    }
    if (old) (*env)->DeleteGlobalRef(env, old);
}

JNIEXPORT void JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_detachSurface(JNIEnv *env, jclass cls) {
    (void) cls;
    if (!g_mpv || !env) return;
    /* Java 侧已 force-window=no + vo=null 关停 VO；此处清 wid 并回读确认
     * 为 0 后才删 GlobalRef，确认失败宁可漏引用也不留 use-after-free。 */
    int64_t wid = 0;
    int rc = mpv_set_property(g_mpv, "wid", MPV_FORMAT_INT64, &wid);
    int64_t confirm = -1;
    int confirm_rc = mpv_get_property(g_mpv, "wid", MPV_FORMAT_INT64, &confirm);
    if (rc < 0 || confirm_rc < 0 || confirm != 0) {
        LOGE("detach wid unconfirmed rc=%d confirm_rc=%d confirm=%lld, keep surface ref",
             rc, confirm_rc, (long long) confirm);
        return;
    }
    if (g_surface) {
        (*env)->DeleteGlobalRef(env, g_surface);
        g_surface = NULL;
    }
}
