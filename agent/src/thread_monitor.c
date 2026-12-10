/*
 * JVMMonitor - Thread Monitor Implementation
 */
#include "jvmmon/thread_monitor.h"
#include "jvmmon/log.h"
#include "jvmmon/alarm_engine.h"
#include "jvmmon/protocol.h"
#include "jvmmon/cpu_sampler.h"
#include <string.h>

/* Cached java.lang.Thread class (global ref) and getId() method id */
static jclass             thread_class_global = NULL;
static volatile jmethodID thread_get_id = NULL;

jlong thread_monitor_java_thread_id(JNIEnv *env, jthread thread) {
    jmethodID mid;
    jlong id;

    if (env == NULL || thread == NULL) return 0;
    mid = thread_get_id;
    if (mid == NULL) {
        jclass cls = (*env)->FindClass(env, "java/lang/Thread");
        if (cls == NULL) {
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
            return 0;
        }
        mid = (*env)->GetMethodID(env, cls, "getId", "()J");
        if (mid == NULL) {
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
            (*env)->DeleteLocalRef(env, cls);
            return 0;
        }
        /* Benign race: concurrent initializers resolve the same method id;
         * the global ref keeps the class (and the id) valid. */
        if (thread_class_global == NULL) {
            thread_class_global = (jclass)(*env)->NewGlobalRef(env, cls);
        }
        (*env)->DeleteLocalRef(env, cls);
        thread_get_id = mid;
    }

    id = (*env)->CallLongMethod(env, thread, mid);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        return 0;
    }
    return id;
}

static void send_thread_event(thread_monitor_t *tm, int event_type,
                               jlong thread_id, const char *name, int state, int daemon) {
    uint8_t payload[512];
    int off = 0;
    uint16_t name_len = (name != NULL) ? (uint16_t)strlen(name) : 0;
    if (name_len > 255) name_len = 255;

    off += protocol_encode_u64(payload + off, jvmmon_time_millis());
    off += protocol_encode_u8(payload + off, (uint8_t)event_type);
    off += protocol_encode_u64(payload + off, (uint64_t)thread_id);
    off += protocol_encode_string(payload + off, name, name_len);
    off += protocol_encode_i32(payload + off, state);
    off += protocol_encode_u8(payload + off, (uint8_t)(daemon ? 1 : 0));

    uint8_t msg_type = (event_type == THREAD_EVENT_SNAPSHOT)
        ? JVMMON_MSG_THREAD_SNAPSHOT : JVMMON_MSG_THREAD_EVENT;

    agent_send_message(msg_type, payload, (uint32_t)off);
}

#ifndef _WIN32
/* JNIEnv* -> Java thread id map for the SIGPROF sampler (threads that started
 * before the agent, e.g. late attach, have no ThreadStart event and therefore
 * no thread-local id). The VM keeps its native thread pointer in a long field of
 * java.lang.Thread, and the thread's JNIEnv lives at a fixed offset from it:
 *   - HotSpot: Thread.eetop = JavaThread*, JNIEnv embedded at a small positive offset
 *   - OpenJ9:  Thread.threadRef = J9VMThread*, which is the JNIEnv itself (offset 0)
 * The field and offset are measured once on this (attached) thread. VMs with no
 * usable field skip the map: samples of those threads then carry thread id 0. */
static jfieldID g_eetop_fid = NULL;
static intptr_t g_env_offset = 0;
static int      g_eetop_state = 0;   /* 0 = not probed, 1 = usable, -1 = unsupported */

static const char *const g_native_thread_fields[] = { "eetop", "threadRef" };

