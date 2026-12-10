/*
 * JVMMonitor Agent v1.3.0 - Production Entry Point
 * Agent_OnLoad / Agent_OnAttach / Agent_OnUnload
 *
 * Features:
 * - JVMTI-based profiling and monitoring
 * - Lock-free ring buffer for data transport
 * - TCP server for collector connections
 * - Crash handler for automatic diagnostic dump
 * - Progressive module system (levels 0-3)
 * - Network monitoring, lock tracking, CPU profiling
 *
 * Supported JVM: Java 1.6+
 * Platforms: Linux, Windows
 */
#include "jvmmon/agent.h"
#include "jvmmon/log.h"
#include "jvmmon/cpu_sampler.h"
#include "jvmmon/gc_listener.h"
#include "jvmmon/thread_monitor.h"
#include "jvmmon/memory_monitor.h"
#include "jvmmon/class_analyzer.h"
#include "jvmmon/alarm_engine.h"
#include "jvmmon/module_registry.h"
#include "jvmmon/jmx_reader.h"
#include "jvmmon/exception_tracker.h"
#include "jvmmon/os_metrics.h"
#include "jvmmon/jit_tracker.h"
#include "jvmmon/class_histo.h"
#include "jvmmon/finalizer_tracker.h"
#include "jvmmon/safepoint_tracker.h"
#include "jvmmon/native_mem.h"
#include "jvmmon/gc_detail.h"
#include "jvmmon/thread_cpu.h"
#include "jvmmon/classloader_tracker.h"
#include "jvmmon/string_table.h"
#include "jvmmon/network_monitor.h"
#include "jvmmon/lock_monitor.h"
#include "jvmmon/crash_handler.h"
#include "jvmmon/method_cache.h"
#include <string.h>

#define JVMMON_VERSION_STRING "1.3.0"

static jvmmon_agent_t g_agent;

jvmmon_agent_t *agent_get(void) {
    return &g_agent;
}

/* ── Message sending via ring buffer ────────────────── */

/* The ring buffer is single-producer, but messages come from many threads
 * (module poll threads, JVMTI callbacks, the recv thread, the SIGPROF handler).
 * Producers are serialized by this CAS spinlock. It is async-signal-safe
 * (no pthread mutex); signal handlers must use agent_send_message_try(),
 * which never spins. The lock is held only for the copy into the ring slot. */
static volatile int32_t g_send_lock = 0;

/* Agent stop sequence state: 0 = running, 1 = stopping, 2 = stopped */
static volatile int32_t g_stop_state = 0;

static int push_locked(const uint8_t *buf, uint32_t payload_len) {
    int rc = -1;
    /* Re-check under the lock: VMDeath clears g_agent.ring under the lock */
    if (jvmmon_atomic_load(&g_agent.running) && g_agent.ring != NULL) {
        rc = ring_buffer_push(g_agent.ring, buf,
                              (uint16_t)(JVMMON_HEADER_SIZE + payload_len));
    }
    jvmmon_atomic_store(&g_send_lock, 0);
    return rc;
}

static int encode_message(uint8_t *buf, uint8_t msg_type,
                          const uint8_t *payload, uint32_t payload_len) {
    if (!jvmmon_atomic_load(&g_agent.running)) return -1;
    if (payload_len > JVMMON_MAX_PAYLOAD) return -1;

    protocol_encode_header(buf, msg_type, payload_len);
    if (payload_len > 0) {
        memcpy(buf + JVMMON_HEADER_SIZE, payload, payload_len);
    }
    return 0;
}

int agent_send_message(uint8_t msg_type, const uint8_t *payload, uint32_t payload_len) {
    uint8_t buf[JVMMON_HEADER_SIZE + JVMMON_MAX_PAYLOAD];
    int spins = 0;

    if (encode_message(buf, msg_type, payload, payload_len) != 0) return -1;

    while (jvmmon_atomic_cas(&g_send_lock, 0, 1) != 0) {
        if (++spins >= 64) {
            spins = 0;
            jvmmon_thread_yield();
        }
    }
    return push_locked(buf, payload_len);
}

int agent_send_message_try(uint8_t msg_type, const uint8_t *payload, uint32_t payload_len) {
    uint8_t buf[JVMMON_HEADER_SIZE + JVMMON_MAX_PAYLOAD];

    if (encode_message(buf, msg_type, payload, payload_len) != 0) return -1;

    /* Single attempt: the interrupted thread may hold the lock (drop the message) */
    if (jvmmon_atomic_cas(&g_send_lock, 0, 1) != 0) return -1;
    return push_locked(buf, payload_len);
}

/* Detach the ring buffer from producers (VMDeath): returns it for destruction */
static ring_buffer_t *take_ring(void) {
    ring_buffer_t *ring;
    while (jvmmon_atomic_cas(&g_send_lock, 0, 1) != 0) {
        jvmmon_thread_yield();
    }
    ring = g_agent.ring;
    g_agent.ring = NULL;
    jvmmon_atomic_store(&g_send_lock, 0);
    return ring;
}

/* ── Method resolution ──────────────────────────────── */

int agent_resolve_method(jmethodID method, char *class_buf, int class_len,
                         char *method_buf, int method_len, char *sig_buf, int sig_len) {
    jvmtiEnv *jvmti = g_agent.jvmti;
    if (jvmti == NULL) return -1;

    jclass klass;
    char *mname = NULL, *msig = NULL, *csig = NULL;
    jvmtiError err;

    err = (*jvmti)->GetMethodName(jvmti, method, &mname, &msig, NULL);
    if (err != JVMTI_ERROR_NONE) return -1;

    err = (*jvmti)->GetMethodDeclaringClass(jvmti, method, &klass);
    if (err != JVMTI_ERROR_NONE) {
        if (mname) (*jvmti)->Deallocate(jvmti, (unsigned char *)mname);
        if (msig) (*jvmti)->Deallocate(jvmti, (unsigned char *)msig);
        return -1;
    }

    err = (*jvmti)->GetClassSignature(jvmti, klass, &csig, NULL);
    if (err != JVMTI_ERROR_NONE) {
        if (mname) (*jvmti)->Deallocate(jvmti, (unsigned char *)mname);
        if (msig) (*jvmti)->Deallocate(jvmti, (unsigned char *)msig);
        return -1;
    }

    if (class_buf) { class_buf[0] = '\0'; if (csig) strncpy(class_buf, csig, class_len - 1); class_buf[class_len - 1] = '\0'; }
    if (method_buf) { method_buf[0] = '\0'; if (mname) strncpy(method_buf, mname, method_len - 1); method_buf[method_len - 1] = '\0'; }
    if (sig_buf) { sig_buf[0] = '\0'; if (msig) strncpy(sig_buf, msig, sig_len - 1); sig_buf[sig_len - 1] = '\0'; }

    if (mname) (*jvmti)->Deallocate(jvmti, (unsigned char *)mname);
    if (msig) (*jvmti)->Deallocate(jvmti, (unsigned char *)msig);
    if (csig) (*jvmti)->Deallocate(jvmti, (unsigned char *)csig);

    return 0;
}

int32_t agent_location_to_line(jmethodID method, jlocation location) {
    jvmtiEnv *jvmti = g_agent.jvmti;
    jvmtiLineNumberEntry *table = NULL;
    jint count = 0;
    int32_t line = -1;
    jint i;

    if (location < 0) return (int32_t)location;
    if (jvmti == NULL || method == NULL) return -1;
    if ((*jvmti)->GetLineNumberTable(jvmti, method, &count, &table) != JVMTI_ERROR_NONE ||
        table == NULL) {
        return -1;
    }
    /* Row with the greatest start_location <= location (table order is not guaranteed) */
    {
        jlocation best = -1;
        for (i = 0; i < count; i++) {
            if (table[i].start_location <= location && table[i].start_location >= best) {
                best = table[i].start_location;
                line = (int32_t)table[i].line_number;
            }
        }
    }
    (*jvmti)->Deallocate(jvmti, (unsigned char *)table);
    return line;
}

int agent_attach_thread(const char *name, JNIEnv **env_out) {
    JavaVMAttachArgs args;
    JNIEnv *env = NULL;

    if (g_agent.jvm == NULL) return -1;
    args.version = JNI_VERSION_1_6;
    args.name = (char *)name;
    args.group = NULL;
    /* Daemon: agent threads must never keep the JVM alive */
    if ((*g_agent.jvm)->AttachCurrentThreadAsDaemon(g_agent.jvm, (void **)&env, &args) != JNI_OK) {
        return -1;
    }
    if (env_out != NULL) *env_out = env;
    return 0;
}

