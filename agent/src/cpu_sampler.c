/*
 * JVMMonitor - CPU Sampler Implementation
 * Uses AsyncGetCallTrace for safepoint-bias-free CPU profiling.
 * On Linux: SIGPROF timer. On Windows: periodic GetThreadContext.
 */
#include "jvmmon/cpu_sampler.h"
#include "jvmmon/log.h"
#include "jvmmon/protocol.h"
#include "jvmmon/thread_monitor.h"
#include <string.h>

#ifndef _WIN32
#include <sys/time.h>
#include <signal.h>
#include <ucontext.h>
#endif

/* ── Java thread id of sampled threads (Linux) ───────── */

#ifndef _WIN32

/* initial-exec TLS: accessing it never calls __tls_get_addr (which may
 * allocate), so it is async-signal-safe inside the SIGPROF handler. */
static __thread int64_t tls_java_tid __attribute__((tls_model("initial-exec"))) = 0;

#define ENV_MAP_SLOTS  4096   /* power of 2 */
#define ENV_MAP_PROBES 32

/* Seqlock-protected open-addressing map: the writer makes env_map_seq odd while
 * it rewrites the table; a reader that sees an odd or changed sequence gives up
 * (returns 0) instead of waiting, so the signal handler never blocks. */
static volatile uintptr_t env_map_keys[ENV_MAP_SLOTS];
static volatile int64_t   env_map_vals[ENV_MAP_SLOTS];
static volatile int32_t   env_map_seq = 0;

static uint32_t env_map_hash(uintptr_t k) {
    uint64_t x = (uint64_t)k;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return (uint32_t)x & (ENV_MAP_SLOTS - 1);
}

void cpu_sampler_set_current_java_thread_id(jlong id) {
    tls_java_tid = (int64_t)id;
}

jlong cpu_sampler_current_java_thread_id(void) {
    return (jlong)tls_java_tid;
}

void cpu_sampler_update_env_map(const uintptr_t *envs, const int64_t *ids, int n) {
    int i;
    jvmmon_atomic_add(&env_map_seq, 1);           /* odd: update in progress */
    for (i = 0; i < ENV_MAP_SLOTS; i++) env_map_keys[i] = 0;
    for (i = 0; i < n; i++) {
        uint32_t h = env_map_hash(envs[i]);
        int p;
        if (envs[i] == 0) continue;
        for (p = 0; p < ENV_MAP_PROBES; p++) {
            uint32_t s = (h + (uint32_t)p) & (ENV_MAP_SLOTS - 1);
            if (env_map_keys[s] == 0 || env_map_keys[s] == envs[i]) {
                env_map_vals[s] = ids[i];
                env_map_keys[s] = envs[i];
                break;
            }
        }
    }
    jvmmon_atomic_add(&env_map_seq, 1);           /* even: stable */
}

int64_t cpu_sampler_lookup_java_thread_id(const void *env) {
    int32_t s1, s2;
    int64_t val = 0;
    uintptr_t key = (uintptr_t)env;
    uint32_t h;
    int p;

    if (tls_java_tid != 0) return tls_java_tid;
    if (key == 0) return 0;
    s1 = jvmmon_atomic_load(&env_map_seq);
    if (s1 & 1) return 0;
    h = env_map_hash(key);
    for (p = 0; p < ENV_MAP_PROBES; p++) {
        uint32_t s = (h + (uint32_t)p) & (ENV_MAP_SLOTS - 1);
        uintptr_t k = env_map_keys[s];
        if (k == key) { val = env_map_vals[s]; break; }
        if (k == 0) break;
    }
    s2 = jvmmon_atomic_load(&env_map_seq);
    return (s1 == s2) ? val : 0;
}

#else /* _WIN32 */

void cpu_sampler_set_current_java_thread_id(jlong id) { (void)id; }
jlong cpu_sampler_current_java_thread_id(void) { return 1; /* not used on Windows */ }
void cpu_sampler_update_env_map(const uintptr_t *envs, const int64_t *ids, int n) {
    (void)envs; (void)ids; (void)n;
}
int64_t cpu_sampler_lookup_java_thread_id(const void *env) { (void)env; return 0; }