static int eetop_probe(thread_monitor_t *tm, JNIEnv *env) {
    jvmtiEnv *jvmti = tm->agent->jvmti;
    jclass cls;
    jthread self = NULL;
    size_t i;

    if (g_eetop_state != 0) return g_eetop_state;
    g_eetop_state = -1;

    cls = (*env)->FindClass(env, "java/lang/Thread");
    if (cls == NULL) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        return g_eetop_state;
    }
    if ((*jvmti)->GetCurrentThread(jvmti, &self) != JVMTI_ERROR_NONE || self == NULL) {
        (*env)->DeleteLocalRef(env, cls);
        return g_eetop_state;
    }
    for (i = 0; i < sizeof(g_native_thread_fields) / sizeof(g_native_thread_fields[0]); i++) {
        jfieldID fid = (*env)->GetFieldID(env, cls, g_native_thread_fields[i], "J");
        if (fid == NULL || (*env)->ExceptionCheck(env)) {
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
            continue;
        }
        {
            jlong native_ptr = (*env)->GetLongField(env, self, fid);
            intptr_t off = (intptr_t)env - (intptr_t)native_ptr;
            if (native_ptr != 0 && off >= 0 && off < 65536) {
                g_eetop_fid = fid;
                g_env_offset = off;
                g_eetop_state = 1;
                LOG_DEBUG("Thread monitor: Thread.%s usable, JNIEnv offset = %d",
                          g_native_thread_fields[i], (int)off);
                break;
            }
        }
    }
    if (g_eetop_state != 1) {
        LOG_INFO("Thread monitor: no native thread field in java.lang.Thread (eetop/threadRef), "
                 "CPU samples of threads started before the agent carry thread id 0");
    }
    (*env)->DeleteLocalRef(env, self);
    (*env)->DeleteLocalRef(env, cls);
    return g_eetop_state;
}
#endif

static void collect_thread_snapshot(thread_monitor_t *tm) {
    jvmmon_agent_t *agent = tm->agent;
    jvmtiEnv *jvmti = agent->jvmti;
    JNIEnv *env;
    jthread *threads = NULL;
    jint count = 0;
    jvmtiError err;
    int blocked_count = 0;
    int i;

    /* Get JNIEnv for local frame management */
    if ((*agent->jvm)->GetEnv(agent->jvm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) return;

    /* Push local frame to prevent ref table overflow */
    if ((*env)->PushLocalFrame(env, 32) != 0) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        return;
    }

    err = (*jvmti)->GetAllThreads(jvmti, &count, &threads);
    if (err != JVMTI_ERROR_NONE || threads == NULL) {
        (*env)->PopLocalFrame(env, NULL);
        return;
    }

#ifndef _WIN32
    uintptr_t *map_envs = NULL;
    int64_t *map_ids = NULL;
    int map_n = 0;
    if (count > 0 && eetop_probe(tm, env) == 1) {
        map_envs = (uintptr_t *)jvmmon_alloc((size_t)count * sizeof(uintptr_t));
        map_ids = (int64_t *)jvmmon_alloc((size_t)count * sizeof(int64_t));
    }
#endif

    for (i = 0; i < count; i++) {
        jvmtiThreadInfo tinfo;
        jint state = 0;

        memset(&tinfo, 0, sizeof(tinfo));
        err = (*jvmti)->GetThreadInfo(jvmti, threads[i], &tinfo);
        if (err != JVMTI_ERROR_NONE) continue;

        (*jvmti)->GetThreadState(jvmti, threads[i], &state);

        /* Map JVMTI state to simplified state */
        int simple_state = 0;
        if (state & JVMTI_THREAD_STATE_TERMINATED) simple_state = 5;
        else if (state & JVMTI_THREAD_STATE_BLOCKED_ON_MONITOR_ENTER) { simple_state = 2; blocked_count++; }
        else if (state & JVMTI_THREAD_STATE_WAITING) {
            if (state & JVMTI_THREAD_STATE_WAITING_WITH_TIMEOUT) simple_state = 4;
            else simple_state = 3;
        }
        else if (state & JVMTI_THREAD_STATE_RUNNABLE) simple_state = 1;

        jlong java_id = thread_monitor_java_thread_id(env, threads[i]);
        send_thread_event(tm, THREAD_EVENT_SNAPSHOT, java_id,
                          tinfo.name, simple_state, tinfo.is_daemon);

#ifndef _WIN32
        if (map_envs != NULL && map_ids != NULL && java_id != 0) {
            jlong eetop = (*env)->GetLongField(env, threads[i], g_eetop_fid);
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
            else if (eetop != 0) {
                map_envs[map_n] = (uintptr_t)((intptr_t)eetop + g_env_offset);
                map_ids[map_n] = (int64_t)java_id;
                map_n++;
            }
        }
#endif

        if (tinfo.name != NULL) {
            (*jvmti)->Deallocate(jvmti, (unsigned char *)tinfo.name);
        }
        /* Clean up JNI local refs from GetThreadInfo to prevent ref table overflow */
        if (tinfo.thread_group != NULL) {
            (*env)->DeleteLocalRef(env, tinfo.thread_group);
        }
        if (tinfo.context_class_loader != NULL) {
            (*env)->DeleteLocalRef(env, tinfo.context_class_loader);
        }
    }

    (*jvmti)->Deallocate(jvmti, (unsigned char *)threads);
    (*env)->PopLocalFrame(env, NULL);

#ifndef _WIN32
    if (map_envs != NULL && map_ids != NULL) {
        cpu_sampler_update_env_map(map_envs, map_ids, map_n);
    }
    if (map_envs) jvmmon_free(map_envs);
    if (map_ids) jvmmon_free(map_ids);
#endif

    /* Feed alarm engine with blocked thread count */
    if (agent->alarm_engine && count > 0) {
        double blocked_pct = (double)blocked_count / (double)count * 100.0;
        alarm_engine_update(agent->alarm_engine, ALARM_TYPE_THREAD_BLOCKED, blocked_pct);
    }
}