/* ── METHOD_INFO emission (transport send thread) ──────
 * CPU samples and exception stack frames carry raw jmethodIDs. The collector
 * resolves them to names when it decodes the message, so a METHOD_INFO for an
 * id must reach it BEFORE the first message using that id, once per collector
 * connection. The send thread (attached to the JVM) inspects every CPU_SAMPLE
 * and EXCEPTION it is about to send, resolves unseen ids through JVMTI and
 * writes METHOD_INFO directly on the socket first. For CPU samples it also
 * converts the bytecode index reported by AsyncGetCallTrace / GetStackTrace
 * into a source line number (cached line table per method).
 * g_mcache is owned by the send thread (no locking). */

static method_cache_t g_mcache;
static volatile int32_t g_mcache_ready = 0;
static uint8_t g_mi_buf[JVMMON_HEADER_SIZE + JVMMON_MAX_PAYLOAD];

static void method_cache_resolve(JNIEnv *env, jvmtiEnv *jvmti, mc_entry_t *e) {
    jmethodID method = (jmethodID)(uintptr_t)e->id;
    char *mname = NULL, *csig = NULL;
    jclass klass = NULL;
    jvmtiLineNumberEntry *table = NULL;
    jint count = 0;

    e->resolved = -1;     /* unloaded / invalid methods stay "method@0x..." */
    e->line_count = -1;

    if ((*jvmti)->GetMethodName(jvmti, method, &mname, NULL, NULL) != JVMTI_ERROR_NONE) {
        return;
    }
    if ((*jvmti)->GetMethodDeclaringClass(jvmti, method, &klass) == JVMTI_ERROR_NONE &&
        klass != NULL) {
        if ((*jvmti)->GetClassSignature(jvmti, klass, &csig, NULL) == JVMTI_ERROR_NONE &&
            csig != NULL) {
            char cname[MCACHE_NAME_MAX + 1];
            mc_sig_to_java_name(csig, cname, (int)sizeof(cname));
            mc_set_names(e, cname, mname ? mname : "");
        }
        (*env)->DeleteLocalRef(env, klass);
    }

    if (e->resolved == 1 &&
        (*jvmti)->GetLineNumberTable(jvmti, method, &count, &table) == JVMTI_ERROR_NONE &&
        table != NULL && count > 0) {
        e->lines = (mc_line_t *)jvmmon_alloc((size_t)count * sizeof(mc_line_t));
        if (e->lines != NULL) {
            jint i;
            for (i = 0; i < count; i++) {
                e->lines[i].start_bci = (int32_t)table[i].start_location;
                e->lines[i].line = (int32_t)table[i].line_number;
            }
            mc_sort_lines(e->lines, count);
            e->line_count = count;
        }
    }

    if (table) (*jvmti)->Deallocate(jvmti, (unsigned char *)table);
    if (mname) (*jvmti)->Deallocate(jvmti, (unsigned char *)mname);
    if (csig) (*jvmti)->Deallocate(jvmti, (unsigned char *)csig);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
}

static int method_info_flush(jvmmon_socket_t sock, int payload_len) {
    if (payload_len <= 0) return 0;
    protocol_encode_header(g_mi_buf, JVMMON_MSG_METHOD_INFO, (uint32_t)payload_len);
    return jvmmon_socket_send(sock, g_mi_buf, JVMMON_HEADER_SIZE + payload_len) < 0 ? -1 : 0;
}

static int method_info_presend(jvmmon_socket_t sock, uint8_t *msg, int len,
                               int new_conn, void *user_data) {
    jvmmon_agent_t *agent = (jvmmon_agent_t *)user_data;
    uint8_t *p, *mi = g_mi_buf + JVMMON_HEADER_SIZE;
    uint8_t type;
    int plen, off, count, i, mi_off = 0, is_sample;
    JNIEnv *env = NULL;

    if (!jvmmon_atomic_load(&g_mcache_ready) || agent->jvmti == NULL) return 0;
    if (new_conn) mc_new_connection(&g_mcache);
    if (len < JVMMON_HEADER_SIZE) return 0;

    type = msg[5];
    p = msg + JVMMON_HEADER_SIZE;
    plen = len - JVMMON_HEADER_SIZE;
    if (type == JVMMON_MSG_CPU_SAMPLE) {
        if (plen < 18) return 0;
        off = 16;
        is_sample = 1;
    } else if (type == JVMMON_MSG_EXCEPTION) {
        off = mc_exception_frames_offset(p, plen);
        if (off < 0) return 0;
        is_sample = 0;
    } else {
        return 0;
    }
    if ((*agent->jvm)->GetEnv(agent->jvm, (void **)&env, JNI_VERSION_1_6) != JNI_OK || env == NULL) {
        return 0;
    }

    count = protocol_decode_u16(p + off);
    off += 2;
    for (i = 0; i < count && off + 12 <= plen; i++, off += 12) {
        uint64_t id = protocol_decode_u64(p + off);
        mc_entry_t *e;
        if (id == 0) continue;
        e = mc_lookup(&g_mcache, id);
        if (e == NULL) {
            e = mc_insert(&g_mcache, id);
            if (e == NULL) continue;
            method_cache_resolve(env, agent->jvmti, e);
        }
        if (is_sample) {
            /* CPU samples carry a bytecode index: convert to a source line
             * (exception frames are converted by the exception tracker) */
            int32_t bci = protocol_decode_i32(p + off + 8);
            protocol_encode_i32(p + off + 8, mc_line_for_bci(e->lines, e->line_count, bci));
        }
        if (e->resolved == 1 && e->sent_gen != g_mcache.gen) {
            int next = mc_append_method_info(mi, mi_off, JVMMON_MAX_PAYLOAD, e);
            if (next < 0) {
                if (method_info_flush(sock, mi_off) < 0) return -1;
                mi_off = 0;
                next = mc_append_method_info(mi, mi_off, JVMMON_MAX_PAYLOAD, e);
                if (next < 0) continue;
            }
            mi_off = next;
            e->sent_gen = g_mcache.gen;
        }
    }
    return method_info_flush(sock, mi_off);
}

/* ── Option parsing ─────────────────────────────────── */

static void parse_options(jvmmon_agent_t *agent, const char *options) {
    /* Defaults */
    agent->collector_port = 9090;
    agent->sample_interval_ms = 10;
    /* Default 2000ms — collector GUI refreshes at 2s, polling faster is wasteful.
     * Override with interval=1000 on the agent command line if 1s granularity is needed. */
    agent->monitor_interval_ms = 2000;
    agent->log_level = JVMMON_LOG_INFO;
    strncpy(agent->log_file, "jvmmonitor-agent.log", sizeof(agent->log_file) - 1);

    if (options == NULL || options[0] == '\0') return;

    /* Parse key=value,key=value format */
    char buf[1024];
    strncpy(buf, options, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    char *saveptr = NULL;
    char *token = strtok_r(buf, ",", &saveptr);
    while (token != NULL) {
        char *eq = strchr(token, '=');
        /* key:value is accepted too: jcmd's JVMTI.agent_load parses "key=value"
         * as its own named argument and passes only "key" to the agent */
        if (eq == NULL) eq = strchr(token, ':');
        if (eq == NULL) {
            fprintf(stderr, "[JVMMonitor] WARNING: ignoring agent option '%s' (expected key=value or key:value;"
                            " with jcmd JVMTI.agent_load use key:value)\n", token);
        }
        if (eq != NULL) {
            *eq = '\0';
            const char *key = token;
            const char *val = eq + 1;

            if (strcmp(key, "port") == 0) {
                int p = atoi(val);
                if (p > 0 && p < 65536) agent->collector_port = p;
            } else if (strcmp(key, "bind") == 0) {
                /* IPv4 listen address, e.g. 127.0.0.1 to accept local collectors only */
                strncpy(agent->bind_addr, val, sizeof(agent->bind_addr) - 1);
                agent->bind_addr[sizeof(agent->bind_addr) - 1] = '\0';
            } else if (strcmp(key, "loglevel") == 0) {
                agent->log_level = jvmmon_log_level_from_string(val);
            } else if (strcmp(key, "logfile") == 0) {
                strncpy(agent->log_file, val, sizeof(agent->log_file) - 1);
                agent->log_file[sizeof(agent->log_file) - 1] = '\0';
            } else if (strcmp(key, "interval") == 0) {
                int v = atoi(val);
                if (v > 0 && v < 60000) agent->sample_interval_ms = v;
            } else if (strcmp(key, "monitor_interval") == 0) {
                int v = atoi(val);
                if (v > 0 && v < 60000) agent->monitor_interval_ms = v;
            } else if (strcmp(key, "shutdowndump") == 0) {
                /* Write a diagnostic dump on every VMDeath (default: off) */
                agent->shutdown_dump = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0 ||
                                        strcmp(val, "yes") == 0);
            }
        }
        token = strtok_r(NULL, ",", &saveptr);
    }
}

