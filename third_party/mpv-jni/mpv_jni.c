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
 * 构建：scripts/build_mpv_jni.sh（需 NDK + 模块 prefix 的 mpv 头/库）。
 * GPL 未裁决前只作本地调试模块，不对外分发。
 */
#include <jni.h>
#include <pthread.h>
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
static jclass g_native_cls;
static jmethodID g_dispatch_event;
static jmethodID g_dispatch_property;

static JNIEnv *attach_env(int *attached) {
    JNIEnv *env = NULL;
    *attached = 0;
    if ((*g_vm)->GetEnv(g_vm, (void **) &env, JNI_VERSION_1_6) == JNI_EDETACHED) {
        if ((*g_vm)->AttachCurrentThread(g_vm, &env, NULL) == 0) *attached = 1;
        else return NULL;
    }
    return env;
}

static void detach_env(int attached) {
    if (attached) (*g_vm)->DetachCurrentThread(g_vm);
}

static void *event_loop(void *unused) {
    (void) unused;
    while (g_event_running && g_mpv) {
        mpv_event *event = mpv_wait_event(g_mpv, 1.0);
        if (!event || event->event_id == MPV_EVENT_NONE) continue;
        long data = 0;
        const char *text = NULL;
        if (event->event_id == MPV_EVENT_END_FILE && event->data) {
            mpv_event_end_file *ef = (mpv_event_end_file *) event->data;
            data = ef->reason;
            if (ef->error < 0) text = mpv_error_string(ef->error);
        } else if (event->event_id == MPV_EVENT_LOG_MESSAGE && event->data) {
            mpv_event_log_message *lm = (mpv_event_log_message *) event->data;
            text = lm->text;
        }
        int attached;
        JNIEnv *env = attach_env(&attached);
        if (!env) continue;
        if (event->event_id == MPV_EVENT_PROPERTY_CHANGE && event->data) {
            mpv_event_property *prop = (mpv_event_property *) event->data;
            if (prop->format == MPV_FORMAT_STRING && prop->data) {
                jstring name = (*env)->NewStringUTF(env, prop->name);
                jstring value = (*env)->NewStringUTF(env, *(char **) prop->data);
                (*env)->CallStaticVoidMethod(env, g_native_cls, g_dispatch_property, name, value);
                (*env)->DeleteLocalRef(env, name);
                (*env)->DeleteLocalRef(env, value);
            }
        } else {
            jstring jtext = text ? (*env)->NewStringUTF(env, text) : NULL;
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
    g_vm = vm;
    JNIEnv *env = NULL;
    if ((*vm)->GetEnv(vm, (void **) &env, JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
    jclass cls = (*env)->FindClass(env, "com/fongmi/android/tv/player/engine/MpvNative");
    if (!cls) { (*env)->ExceptionClear(env); return JNI_ERR; }
    g_native_cls = (*env)->NewGlobalRef(env, cls);
    g_dispatch_event = (*env)->GetStaticMethodID(env, cls, "dispatchEvent", "(IJLjava/lang/String;)V");
    g_dispatch_property = (*env)->GetStaticMethodID(env, cls, "dispatchProperty",
                                                     "(Ljava/lang/String;Ljava/lang/String;)V");
    if (!g_dispatch_event || !g_dispatch_property) { (*env)->ExceptionClear(env); return JNI_ERR; }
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
    g_mpv = mpv_create();
    if (!g_mpv) return JNI_FALSE;
    const char *config = (*env)->GetStringUTFChars(env, config_dir, NULL);
    const char *cache = (*env)->GetStringUTFChars(env, cache_dir, NULL);
    mpv_set_option_string(g_mpv, "config-dir", config);
    mpv_set_option_string(g_mpv, "gpu-shader-cache-dir", cache);
    mpv_set_option_string(g_mpv, "vo", "gpu");
    mpv_set_option_string(g_mpv, "gpu-context", "android");
    mpv_set_option_string(g_mpv, "opengl-es", "yes");
    mpv_set_option_string(g_mpv, "ao", "audiotrack,opensles");
    mpv_set_option_string(g_mpv, "hwdec", "mediacodec-copy");
    mpv_set_option_string(g_mpv, "keep-open", "yes");
    mpv_set_option_string(g_mpv, "force-window", "yes");
    mpv_request_log_messages(g_mpv, "warn");
    (*env)->ReleaseStringUTFChars(env, config_dir, config);
    (*env)->ReleaseStringUTFChars(env, cache_dir, cache);
    if (mpv_initialize(g_mpv) < 0) {
        mpv_terminate_destroy(g_mpv);
        g_mpv = NULL;
        return JNI_FALSE;
    }
    g_event_running = 1;
    pthread_create(&g_event_thread, NULL, event_loop, NULL);
    LOGI("mpv created: %s", mpv_get_property_string(g_mpv, "mpv-version"));
    return JNI_TRUE;
}

JNIEXPORT void JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_destroy(JNIEnv *env, jclass cls) {
    (void) cls;
    if (!g_mpv) return;
    g_event_running = 0;
    mpv_wakeup(g_mpv);
    pthread_join(g_event_thread, NULL);
    if (g_surface) {
        mpv_set_property_string(g_mpv, "wid", "0");
        (*env)->DeleteGlobalRef(env, g_surface);
        g_surface = NULL;
    }
    mpv_terminate_destroy(g_mpv);
    g_mpv = NULL;
}

JNIEXPORT jint JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_command(JNIEnv *env, jclass cls,
                                                           jobjectArray args) {
    (void) cls;
    if (!g_mpv) return -1;
    jsize n = (*env)->GetArrayLength(env, args);
    const char **argv = calloc((size_t) n + 1, sizeof(char *));
    jstring *held = calloc((size_t) n, sizeof(jstring));
    for (jsize i = 0; i < n; i++) {
        held[i] = (jstring) (*env)->GetObjectArrayElement(env, args, i);
        argv[i] = (*env)->GetStringUTFChars(env, held[i], NULL);
    }
    int rc = mpv_command(g_mpv, argv);
    for (jsize i = 0; i < n; i++) {
        (*env)->ReleaseStringUTFChars(env, held[i], argv[i]);
        (*env)->DeleteLocalRef(env, held[i]);
    }
    free(argv);
    free(held);
    return rc;
}

JNIEXPORT jint JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_setOptionString(JNIEnv *env, jclass cls,
                                                                   jstring name, jstring value) {
    (void) cls;
    if (!g_mpv) return -1;
    const char *n = (*env)->GetStringUTFChars(env, name, NULL);
    const char *v = (*env)->GetStringUTFChars(env, value, NULL);
    int rc = mpv_set_option_string(g_mpv, n, v);
    (*env)->ReleaseStringUTFChars(env, name, n);
    (*env)->ReleaseStringUTFChars(env, value, v);
    return rc;
}

JNIEXPORT jint JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_setPropertyString(JNIEnv *env, jclass cls,
                                                                     jstring name, jstring value) {
    (void) cls;
    if (!g_mpv) return -1;
    const char *n = (*env)->GetStringUTFChars(env, name, NULL);
    const char *v = (*env)->GetStringUTFChars(env, value, NULL);
    int rc = mpv_set_property_string(g_mpv, n, v);
    (*env)->ReleaseStringUTFChars(env, name, n);
    (*env)->ReleaseStringUTFChars(env, value, v);
    return rc;
}

JNIEXPORT jint JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_setPropertyDouble(JNIEnv *env, jclass cls,
                                                                     jstring name, jdouble value) {
    (void) cls;
    if (!g_mpv) return -1;
    const char *n = (*env)->GetStringUTFChars(env, name, NULL);
    double v = value;
    int rc = mpv_set_property(g_mpv, n, MPV_FORMAT_DOUBLE, &v);
    (*env)->ReleaseStringUTFChars(env, name, n);
    return rc;
}

JNIEXPORT jint JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_setPropertyBoolean(JNIEnv *env, jclass cls,
                                                                      jstring name, jboolean value) {
    (void) cls;
    if (!g_mpv) return -1;
    const char *n = (*env)->GetStringUTFChars(env, name, NULL);
    int v = value ? 1 : 0;
    int rc = mpv_set_property(g_mpv, n, MPV_FORMAT_FLAG, &v);
    (*env)->ReleaseStringUTFChars(env, name, n);
    return rc;
}

JNIEXPORT jstring JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_getPropertyString(JNIEnv *env, jclass cls,
                                                                     jstring name) {
    (void) cls;
    if (!g_mpv) return NULL;
    const char *n = (*env)->GetStringUTFChars(env, name, NULL);
    char *v = mpv_get_property_string(g_mpv, n);
    (*env)->ReleaseStringUTFChars(env, name, n);
    if (!v) return NULL;
    jstring out = (*env)->NewStringUTF(env, v);
    mpv_free(v);
    return out;
}

JNIEXPORT jdouble JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_getPropertyDouble(JNIEnv *env, jclass cls,
                                                                     jstring name) {
    (void) cls;
    if (!g_mpv) return 0;
    const char *n = (*env)->GetStringUTFChars(env, name, NULL);
    double v = 0;
    mpv_get_property(g_mpv, n, MPV_FORMAT_DOUBLE, &v);
    (*env)->ReleaseStringUTFChars(env, name, n);
    return v;
}

JNIEXPORT void JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_observeProperty(JNIEnv *env, jclass cls,
                                                                   jstring name) {
    (void) cls;
    if (!g_mpv) return;
    const char *n = (*env)->GetStringUTFChars(env, name, NULL);
    mpv_observe_property(g_mpv, 0, n, MPV_FORMAT_STRING);
    (*env)->ReleaseStringUTFChars(env, name, n);
}

JNIEXPORT void JNICALL
Java_com_fongmi_android_tv_player_engine_MpvNative_attachSurface(JNIEnv *env, jclass cls,
                                                                 jobject surface) {
    (void) cls;
    if (!g_mpv || !surface) return;
    jobject old = g_surface;
    g_surface = (*env)->NewGlobalRef(env, surface);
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
    if (!g_mpv) return;
    int64_t wid = 0;
    mpv_set_property(g_mpv, "wid", MPV_FORMAT_INT64, &wid);
    if (g_surface) {
        (*env)->DeleteGlobalRef(env, g_surface);
        g_surface = NULL;
    }
}