static void *poll_thread_fn(void *arg) {
    thread_monitor_t *tm = (thread_monitor_t *)arg;
    JNIEnv *env;

    /* Attach this native thread to the JVM (required for JVMTI calls) */
    if (agent_attach_thread("JVMMonitor-Threads", &env) != 0) {
        LOG_ERROR("Thread monitor: failed to attach to JVM");
        return NULL;
    }

    while (jvmmon_atomic_load(&tm->running)) {
        if (!jvmmon_atomic_load(&tm->agent->running)) break;
        collect_thread_snapshot(tm);
        jvmmon_sleep_while(&tm->running, tm->interval_ms);
    }

    (*tm->agent->jvm)->DetachCurrentThread(tm->agent->jvm);
    return NULL;
}

thread_monitor_t *thread_monitor_create(jvmmon_agent_t *agent, int interval_ms) {
    thread_monitor_t *tm = (thread_monitor_t *)jvmmon_calloc(1, sizeof(thread_monitor_t));
    if (tm == NULL) return NULL;
    tm->agent = agent;
    tm->interval_ms = interval_ms > 0 ? interval_ms : 1000;
    tm->running = 0;
    return tm;
}

int thread_monitor_start(thread_monitor_t *tm) {
    jvmmon_atomic_store(&tm->running, 1);
    return jvmmon_thread_create(&tm->poll_thread, poll_thread_fn, tm);
}

void thread_monitor_stop(thread_monitor_t *tm) {
    jvmmon_atomic_store(&tm->running, 0);
    jvmmon_thread_join(&tm->poll_thread);
}

void thread_monitor_destroy(thread_monitor_t *tm) {
    if (tm != NULL) jvmmon_free(tm);
}

jlong thread_monitor_on_thread_start(thread_monitor_t *tm, JNIEnv *jni, jthread thread) {
    jvmtiThreadInfo tinfo;
    jlong id = thread_monitor_java_thread_id(jni, thread);
    memset(&tinfo, 0, sizeof(tinfo));
    (*tm->agent->jvmti)->GetThreadInfo(tm->agent->jvmti, thread, &tinfo);
    send_thread_event(tm, THREAD_EVENT_START, id, tinfo.name, 0, tinfo.is_daemon);
    if (tinfo.name) (*tm->agent->jvmti)->Deallocate(tm->agent->jvmti, (unsigned char *)tinfo.name);
    if (tinfo.thread_group) (*jni)->DeleteLocalRef(jni, tinfo.thread_group);
    if (tinfo.context_class_loader) (*jni)->DeleteLocalRef(jni, tinfo.context_class_loader);
    return id;
}

void thread_monitor_on_thread_end(thread_monitor_t *tm, JNIEnv *jni, jthread thread) {
    jvmtiThreadInfo tinfo;
    memset(&tinfo, 0, sizeof(tinfo));
    (*tm->agent->jvmti)->GetThreadInfo(tm->agent->jvmti, thread, &tinfo);
    send_thread_event(tm, THREAD_EVENT_END, thread_monitor_java_thread_id(jni, thread),
                      tinfo.name, 5, tinfo.is_daemon);
    if (tinfo.name) (*tm->agent->jvmti)->Deallocate(tm->agent->jvmti, (unsigned char *)tinfo.name);
    if (tinfo.thread_group) (*jni)->DeleteLocalRef(jni, tinfo.thread_group);
    if (tinfo.context_class_loader) (*jni)->DeleteLocalRef(jni, tinfo.context_class_loader);
}