/* ── Detect JVM version ─────────────────────────────── */

/* Parse "1.6", "1.8", "9", "11", "17.0.1" ... into a feature version (6, 8, 9, 11, 17) */
static int parse_spec_version(const char *s) {
    if (s == NULL) return 0;
    if (strncmp(s, "1.", 2) == 0) s += 2;
    return atoi(s);
}

static int detect_jvm_version(jvmtiEnv *jvmti, JavaVM *vm) {
    JNIEnv *env;
    jint version;
    char *spec = NULL;

    /* JVMTI GetSystemProperty works in the OnLoad phase too (JNI GetEnv does not) */
    if (jvmti != NULL &&
        (*jvmti)->GetSystemProperty(jvmti, "java.vm.specification.version", &spec) == JVMTI_ERROR_NONE &&
        spec != NULL) {
        /* java.vm.specification.version is set by the VM itself, so it is present in OnLoad;
           java.specification.version is only set later by the class library */
        int v = parse_spec_version(spec);
        (*jvmti)->Deallocate(jvmti, (unsigned char *)spec);
        if (v > 0) return v;
    }
    spec = NULL;
    if (jvmti != NULL &&
        (*jvmti)->GetSystemProperty(jvmti, "java.specification.version", &spec) == JVMTI_ERROR_NONE &&
        spec != NULL) {
        int v = parse_spec_version(spec);
        (*jvmti)->Deallocate(jvmti, (unsigned char *)spec);
        if (v > 0) return v;
    }

    /* Fallback (late attach only: needs an attached thread) */

    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_4) != JNI_OK) {
            return 6;
        }
    }

    version = (*env)->GetVersion(env);
    int minor = version & 0xFFFF;
    int major = (version >> 16) & 0xFFFF;

    if (major >= 9) return major;
    return minor > 0 ? minor : 6;
}

/* ── JVMTI Callbacks ────────────────────────────────── */

/* Number of event callbacks currently executing agent code. Every callback
 * (except VMInit/VMDeath) enters with CB_ENTER and leaves with CB_EXIT; after
 * 'running' is cleared, new callbacks return at once, and the stop sequence
 * waits for this counter to drop to 0 before freeing module structures. */
static volatile int32_t g_cb_active = 0;

/* Process-wide JavaVM, never cleared (survives the g_agent reset on re-attach).
 * Set before any thread that may outlive a DETACH is created. */
static JavaVM *g_vm = NULL;

#define CB_ENTER() do { \
    jvmmon_atomic_add(&g_cb_active, 1); \
    if (!jvmmon_atomic_load(&g_agent.running)) { jvmmon_atomic_add(&g_cb_active, -1); return; } \
} while (0)
#define CB_EXIT() jvmmon_atomic_add(&g_cb_active, -1)

/* Make sure the SIGPROF sampler knows the Java thread id of this thread */
static void remember_java_thread_id(JNIEnv *jni, jthread thread) {
    if (cpu_sampler_current_java_thread_id() == 0 && jni != NULL && thread != NULL) {
        cpu_sampler_set_current_java_thread_id(thread_monitor_java_thread_id(jni, thread));
    }
}

static void JNICALL cb_exception(jvmtiEnv *jvmti, JNIEnv *jni,
        jthread thread, jmethodID method, jlocation location,
        jobject exception, jmethodID catch_method, jlocation catch_location) {
    (void)jvmti;
    CB_ENTER();
    if (g_agent.exception_tracker) {
        exception_tracker_on_exception(g_agent.exception_tracker, jni,
                thread, method, location, exception, catch_method, catch_location);
    }
    CB_EXIT();
}

static void JNICALL cb_exception_catch(jvmtiEnv *jvmti, JNIEnv *jni,
        jthread thread, jmethodID method, jlocation location, jobject exception) {
    (void)jvmti;
    CB_ENTER();
    if (g_agent.exception_tracker) {
        exception_tracker_on_exception_catch(g_agent.exception_tracker, jni,
                thread, method, location, exception);
    }
    CB_EXIT();
}

static void JNICALL cb_compiled_method_load(jvmtiEnv *jvmti,
        jmethodID method, jint code_size, const void *code_addr,
        jint map_length, const jvmtiAddrLocationMap *map, const void *compile_info) {
    (void)jvmti; (void)map_length; (void)map; (void)compile_info;
    CB_ENTER();
    if (g_agent.jit_tracker) {
        jit_tracker_on_compiled_method_load(g_agent.jit_tracker, method, code_size, code_addr);
    }
    CB_EXIT();
}

static void JNICALL cb_compiled_method_unload(jvmtiEnv *jvmti,
        jmethodID method, const void *code_addr) {
    (void)jvmti;
    CB_ENTER();
    if (g_agent.jit_tracker) {
        jit_tracker_on_compiled_method_unload(g_agent.jit_tracker, method, code_addr);
    }
    CB_EXIT();
}

static void JNICALL cb_gc_start(jvmtiEnv *jvmti) {
    (void)jvmti;
    CB_ENTER();
    if (g_agent.gc_listener) gc_listener_on_gc_start(g_agent.gc_listener);
    CB_EXIT();
}

static void JNICALL cb_gc_finish(jvmtiEnv *jvmti) {
    (void)jvmti;
    CB_ENTER();
    if (g_agent.gc_listener) gc_listener_on_gc_finish(g_agent.gc_listener);
    CB_EXIT();
}

static void JNICALL cb_thread_start(jvmtiEnv *jvmti, JNIEnv *jni, jthread thread) {
    (void)jvmti;
    CB_ENTER();
    if (g_agent.thread_monitor) {
        /* ThreadStart runs on the new thread itself: record its Java id for SIGPROF */
        jlong id = thread_monitor_on_thread_start(g_agent.thread_monitor, jni, thread);
        if (id != 0) cpu_sampler_set_current_java_thread_id(id);
    } else {
        remember_java_thread_id(jni, thread);
    }
    CB_EXIT();
}

static void JNICALL cb_thread_end(jvmtiEnv *jvmti, JNIEnv *jni, jthread thread) {
    (void)jvmti;
    CB_ENTER();
    if (g_agent.thread_monitor) thread_monitor_on_thread_end(g_agent.thread_monitor, jni, thread);
    CB_EXIT();
}

static void JNICALL cb_monitor_contended_enter(jvmtiEnv *jvmti, JNIEnv *jni,
        jthread thread, jobject object) {
    (void)jvmti;
    CB_ENTER();
    if (g_agent.lock_monitor) lock_monitor_on_contended_enter(g_agent.lock_monitor, jni, thread, object);
    CB_EXIT();
}

static void JNICALL cb_monitor_contended_entered(jvmtiEnv *jvmti, JNIEnv *jni,
        jthread thread, jobject object) {
    (void)jvmti;
    CB_ENTER();
    if (g_agent.lock_monitor) lock_monitor_on_contended_exit(g_agent.lock_monitor, jni, thread, object);
    CB_EXIT();
}

/* AsyncGetCallTrace needs (1) the ClassLoad event enabled (otherwise HotSpot
 * returns ticks_no_class_load for every sample) and (2) jmethodIDs created for
 * every method it may see on a stack: GetClassMethods allocates them. */
static void JNICALL cb_class_load(jvmtiEnv *jvmti, JNIEnv *jni, jthread thread, jclass klass) {
    (void)jvmti; (void)jni; (void)thread; (void)klass;
}

static void create_method_ids(jvmtiEnv *jvmti, jclass klass) {
    jint count = 0;
    jmethodID *methods = NULL;
    if ((*jvmti)->GetClassMethods(jvmti, klass, &count, &methods) == JVMTI_ERROR_NONE &&
        methods != NULL) {
        (*jvmti)->Deallocate(jvmti, (unsigned char *)methods);
    }
}

static void JNICALL cb_class_prepare(jvmtiEnv *jvmti, JNIEnv *jni, jthread thread, jclass klass) {
    (void)jni; (void)thread;
    CB_ENTER();
    create_method_ids(jvmti, klass);
    CB_EXIT();
}

/* Enable the class events and create jmethodIDs for the classes already loaded */
static void prepare_async_get_call_trace(jvmtiEnv *jvmti, JNIEnv *jni) {
    jclass *classes = NULL;
    jint count = 0, i;

    (*jvmti)->SetEventNotificationMode(jvmti, JVMTI_ENABLE, JVMTI_EVENT_CLASS_LOAD, NULL);
    (*jvmti)->SetEventNotificationMode(jvmti, JVMTI_ENABLE, JVMTI_EVENT_CLASS_PREPARE, NULL);
    if ((*jvmti)->GetLoadedClasses(jvmti, &count, &classes) != JVMTI_ERROR_NONE || classes == NULL) {
        return;
    }
    for (i = 0; i < count; i++) {
        create_method_ids(jvmti, classes[i]);
        if (jni != NULL) (*jni)->DeleteLocalRef(jni, classes[i]);
    }
    (*jvmti)->Deallocate(jvmti, (unsigned char *)classes);
}