#endif /* !_WIN32 */

/* ── SIGPROF handler (Linux) ────────────────────────── */

#ifndef _WIN32

/* Spinlock to prevent SPSC ring buffer corruption when SIGPROF
 * interrupts a thread that is already inside ring_buffer_push. */
static volatile int32_t sampler_lock = 0;

static void sigprof_handler(int sig, siginfo_t *info, void *ucontext) {
    jvmmon_agent_t *agent = agent_get();
    (void)sig;
    (void)info;

    if (agent->asgct == NULL) return;
    if (!jvmmon_atomic_load(&agent->running)) return;

    /* Acquire spinlock — if re-entrant (interrupted during push), skip sample */
    if (jvmmon_atomic_cas(&sampler_lock, 0, 1) != 0) return;

    JNIEnv *env;
    if ((*agent->jvm)->GetEnv(agent->jvm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
        jvmmon_atomic_store(&sampler_lock, 0);
        return;
    }

    ASGCT_CallFrame frames[CPU_SAMPLER_MAX_FRAMES];
    ASGCT_CallTrace trace;
    trace.env_id = env;
    trace.num_frames = CPU_SAMPLER_MAX_FRAMES;
    trace.frames = frames;

    agent->asgct(&trace, CPU_SAMPLER_MAX_FRAMES, ucontext);

    if (trace.num_frames <= 0) {
        jvmmon_atomic_store(&sampler_lock, 0);
        return;
    }

    /* Encode CPU sample message */
    uint8_t payload[JVMMON_MAX_PAYLOAD];
    int off = 0;
    int i;

    off += protocol_encode_u64(payload + off, jvmmon_time_millis());
    /* java.lang.Thread.getId() like every other message (0 = unknown thread) */
    off += protocol_encode_u64(payload + off, (uint64_t)cpu_sampler_lookup_java_thread_id(env));
    off += protocol_encode_u16(payload + off, (uint16_t)trace.num_frames);

    for (i = 0; i < trace.num_frames && off < (int)(JVMMON_MAX_PAYLOAD - 12); i++) {
        off += protocol_encode_u64(payload + off, (uint64_t)(uintptr_t)frames[i].method_id);
        off += protocol_encode_i32(payload + off, frames[i].lineno);
    }

    /* Signal context: never spin on the producer lock, drop the sample if held */
    agent_send_message_try(JVMMON_MSG_CPU_SAMPLE, payload, (uint32_t)off);
    jvmmon_atomic_store(&sampler_lock, 0);
}

#endif /* !_WIN32 */

/* ── Timer thread ───────────────────────────────────── */

static void *sampler_thread_fn(void *arg) {
    cpu_sampler_t *cs = (cpu_sampler_t *)arg;
    jvmmon_agent_t *agent = cs->agent;
    JNIEnv *env;

    /* Attach this native thread to the JVM (required for JVMTI calls) */
    if (agent_attach_thread("JVMMonitor-CpuSampler", &env) != 0) {
        LOG_ERROR("CPU sampler: failed to attach to JVM");
        return NULL;
    }

#ifndef _WIN32
    /* Linux: actual sampling happens in SIGPROF handler (async, no safepoint).
     * This thread only needs to stay alive to keep the JVM attachment valid.
     * No need for GetAllThreads/GetThreadInfo — that was wasted work. */
    while (jvmmon_atomic_load(&cs->running)) {
        if (!jvmmon_atomic_load(&agent->running)) break;
        jvmmon_sleep_while(&cs->running, cs->interval_ms);
    }
#else
    /* Windows: use JVMTI GetStackTrace as fallback (safepoint-biased but functional) */
    while (jvmmon_atomic_load(&cs->running)) {
        if (!jvmmon_atomic_load(&agent->running)) break;

        jthread *threads = NULL;
        jint thread_count = 0;
        jvmtiError err;

        /* Local frame per iteration: GetAllThreads returns jthread local refs
         * that would otherwise accumulate forever on this attached thread. */
        if ((*env)->PushLocalFrame(env, 64) != 0) {
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
            jvmmon_sleep_while(&cs->running, cs->interval_ms);
            continue;
        }

        err = (*agent->jvmti)->GetAllThreads(agent->jvmti, &thread_count, &threads);
        if (err == JVMTI_ERROR_NONE && threads != NULL) {
            int i;
            for (i = 0; i < thread_count; i++) {
                jvmtiFrameInfo frame_buf[CPU_SAMPLER_MAX_FRAMES];
                jint frame_count = 0;

                err = (*agent->jvmti)->GetStackTrace(agent->jvmti, threads[i],
                          0, CPU_SAMPLER_MAX_FRAMES, frame_buf, &frame_count);
                if (err == JVMTI_ERROR_NONE && frame_count > 0) {
                    uint8_t payload[JVMMON_MAX_PAYLOAD];
                    int off = 0;
                    int j;

                    off += protocol_encode_u64(payload + off, jvmmon_time_millis());
                    off += protocol_encode_u64(payload + off,
                               (uint64_t)thread_monitor_java_thread_id(env, threads[i]));
                    off += protocol_encode_u16(payload + off, (uint16_t)frame_count);

                    for (j = 0; j < frame_count && off < (int)(JVMMON_MAX_PAYLOAD - 12); j++) {
                        off += protocol_encode_u64(payload + off,
                                   (uint64_t)(uintptr_t)frame_buf[j].method);
                        off += protocol_encode_i32(payload + off,
                                   (int32_t)frame_buf[j].location);
                    }

                    agent_send_message(JVMMON_MSG_CPU_SAMPLE, payload, (uint32_t)off);
                }
            }
            (*agent->jvmti)->Deallocate(agent->jvmti, (unsigned char *)threads);
        }
        (*env)->PopLocalFrame(env, NULL);

        jvmmon_sleep_while(&cs->running, cs->interval_ms);
    }
#endif

    (*agent->jvm)->DetachCurrentThread(agent->jvm);
    return NULL;
}

/* ── Public API ─────────────────────────────────────── */

cpu_sampler_t *cpu_sampler_create(jvmmon_agent_t *agent, int interval_ms) {
    cpu_sampler_t *cs = (cpu_sampler_t *)jvmmon_calloc(1, sizeof(cpu_sampler_t));
    if (cs == NULL) return NULL;
    cs->agent = agent;
    cs->interval_ms = interval_ms > 0 ? interval_ms : 10;
    cs->running = 0;
    return cs;
}

int cpu_sampler_start(cpu_sampler_t *cs) {
    jvmmon_atomic_store(&cs->running, 1);

#ifndef _WIN32
    /* Install SIGPROF handler */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = sigprof_handler;
    sa.sa_flags = SA_RESTART | SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGPROF, &sa, NULL);

    /* Set up interval timer for SIGPROF */
    struct itimerval timer;
    timer.it_interval.tv_sec = cs->interval_ms / 1000;
    timer.it_interval.tv_usec = (cs->interval_ms % 1000) * 1000;
    timer.it_value = timer.it_interval;
    if (setitimer(ITIMER_PROF, &timer, NULL) != 0) {
        LOG_ERROR("CPU sampler: setitimer(ITIMER_PROF, %d ms) failed", cs->interval_ms);
    }
#endif

    return jvmmon_thread_create(&cs->timer_thread, sampler_thread_fn, cs);
}

void cpu_sampler_stop(cpu_sampler_t *cs) {
    jvmmon_atomic_store(&cs->running, 0);

#ifndef _WIN32
    /* Stop SIGPROF timer */
    struct itimerval timer;
    memset(&timer, 0, sizeof(timer));
    setitimer(ITIMER_PROF, &timer, NULL);

    /* Ignore (do not restore SIG_DFL): a SIGPROF still pending after the timer
     * is disarmed would otherwise terminate the JVM. */
    signal(SIGPROF, SIG_IGN);
#endif

    jvmmon_thread_join(&cs->timer_thread);
}

void cpu_sampler_destroy(cpu_sampler_t *cs) {
    if (cs != NULL) {
        jvmmon_free(cs);
    }
}