/* Heap / thread exhaustion (OutOfMemoryError, "unable to create native thread"):
 * write a diagnostic dump (rate-limited by the crash handler). */
static void JNICALL cb_resource_exhausted(jvmtiEnv *jvmti, JNIEnv *jni,
        jint flags, const void *reserved, const char *description) {
    (void)jvmti; (void)jni; (void)reserved;
    CB_ENTER();
    if (g_agent.crash_handler) {
        crash_handler_on_resource_exhausted(g_agent.crash_handler, (int)flags, description);
    }
    CB_EXIT();
}

/* ── VM Init: create all modules ───────────────────── */

static void JNICALL cb_vm_init(jvmtiEnv *jvmti, JNIEnv *jni, jthread thread) {
    g_agent.jni = jni;

    /* VMInit runs on the main thread (NULL on late attach) */
    if (thread != NULL) remember_java_thread_id(jni, thread);

    LOG_INFO("VM initialized (JDK %d). Starting modules...", g_agent.jvm_version);

    /* Resolve AsyncGetCallTrace */
    g_agent.asgct = (AsyncGetCallTrace_fn)jvmmon_dlsym("AsyncGetCallTrace");
    if (g_agent.asgct) {
        prepare_async_get_call_trace(jvmti, jni);
        LOG_INFO("AsyncGetCallTrace resolved — safe CPU profiling available");
    }

    /* Install crash handler */
    g_agent.crash_handler = crash_handler_create(&g_agent, NULL);

    /* Create core modules */
    g_agent.gc_listener = gc_listener_create(&g_agent);
    g_agent.thread_monitor = thread_monitor_create(&g_agent, g_agent.monitor_interval_ms);
    g_agent.memory_monitor = memory_monitor_create(&g_agent, g_agent.monitor_interval_ms);
    g_agent.class_analyzer = class_analyzer_create(&g_agent);
    g_agent.alarm_engine = alarm_engine_create(&g_agent);
    g_agent.module_registry = module_registry_create(&g_agent);

    if (g_agent.alarm_engine) alarm_engine_add_defaults(g_agent.alarm_engine);

    /* Create all feature modules */
    g_agent.cpu_sampler = cpu_sampler_create(&g_agent, g_agent.sample_interval_ms);
    g_agent.jmx_reader = jmx_reader_create(&g_agent, 5000);
    g_agent.exception_tracker = exception_tracker_create(&g_agent);
    g_agent.os_metrics = os_metrics_create(&g_agent, 5000);
    g_agent.jit_tracker = jit_tracker_create(&g_agent);
    g_agent.class_histo = class_histo_create(&g_agent);
    g_agent.finalizer_tracker = finalizer_tracker_create(&g_agent, 5000);
    g_agent.safepoint_tracker = safepoint_tracker_create(&g_agent, 5000);
    g_agent.native_mem_tracker = native_mem_tracker_create(&g_agent, 10000);
    g_agent.gc_detail = gc_detail_create(&g_agent, 5000);
    g_agent.thread_cpu = thread_cpu_create(&g_agent, 5000);
    g_agent.classloader_tracker = classloader_tracker_create(&g_agent, 10000);
    g_agent.string_table_tracker = string_table_tracker_create(&g_agent, 15000);
    g_agent.network_monitor = network_monitor_create(&g_agent, 5000);
    g_agent.lock_monitor = lock_monitor_create(&g_agent);

    /* Register all activatable modules with the registry */
    if (g_agent.module_registry) {
        if (g_agent.exception_tracker)
            module_registry_register(g_agent.module_registry, "exceptions", 3,
                exception_tracker_activate, exception_tracker_deactivate,
                NULL, NULL, g_agent.exception_tracker);
        if (g_agent.os_metrics)
            module_registry_register(g_agent.module_registry, "os", 3,
                os_metrics_activate, os_metrics_deactivate,
                NULL, NULL, g_agent.os_metrics);
        if (g_agent.jit_tracker)
            module_registry_register(g_agent.module_registry, "jit", 3,
                jit_tracker_activate, jit_tracker_deactivate,
                NULL, NULL, g_agent.jit_tracker);
        if (g_agent.class_histo)
            module_registry_register(g_agent.module_registry, "histogram", 3,
                class_histo_activate, class_histo_deactivate,
                NULL, NULL, g_agent.class_histo);
        if (g_agent.finalizer_tracker)
            module_registry_register(g_agent.module_registry, "buffers", 3,
                finalizer_tracker_activate, finalizer_tracker_deactivate,
                NULL, NULL, g_agent.finalizer_tracker);
        if (g_agent.safepoint_tracker)
            module_registry_register(g_agent.module_registry, "safepoint", 3,
                safepoint_tracker_activate, safepoint_tracker_deactivate,
                NULL, NULL, g_agent.safepoint_tracker);
        if (g_agent.native_mem_tracker)
            module_registry_register(g_agent.module_registry, "nativemem", 3,
                native_mem_tracker_activate, native_mem_tracker_deactivate,
                NULL, NULL, g_agent.native_mem_tracker);
        if (g_agent.gc_detail)
            module_registry_register(g_agent.module_registry, "gcdetail", 3,
                gc_detail_activate, gc_detail_deactivate,
                NULL, NULL, g_agent.gc_detail);
        if (g_agent.thread_cpu)
            module_registry_register(g_agent.module_registry, "threadcpu", 3,
                thread_cpu_activate, thread_cpu_deactivate,
                NULL, NULL, g_agent.thread_cpu);
        if (g_agent.classloader_tracker)
            module_registry_register(g_agent.module_registry, "classloaders", 3,
                classloader_tracker_activate, classloader_tracker_deactivate,
                NULL, NULL, g_agent.classloader_tracker);
        if (g_agent.string_table_tracker)
            module_registry_register(g_agent.module_registry, "strings", 3,
                string_table_tracker_activate, string_table_tracker_deactivate,
                NULL, NULL, g_agent.string_table_tracker);
        if (g_agent.network_monitor)
            module_registry_register(g_agent.module_registry, "network", 3,
                network_monitor_activate, network_monitor_deactivate,
                NULL, NULL, g_agent.network_monitor);
        if (g_agent.lock_monitor)
            module_registry_register(g_agent.module_registry, "locks", 3,
                lock_monitor_activate, lock_monitor_deactivate,
                NULL, NULL, g_agent.lock_monitor);
    }

    /* Start core modules (always on) */
    if (g_agent.cpu_sampler) cpu_sampler_start(g_agent.cpu_sampler);
    if (g_agent.thread_monitor) thread_monitor_start(g_agent.thread_monitor);
    if (g_agent.memory_monitor) memory_monitor_start(g_agent.memory_monitor);
    /* JMX reader provides CPU usage via JMX MBeans.
     * On late attach, JNI local ref management can be unstable on some JVMs,
     * so we still start it but with extra safety. */
    if (g_agent.jmx_reader) jmx_reader_start(g_agent.jmx_reader);

    /* Auto-activate only modules required by Dashboard charts.
     * Minimal footprint: 3 extra threads (os, threadcpu, network).
     * GC detail, classloaders, safepoints etc. are on-demand only. */
    if (g_agent.module_registry) {
        /* Base level: a later timed enable (GUI "Enable", 300 s) at this level
         * stays permanent, and an expiring timer reverts to it instead of 0 */
        if (g_agent.os_metrics) module_registry_enable_base(g_agent.module_registry, "os", 1);
        if (g_agent.thread_cpu) module_registry_enable_base(g_agent.module_registry, "threadcpu", 1);
        if (g_agent.network_monitor) module_registry_enable_base(g_agent.module_registry, "network", 1);
    }

    /* Start transport */
    g_agent.transport.pid = (uint32_t)jvmmon_getpid();
    jvmmon_gethostname(g_agent.transport.hostname, sizeof(g_agent.transport.hostname));
    g_agent.transport.hostname[sizeof(g_agent.transport.hostname) - 1] = '\0';
    snprintf(g_agent.transport.jvm_info, sizeof(g_agent.transport.jvm_info),
             "JDK %d", g_agent.jvm_version);
    if (transport_start(&g_agent.transport) != 0) {
        LOG_ERROR("Failed to start TCP transport on port %d (port in use?): "
                  "collector connections are not available", g_agent.collector_port);
        return;
    }

    LOG_INFO("All modules started. Agent ready (%s:%d)",
             g_agent.bind_addr[0] ? g_agent.bind_addr : "0.0.0.0", g_agent.collector_port);
}

/* ── Stop sequence (shared by DETACH and VMDeath) ──── */

/* 1 once the agent's memory (ring buffer, modules, transport) has been released */
static volatile int32_t g_released = 0;

static void agent_release_resources(jvmmon_agent_t *agent, int detaching);

/** Stop all modules and the transport exactly once. A concurrent caller waits
 *  until the first one has finished (e.g. VMDeath arriving during a DETACH). */
static void agent_stop_owned(jvmmon_agent_t *agent, const char *done_msg, int release);

static void agent_stop_all(jvmmon_agent_t *agent) {
    if (jvmmon_atomic_cas(&g_stop_state, 0, 1) != 0) {
        while (jvmmon_atomic_load(&g_stop_state) != 2) {
            jvmmon_sleep_ms(10);
        }
        return;
    }
    agent_stop_owned(agent, NULL, 0);
}

/** Stop body. Caller must own the stop (g_stop_state moved 0 -> 1 by the caller).
 *  When 'release' is set (DETACH) all agent memory is freed as well, so that a
 *  re-attach starts from a clean state. done_msg is logged before the state
 *  becomes 2, so a waiting VMDeath cannot close the log while this thread
 *  still writes to it. */
static void agent_stop_owned(jvmmon_agent_t *agent, const char *done_msg, int release) {
    /* Deactivate all on-demand modules (stops their poll threads) */
    if (agent->module_registry) {
        module_registry_deactivate_all(agent->module_registry);
    }

    /* Stop core modules */
    if (agent->cpu_sampler) cpu_sampler_stop(agent->cpu_sampler);
    if (agent->thread_monitor) thread_monitor_stop(agent->thread_monitor);
    if (agent->memory_monitor) memory_monitor_stop(agent->memory_monitor);
    if (agent->jmx_reader) jmx_reader_stop(agent->jmx_reader);

    /* Close transport (stops accept/send/recv threads, closes sockets) */
    transport_stop(&agent->transport);

    if (release) agent_release_resources(agent, 1);

    if (done_msg != NULL) LOG_INFO("%s", done_msg);
    jvmmon_atomic_store(&g_stop_state, 2);
}

/* Delete the JNI global references cached by modules (re-attach creates new ones) */
static void release_module_global_refs(jvmmon_agent_t *agent) {
    JNIEnv *env = NULL;
    if (agent->jvm == NULL ||
        (*agent->jvm)->GetEnv(agent->jvm, (void **)&env, JNI_VERSION_1_6) != JNI_OK || env == NULL) {
        return;
    }
    if (agent->exception_tracker && agent->exception_tracker->throwable_global) {
        (*env)->DeleteGlobalRef(env, agent->exception_tracker->throwable_global);
        agent->exception_tracker->throwable_global = NULL;
    }
    if (agent->jmx_reader) {
        if (agent->jmx_reader->mf_global) {
            (*env)->DeleteGlobalRef(env, agent->jmx_reader->mf_global);
            agent->jmx_reader->mf_global = NULL;
        }
        if (agent->jmx_reader->os_class_global) {
            (*env)->DeleteGlobalRef(env, agent->jmx_reader->os_class_global);
            agent->jmx_reader->os_class_global = NULL;
        }
    }
}

/**
 * Free everything the agent allocated: module structures, transport resources,
 * ring buffer, method cache. Runs once, after all agent threads have been
 * stopped and joined (transport_stop / module stop). JVMTI callbacks may still
 * fire on application threads: 'running' is already 0 so they return at once,
 * and callbacks already inside agent code are waited for (g_cb_active).
 * Producers see a NULL ring (take_ring, under the producer lock) and drop.
 * detaching = 1 (DETACH): callbacks are unregistered and the JVMTI environment
 * is disposed, so a later re-attach gets a fresh environment.
 */
static void agent_release_resources(jvmmon_agent_t *agent, int detaching) {
    jvmtiEnv *jvmti = agent->jvmti;
    int waited_ms = 0;
    int max_wait_ms = detaching ? 5000 : 1000;
    int modules_free;

    if (jvmmon_atomic_cas(&g_released, 0, 1) != 0) return;
    jvmmon_atomic_store(&agent->running, 0);

    if (detaching && jvmti != NULL) {
        jvmtiEventCallbacks none;
        memset(&none, 0, sizeof(none));
        /* No new callback dispatch from now on */
        (*jvmti)->SetEventCallbacks(jvmti, &none, (jint)sizeof(none));
    }

    /* Wait for callbacks already running agent code */
    while (jvmmon_atomic_load(&g_cb_active) > 0 && waited_ms < max_wait_ms) {
        jvmmon_sleep_ms(5);
        waited_ms += 5;
    }
    modules_free = (jvmmon_atomic_load(&g_cb_active) <= 0);
    if (!modules_free) {
        LOG_ERROR("Agent stop: %d JVMTI callbacks still running after %d ms: "
                  "module structures are not freed", (int)jvmmon_atomic_load(&g_cb_active), waited_ms);
    }

    if (modules_free) {
        release_module_global_refs(agent);

        /* Destroy all modules (registry first). Pointers are cleared so that
         * late callbacks and a later VMDeath see no module. */
#define DESTROY_MODULE(field, fn) do { if (agent->field) { void *m_ = agent->field; \
            agent->field = NULL; fn(m_); } } while (0)
        DESTROY_MODULE(module_registry, module_registry_destroy);
        DESTROY_MODULE(cpu_sampler, cpu_sampler_destroy);
        DESTROY_MODULE(gc_listener, gc_listener_destroy);
        DESTROY_MODULE(thread_monitor, thread_monitor_destroy);
        DESTROY_MODULE(memory_monitor, memory_monitor_destroy);
        DESTROY_MODULE(class_analyzer, class_analyzer_destroy);
        DESTROY_MODULE(alarm_engine, alarm_engine_destroy);
        DESTROY_MODULE(jmx_reader, jmx_reader_destroy);
        DESTROY_MODULE(exception_tracker, exception_tracker_destroy);
        DESTROY_MODULE(os_metrics, os_metrics_destroy);
        DESTROY_MODULE(jit_tracker, jit_tracker_destroy);
        DESTROY_MODULE(class_histo, class_histo_destroy);
        DESTROY_MODULE(finalizer_tracker, finalizer_tracker_destroy);
        DESTROY_MODULE(safepoint_tracker, safepoint_tracker_destroy);
        DESTROY_MODULE(native_mem_tracker, native_mem_tracker_destroy);
        DESTROY_MODULE(gc_detail, gc_detail_destroy);
        DESTROY_MODULE(thread_cpu, thread_cpu_destroy);
        DESTROY_MODULE(classloader_tracker, classloader_tracker_destroy);
        DESTROY_MODULE(string_table_tracker, string_table_tracker_destroy);
        DESTROY_MODULE(network_monitor, network_monitor_destroy);
        DESTROY_MODULE(lock_monitor, lock_monitor_destroy);
        DESTROY_MODULE(crash_handler, crash_handler_destroy);
#undef DESTROY_MODULE
    }

    /* Transport threads are joined: sockets and mutex can go */
    transport_destroy(&agent->transport);
    {
        ring_buffer_t *ring = take_ring();
        if (ring) {
            ring_buffer_destroy(ring);
            jvmmon_free(ring);
        }
    }
    agent->transport.ring = NULL;

    /* The method cache belongs to the (joined) send thread */
    if (jvmmon_atomic_load(&g_mcache_ready)) {
        jvmmon_atomic_store(&g_mcache_ready, 0);
        mc_destroy(&g_mcache);
    }

    if (detaching && jvmti != NULL && modules_free) {
        /* Relinquishes capabilities and disables all events of this environment */
        (*jvmti)->DisposeEnvironment(jvmti);
        agent->jvmti = NULL;
    }
    jvmmon_socket_cleanup();
}

/* ── VM Death: clean shutdown ──────────────────────── */

static void JNICALL cb_vm_death(jvmtiEnv *jvmti, JNIEnv *jni) {
    (void)jvmti; (void)jni;

    LOG_INFO("VM shutting down. Stopping agent...");
    jvmmon_atomic_store(&g_agent.running, 0);

    /* Claim the stop first: a concurrent DETACH frees the crash handler and
     * disposes JVMTI, so the dump may only run when this callback owns the stop. */
    if (jvmmon_atomic_cas(&g_stop_state, 0, 1) == 0) {
        /* Diagnostic dump on shutdown only when requested (option shutdowndump=true);
         * OutOfMemory / thread exhaustion dumps are written by ResourceExhausted */
        if (g_agent.shutdown_dump && g_agent.crash_handler) {
            crash_handler_on_vm_death(g_agent.crash_handler, jni);
        }
        agent_stop_owned(&g_agent, NULL, 0);
    } else {
        /* A DETACH owns the stop: wait for it to finish */
        while (jvmmon_atomic_load(&g_stop_state) != 2) {
            jvmmon_sleep_ms(10);
        }
    }

    /* Free everything (no-op if a DETACH already did it) */
    agent_release_resources(&g_agent, 0);

    LOG_INFO("Agent v%s shutdown complete (pid=%d)", JVMMON_VERSION_STRING, jvmmon_getpid());
    jvmmon_log_close();
}

/* ── Command callback from collector ────────────────── */

static void agent_shutdown(jvmmon_agent_t *agent);

/**
 * Handle LIST_CLASSES command: return all loaded classes matching a package filter.
 * Payload: u16(filterLen) + utf8(filter) — e.g., "it.listpa" or "com.myapp"
 * Response: MSG_CLASS_INFO with subtype=0x10 (class list), then list of class names.
 */
static void handle_list_classes(jvmmon_agent_t *agent, const uint8_t *payload, uint32_t len) {
    jvmtiEnv *jvmti = agent->jvmti;
    jclass *classes = NULL;
    jint class_count = 0;
    jvmtiError err;
    char filter[256] = {0};
    char filter_slash[256] = {0};

    /* Parse package filter from payload */
    if (len >= 2) {
        uint16_t flen = (uint16_t)((payload[0] << 8) | payload[1]);
        if (flen > 0 && flen < sizeof(filter) && (uint32_t)flen + 2 <= len) {
            memcpy(filter, payload + 2, flen);
            filter[flen] = '\0';
        }
    }

    /* Convert dot-separated to slash-separated for JVM internal names */
    {
        int i;
        for (i = 0; filter[i]; i++) {
            filter_slash[i] = (filter[i] == '.') ? '/' : filter[i];
        }
        filter_slash[i] = '\0';
    }

    LOG_INFO("Listing classes matching: %s", filter);

    err = (*jvmti)->GetLoadedClasses(jvmti, &class_count, &classes);
    if (err != JVMTI_ERROR_NONE || classes == NULL) {
        LOG_ERROR("GetLoadedClasses failed (err=%d)", (int)err);
        return;
    }

    /* Get JNIEnv for local ref management */
    JNIEnv *env;
    if ((*agent->jvm)->GetEnv(agent->jvm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        (*jvmti)->Deallocate(jvmti, (unsigned char *)classes);
        return;
    }

    /* Send matching classes in batches (max payload limit) */
    uint8_t msg_payload[JVMMON_MAX_PAYLOAD];
    int off = 0;
    int match_count = 0;
    int i;

    /* Reserve space for: timestamp(8) + total_count(2) */
    off += protocol_encode_u64(msg_payload + off, jvmmon_time_millis());
    int count_offset = off;
    off += protocol_encode_u16(msg_payload + off, 0); /* placeholder */

    for (i = 0; i < class_count; i++) {
        char *sig = NULL;
        (*jvmti)->GetClassSignature(jvmti, classes[i], &sig, NULL);
        if (sig == NULL) continue;

        /* Check if class matches filter (in JVM internal format: Lit/listpa/...) */
        int matches = 0;
        if (filter_slash[0] == '\0') {
            matches = 1; /* no filter = all classes */
        } else if (sig[0] == 'L') {
            matches = (strncmp(sig + 1, filter_slash, strlen(filter_slash)) == 0);
        }

        if (matches) {
            /* Convert JVM signature to Java class name */
            char classname[512] = {0};
            int ci = 0, si = (sig[0] == 'L') ? 1 : 0;
            while (sig[si] && sig[si] != ';' && ci < 510) {
                classname[ci++] = (sig[si] == '/') ? '.' : sig[si];
                si++;
            }
            classname[ci] = '\0';

            uint16_t nlen = (uint16_t)strlen(classname);
            /* Check if fits in payload */
            if (off + 2 + nlen > JVMMON_MAX_PAYLOAD - 20) {
                /* Send current batch */
                protocol_encode_u16(msg_payload + count_offset, (uint16_t)match_count);
                agent_send_message(JVMMON_MSG_CLASS_INFO, msg_payload, (uint32_t)off);

                /* Start new batch */
                off = 0;
                off += protocol_encode_u64(msg_payload + off, jvmmon_time_millis());
                count_offset = off;
                off += protocol_encode_u16(msg_payload + off, 0);
                match_count = 0;
            }

            off += protocol_encode_string(msg_payload + off, classname, nlen);
            match_count++;
        }

        (*jvmti)->Deallocate(jvmti, (unsigned char *)sig);
        (*env)->DeleteLocalRef(env, classes[i]); /* prevent JNI local ref overflow */
    }

    /* Send final batch */
    if (match_count > 0) {
        protocol_encode_u16(msg_payload + count_offset, (uint16_t)match_count);
        agent_send_message(JVMMON_MSG_CLASS_INFO, msg_payload, (uint32_t)off);
    }

    (*jvmti)->Deallocate(jvmti, (unsigned char *)classes);
    LOG_INFO("Listed %d matching classes (of %d total)", match_count, (int)class_count);
}

/**
 * Handle GET_CLASS command: return bytecode of a specific class.
 * Payload: u16(nameLen) + utf8(className)
 * Response: MSG_DEBUG_CLASS_BYTES with class bytecode.
 */
static void handle_get_class_bytes(jvmmon_agent_t *agent, const uint8_t *payload, uint32_t len) {
    jvmtiEnv *jvmti = agent->jvmti;
    char classname[512] = {0};
    char classname_slash[512] = {0};

    if (len < 2) return;
    uint16_t nlen = (uint16_t)((payload[0] << 8) | payload[1]);
    if (nlen == 0 || (uint32_t)nlen + 2 > len || nlen >= sizeof(classname)) return;
    memcpy(classname, payload + 2, nlen);
    classname[nlen] = '\0';

    /* Convert to slash-separated for JVM lookup */
    {
        int i;
        for (i = 0; classname[i]; i++) {
            classname_slash[i] = (classname[i] == '.') ? '/' : classname[i];
        }
        classname_slash[i] = '\0';
    }

    LOG_INFO("Getting bytecode for: %s", classname);

    /* Find the class among loaded classes */
    jclass *classes = NULL;
    jint class_count = 0;
    (*jvmti)->GetLoadedClasses(jvmti, &class_count, &classes);
    if (classes == NULL) return;

    JNIEnv *env;
    if ((*agent->jvm)->GetEnv(agent->jvm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        (*jvmti)->Deallocate(jvmti, (unsigned char *)classes);
        return;
    }

    int i;
    for (i = 0; i < class_count; i++) {
        char *sig = NULL;
        (*jvmti)->GetClassSignature(jvmti, classes[i], &sig, NULL);
        if (sig == NULL) continue;

        /* Match: Lcom/myapp/Foo; */
        char expected[520];
        snprintf(expected, sizeof(expected), "L%s;", classname_slash);

        if (strcmp(sig, expected) == 0) {
            (*jvmti)->Deallocate(jvmti, (unsigned char *)sig);

            /* Get bytecode via JVMTI GetClassFileVersion/GetBytecodes — not available.
             * Use Retransform trick or ClassFileLoadHook. For now, send a placeholder
             * indicating the class exists but bytecode requires retransform capability. */
            /* Try to get bytecodes via retransform (requires can_retransform_classes) */
            /* This is complex — for now send class name confirmation */
            uint8_t resp[JVMMON_MAX_PAYLOAD];
            int off = 0;
            off += protocol_encode_u64(resp + off, jvmmon_time_millis());
            off += protocol_encode_string(resp + off, classname, (uint16_t)strlen(classname));
            off += protocol_encode_u32(resp + off, 0); /* bytecode length = 0 (not available via JVMTI) */
            agent_send_message(0xD1, resp, (uint32_t)off); /* MSG_DEBUG_CLASS_BYTES */

            (*jvmti)->Deallocate(jvmti, (unsigned char *)classes);
            return;
        }
        (*jvmti)->Deallocate(jvmti, (unsigned char *)sig);
        (*env)->DeleteLocalRef(env, classes[i]);
    }

    (*jvmti)->Deallocate(jvmti, (unsigned char *)classes);
    LOG_INFO("Class not found: %s", classname);
}

static jvmmon_thread_t g_detach_thread;

/* DETACH runs on its own thread: agent_shutdown() joins the transport threads,
 * and the command arrives on the recv thread (it cannot join itself). */
static void *detach_thread_fn(void *arg) {
    jvmmon_agent_t *agent = (jvmmon_agent_t *)arg;
    JavaVM *vm = agent->jvm;  /* copy: g_agent may be wiped by a re-attach once the stop is done */
    JNIEnv *env = NULL;
    JavaVMAttachArgs args;
    int attached;

    /* Module deactivation calls JVMTI, which needs an attached thread */
    args.version = JNI_VERSION_1_6;
    args.name = (char *)"JVMMonitor-Detach";
    args.group = NULL;
    attached = ((*vm)->AttachCurrentThreadAsDaemon(vm, (void **)&env, &args) == JNI_OK);

    agent_shutdown(agent);

    if (attached) (*vm)->DetachCurrentThread(vm);
    return NULL;
}

/* Push a JNI local frame for a command handler (the recv thread is a long-lived
 * attached thread: local refs would otherwise accumulate until it detaches). */
static JNIEnv *command_frame_push(jvmmon_agent_t *agent) {
    JNIEnv *env = NULL;
    if ((*agent->jvm)->GetEnv(agent->jvm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) return NULL;
    if ((*env)->PushLocalFrame(env, 64) != 0) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        return NULL;
    }
    return env;
}

static void command_frame_pop(JNIEnv *env) {
    if (env == NULL) return;
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->PopLocalFrame(env, NULL);
}

static void on_command(uint8_t cmd_type, const uint8_t *payload,
                       uint32_t payload_len, void *user_data) {
    jvmmon_agent_t *agent = (jvmmon_agent_t *)user_data;
    JNIEnv *frame_env;

    if (cmd_type == JVMMON_CMD_DETACH) {
        LOG_INFO("Received DETACH command — shutting down agent");
        if (jvmmon_thread_create(&g_detach_thread, detach_thread_fn, agent) == 0) {
            jvmmon_thread_detach(&g_detach_thread);
        } else {
            /* Fallback: transport_stop() skips joining the calling thread */
            agent_shutdown(agent);
        }
        return;
    }

    /* Debug commands: list classes, get class bytecode */
    if (cmd_type == 0x27) { /* DEBUG_CMD_LIST_CLASSES */
        frame_env = command_frame_push(agent);
        handle_list_classes(agent, payload, payload_len);
        command_frame_pop(frame_env);
        return;
    }
    if (cmd_type == 0x26) { /* DEBUG_CMD_GET_CLASS */
        frame_env = command_frame_push(agent);
        handle_get_class_bytes(agent, payload, payload_len);
        command_frame_pop(frame_env);
        return;
    }

    /* JMX browser: list MBeans (response: MSG_JMX_DATA, subtype MBEAN_LIST) */
    if (cmd_type == 0x33) { /* DIAG_CMD_JMX_LIST_MBEANS */
        if (agent->jmx_reader) {
            frame_env = command_frame_push(agent);
            jmx_reader_send_mbean_list(agent->jmx_reader);
            command_frame_pop(frame_env);
        }
        return;
    }
    /* JMX browser: attributes of one MBean. Payload: u16 nameLen + UTF-8 name.
     * Response: MSG_JMX_DATA, subtype MBEAN_ATTRS */
    if (cmd_type == 0x34) { /* DIAG_CMD_JMX_GET_ATTRS */
        if (agent->jmx_reader && payload_len >= 2) {
            char name[1024];
            uint16_t nlen = protocol_decode_u16(payload);
            if (nlen > 0 && (uint32_t)nlen + 2 <= payload_len && nlen < sizeof(name)) {
                memcpy(name, payload + 2, nlen);
                name[nlen] = '\0';
                frame_env = command_frame_push(agent);
                jmx_reader_send_mbean_attrs(agent->jmx_reader, name);
                command_frame_pop(frame_env);
            }
        }
        return;
    }

    if (agent->module_registry) {
        module_registry_handle_command(agent->module_registry,
                                       cmd_type, payload, payload_len);
    }
}

/** Full agent shutdown: stop all modules, close transport, set dormant. */
static void agent_shutdown(jvmmon_agent_t *agent) {
    /* Claim the stop BEFORE clearing running: a re-attach (agent_init) that sees
     * running == 0 then always finds g_stop_state == 1 and waits, instead of
     * wiping g_agent while this detach is still running. */
    if (jvmmon_atomic_cas(&g_stop_state, 0, 1) != 0) return;
    jvmmon_atomic_store(&agent->running, 0);
    LOG_INFO("Stopping all modules...");

    agent_stop_owned(agent, "Agent shutdown complete — dormant (zero overhead, memory released)", 1);
}

/* ── Transport thread hooks: attach send/recv threads to the JVM ── */

static int transport_thread_attach(const char *thread_name, void *user_data) {
    (void)user_data;
    /* Daemon: must never keep the JVM alive */
    if (agent_attach_thread(thread_name, NULL) != 0) {
        LOG_ERROR("Transport thread %s: failed to attach to JVM", thread_name);
        return -1;
    }
    return 0;
}

static void transport_thread_detach(void *user_data) {
    (void)user_data;
    /* g_vm, not agent->jvm: a re-attach may have wiped g_agent by now */
    if (g_vm != NULL) (*g_vm)->DetachCurrentThread(g_vm);
}

/* ── Agent init (shared between OnLoad and OnAttach) ── */

static jint agent_init(JavaVM *vm, char *options, jboolean is_onload) {
    jvmtiEnv *jvmti;
    jvmtiError err;
    jvmtiCapabilities caps;
    jvmtiEventCallbacks callbacks;

    /* If agent is already running, ignore duplicate attach.
     * If agent was shutdown (detach), allow re-init with new options. */
    if (jvmmon_atomic_load(&g_agent.running)) {
        LOG_INFO("Agent already running, ignoring duplicate attach");
        return JNI_OK;
    }
    /* Agent was previously shut down — will be re-initialized below.
     * Wait for a DETACH still in progress before wiping the agent state. */
    while (jvmmon_atomic_load(&g_stop_state) == 1) {
        jvmmon_sleep_ms(10);
    }

    memset(&g_agent, 0, sizeof(g_agent));
    jvmmon_atomic_store(&g_stop_state, 0);
    jvmmon_atomic_store(&g_released, 0);
    g_agent.jvm = vm;
    g_vm = vm;
    g_agent.is_onload = is_onload;

    /* Init platform */
    jvmmon_socket_init();

    /* Parse options */
    parse_options(&g_agent, options);

    /* Init logging */
    jvmmon_log_init(g_agent.log_level,
                     g_agent.log_file[0] ? g_agent.log_file : NULL);

    /* Banner */
    fprintf(stdout, "JVMMonitor Agent v%s\n", JVMMON_VERSION_STRING);
    fprintf(stdout, "  Port: %d | Log: %s | Mode: %s | PID: %d\n",
            g_agent.collector_port,
            g_agent.log_level == JVMMON_LOG_ERROR ? "ERROR" :
            g_agent.log_level == JVMMON_LOG_INFO ? "INFO" :
            g_agent.log_level == JVMMON_LOG_SUPPORT ? "SUPPORT" : "DEBUG",
            is_onload ? "OnLoad" : "OnAttach",
            jvmmon_getpid());
    fflush(stdout);

    LOG_INFO("Agent v%s starting (port=%d, mode=%s, pid=%d)",
             JVMMON_VERSION_STRING, g_agent.collector_port,
             is_onload ? "OnLoad" : "OnAttach", jvmmon_getpid());

    /* Get JVMTI environment */
    if ((*vm)->GetEnv(vm, (void **)&jvmti, JVMTI_VERSION_1_0) != JNI_OK) {
        LOG_ERROR("Failed to get JVMTI environment");
        return JNI_ERR;
    }
    g_agent.jvmti = jvmti;

    /* Detect JVM version */
    g_agent.jvm_version = detect_jvm_version(jvmti, vm);
    LOG_INFO("JVM version detected: %d", g_agent.jvm_version);

    /* Request capabilities (graceful degradation) */
    memset(&caps, 0, sizeof(caps));
    caps.can_generate_garbage_collection_events = 1;
    caps.can_get_current_thread_cpu_time = 1;
    caps.can_get_thread_cpu_time = 1;
    caps.can_tag_objects = 1;
    caps.can_get_source_file_name = 1;
    caps.can_get_line_numbers = 1;
    caps.can_generate_compiled_method_load_events = 1;
    caps.can_generate_exception_events = 1;
    caps.can_generate_monitor_events = 1;
    caps.can_access_local_variables = 1;
    caps.can_generate_breakpoint_events = 1;
    caps.can_generate_single_step_events = 1;
    caps.can_get_bytecodes = 1;
    caps.can_get_monitor_info = 1;
    caps.can_redefine_classes = 1;
    caps.can_generate_resource_exhaustion_heap_events = 1;
    caps.can_generate_resource_exhaustion_threads_events = 1;
    if (is_onload) {
        caps.can_generate_all_class_hook_events = 1;
        caps.can_retransform_classes = 1;
    }

    err = (*jvmti)->AddCapabilities(jvmti, &caps);
    if (err != JVMTI_ERROR_NONE) {
        LOG_INFO("Full capabilities not available (err=%d), retrying with basic set", (int)err);
        /* Retry with minimal capabilities — add one by one, skip unavailable */
        memset(&caps, 0, sizeof(caps));
        jvmtiCapabilities try_caps;
        int cap_count = 0;

        /* Try each capability individually — some may not be available on late attach */
        memset(&try_caps, 0, sizeof(try_caps));
        try_caps.can_generate_garbage_collection_events = 1;
        if ((*jvmti)->AddCapabilities(jvmti, &try_caps) == JVMTI_ERROR_NONE) { cap_count++; caps.can_generate_garbage_collection_events = 1; }

        memset(&try_caps, 0, sizeof(try_caps));
        try_caps.can_get_current_thread_cpu_time = 1;
        if ((*jvmti)->AddCapabilities(jvmti, &try_caps) == JVMTI_ERROR_NONE) { cap_count++; caps.can_get_current_thread_cpu_time = 1; }

        memset(&try_caps, 0, sizeof(try_caps));
        try_caps.can_get_thread_cpu_time = 1;
        if ((*jvmti)->AddCapabilities(jvmti, &try_caps) == JVMTI_ERROR_NONE) { cap_count++; caps.can_get_thread_cpu_time = 1; }

        memset(&try_caps, 0, sizeof(try_caps));
        try_caps.can_get_source_file_name = 1;
        if ((*jvmti)->AddCapabilities(jvmti, &try_caps) == JVMTI_ERROR_NONE) { cap_count++; caps.can_get_source_file_name = 1; }

        memset(&try_caps, 0, sizeof(try_caps));
        try_caps.can_get_line_numbers = 1;
        if ((*jvmti)->AddCapabilities(jvmti, &try_caps) == JVMTI_ERROR_NONE) { cap_count++; caps.can_get_line_numbers = 1; }

        memset(&try_caps, 0, sizeof(try_caps));
        try_caps.can_tag_objects = 1;
        if ((*jvmti)->AddCapabilities(jvmti, &try_caps) == JVMTI_ERROR_NONE) { cap_count++; caps.can_tag_objects = 1; }

        memset(&try_caps, 0, sizeof(try_caps));
        try_caps.can_generate_compiled_method_load_events = 1;
        if ((*jvmti)->AddCapabilities(jvmti, &try_caps) == JVMTI_ERROR_NONE) { cap_count++; caps.can_generate_compiled_method_load_events = 1; }

        memset(&try_caps, 0, sizeof(try_caps));
        try_caps.can_generate_exception_events = 1;
        if ((*jvmti)->AddCapabilities(jvmti, &try_caps) == JVMTI_ERROR_NONE) { cap_count++; caps.can_generate_exception_events = 1; }

        memset(&try_caps, 0, sizeof(try_caps));
        try_caps.can_generate_resource_exhaustion_heap_events = 1;
        if ((*jvmti)->AddCapabilities(jvmti, &try_caps) == JVMTI_ERROR_NONE) { cap_count++; caps.can_generate_resource_exhaustion_heap_events = 1; }

        memset(&try_caps, 0, sizeof(try_caps));
        try_caps.can_generate_resource_exhaustion_threads_events = 1;
        if ((*jvmti)->AddCapabilities(jvmti, &try_caps) == JVMTI_ERROR_NONE) { cap_count++; caps.can_generate_resource_exhaustion_threads_events = 1; }

        if (cap_count == 0) {
            LOG_ERROR("Failed to add any JVMTI capabilities — agent cannot function");
            return JNI_ERR;
        }
        LOG_INFO("Running with %d capabilities (some features may be limited)", cap_count);
    } else {
        LOG_INFO("Full JVMTI capabilities acquired (debugger, monitor, redefine available)");
    }

    /* Set callbacks */
    memset(&callbacks, 0, sizeof(callbacks));
    callbacks.GarbageCollectionStart = cb_gc_start;
    callbacks.GarbageCollectionFinish = cb_gc_finish;
    callbacks.ThreadStart = cb_thread_start;
    callbacks.ThreadEnd = cb_thread_end;
    callbacks.VMInit = cb_vm_init;
    callbacks.VMDeath = cb_vm_death;
    callbacks.Exception = cb_exception;
    callbacks.ExceptionCatch = cb_exception_catch;
    callbacks.CompiledMethodLoad = cb_compiled_method_load;
    callbacks.CompiledMethodUnload = cb_compiled_method_unload;
    callbacks.MonitorContendedEnter = cb_monitor_contended_enter;
    callbacks.MonitorContendedEntered = cb_monitor_contended_entered;
    callbacks.ResourceExhausted = cb_resource_exhausted;
    callbacks.ClassLoad = cb_class_load;
    callbacks.ClassPrepare = cb_class_prepare;

    err = (*jvmti)->SetEventCallbacks(jvmti, &callbacks, (jint)sizeof(callbacks));
    if (err != JVMTI_ERROR_NONE) {
        LOG_ERROR("Failed to set JVMTI callbacks (err=%d)", (int)err);
        return JNI_ERR;
    }

    /* Enable core events (always on) */
    (*jvmti)->SetEventNotificationMode(jvmti, JVMTI_ENABLE, JVMTI_EVENT_VM_INIT, NULL);
    (*jvmti)->SetEventNotificationMode(jvmti, JVMTI_ENABLE, JVMTI_EVENT_VM_DEATH, NULL);
    (*jvmti)->SetEventNotificationMode(jvmti, JVMTI_ENABLE, JVMTI_EVENT_GARBAGE_COLLECTION_START, NULL);
    (*jvmti)->SetEventNotificationMode(jvmti, JVMTI_ENABLE, JVMTI_EVENT_GARBAGE_COLLECTION_FINISH, NULL);
    (*jvmti)->SetEventNotificationMode(jvmti, JVMTI_ENABLE, JVMTI_EVENT_THREAD_START, NULL);
    (*jvmti)->SetEventNotificationMode(jvmti, JVMTI_ENABLE, JVMTI_EVENT_THREAD_END, NULL);
    /* OutOfMemoryError / thread exhaustion dump (needs a resource_exhaustion capability) */
    if (caps.can_generate_resource_exhaustion_heap_events ||
        caps.can_generate_resource_exhaustion_threads_events) {
        (*jvmti)->SetEventNotificationMode(jvmti, JVMTI_ENABLE, JVMTI_EVENT_RESOURCE_EXHAUSTED, NULL);
    }

    /* Init ring buffer */
    g_agent.ring = (ring_buffer_t *)jvmmon_calloc(1, sizeof(ring_buffer_t));
    if (g_agent.ring == NULL) {
        LOG_ERROR("Failed to allocate ring buffer");
        return JNI_ERR;
    }
    if (ring_buffer_init(g_agent.ring) != 0) {
        LOG_ERROR("Failed to initialize ring buffer");
        jvmmon_free(g_agent.ring);
        return JNI_ERR;
    }

    /* METHOD_INFO cache used by the send thread (CPU sample / exception frames) */
    if (mc_init(&g_mcache) == 0) {
        jvmmon_atomic_store(&g_mcache_ready, 1);
    } else {
        LOG_ERROR("Failed to allocate method cache: method names will not be resolved");
    }

    /* Init transport */
    transport_init(&g_agent.transport, g_agent.ring, g_agent.collector_port);
    strncpy(g_agent.transport.bind_addr, g_agent.bind_addr, sizeof(g_agent.transport.bind_addr) - 1);
    g_agent.transport.bind_addr[sizeof(g_agent.transport.bind_addr) - 1] = '\0';
    transport_set_presend_hook(&g_agent.transport, method_info_presend, &g_agent);
    transport_set_command_callback(&g_agent.transport, on_command, &g_agent);
    transport_set_thread_hooks(&g_agent.transport, transport_thread_attach,
                               transport_thread_detach, &g_agent);

    jvmmon_atomic_store(&g_agent.running, 1);

    /* If late attach, VM is already initialized */
    if (!is_onload) {
        JNIEnv *env;
        if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) == JNI_OK) {
            LOG_INFO("Late attach: triggering VM init sequence");
            cb_vm_init(jvmti, env, NULL);
        }
    }

    return JNI_OK;
}

/* ── Exported entry points ──────────────────────────── */

JVMMON_EXPORT jint JNICALL Agent_OnLoad(JavaVM *vm, char *options, void *reserved) {
    (void)reserved;
    return agent_init(vm, options, JNI_TRUE);
}

JVMMON_EXPORT jint JNICALL Agent_OnAttach(JavaVM *vm, char *options, void *reserved) {
    (void)reserved;
    return agent_init(vm, options, JNI_FALSE);
}

JVMMON_EXPORT void JNICALL Agent_OnUnload(JavaVM *vm) {
    (void)vm;
    LOG_INFO("Agent_OnUnload called");
}
