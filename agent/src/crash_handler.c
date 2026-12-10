/*
 * JVMMonitor - Crash Handler Implementation (Production)
 * Writes a diagnostic dump file (agent config, thread dump, OS info):
 *  - on JVMTI ResourceExhausted (OutOfMemoryError, native thread exhaustion):
 *    jvmmonitor-oom-<timestamp>.txt, at most one per OOM_DUMP_MIN_INTERVAL_SEC;
 *  - on VMDeath only when the agent option shutdowndump=true is set:
 *    jvmmonitor-crash-<timestamp>.txt (a normal JVM exit writes nothing).
 *
 * No fatal-signal handlers (SIGSEGV/SIGBUS/SIGFPE/SIGILL/SIGABRT) are installed:
 * HotSpot uses SIGSEGV/SIGBUS internally (implicit null checks, stack banging,
 * safepoint polls) and replacing its handlers turns ordinary Java exceptions
 * into process crashes. Real JVM crashes are reported by HotSpot (hs_err_pid).
 *
 * VMDeath handler can use full stdio since it runs in normal context.
 */
#include "jvmmon/crash_handler.h"
#include "jvmmon/log.h"
#include "jvmmon/protocol.h"
#include "jvmmon/method_cache.h"
#include <string.h>
#include <stdio.h>
#include <time.h>

/* ── VMDeath dump (full stdio available) ─────────── */

static void write_dump(crash_handler_t *ch, const char *prefix, const char *reason) {
    char filename[1100];
    time_t now = time(NULL);
    struct tm tm_buf;
    struct tm *tm;

#ifdef _WIN32
    tm = (localtime_s(&tm_buf, &now) == 0) ? &tm_buf : NULL;
#else
    tm = localtime_r(&now, &tm_buf);
#endif
    if (tm != NULL) {
        snprintf(filename, sizeof(filename), "%s%s-%04d%02d%02d-%02d%02d%02d.txt",
                 ch->dump_path, prefix,
                 tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday,
                 tm->tm_hour, tm->tm_min, tm->tm_sec);
    } else {
        snprintf(filename, sizeof(filename), "%s%s-unknown.txt", ch->dump_path, prefix);
    }

    FILE *f = fopen(filename, "w");
    if (f == NULL) {
        LOG_ERROR("Crash handler: failed to open dump file %s", filename);
        return;
    }

    fprintf(f, "=== JVMMonitor Crash Dump v1.3.0 ===\n");
    fprintf(f, "Reason: %s\n", reason);
    fprintf(f, "PID: %d\n", (int)jvmmon_getpid());
    char hostname[256] = {0};
    jvmmon_gethostname(hostname, sizeof(hostname));
    fprintf(f, "Host: %s\n", hostname);

    /* Agent config */
    fprintf(f, "\n=== Agent Configuration ===\n");
    fprintf(f, "Port: %d\n", ch->agent->collector_port);
    fprintf(f, "Sample interval: %d ms\n", ch->agent->sample_interval_ms);
    fprintf(f, "Monitor interval: %d ms\n", ch->agent->monitor_interval_ms);
    fprintf(f, "JVM version: %d\n", ch->agent->jvm_version);
    fprintf(f, "Mode: %s\n", ch->agent->is_onload ? "Agent_OnLoad" : "Agent_OnAttach");

    /* Thread dump */
    jvmtiEnv *jvmti = ch->agent->jvmti;
    if (jvmti != NULL) {
        jthread *threads = NULL;
        jint thread_count = 0;
        jvmtiError err = (*jvmti)->GetAllThreads(jvmti, &thread_count, &threads);

        fprintf(f, "\n=== Thread Dump (%d threads) ===\n", (int)thread_count);
        if (err == JVMTI_ERROR_NONE && threads != NULL) {
            int i;
            for (i = 0; i < thread_count && i < 200; i++) {
                jvmtiThreadInfo info;
                memset(&info, 0, sizeof(info));
                (*jvmti)->GetThreadInfo(jvmti, threads[i], &info);

                jint state = 0;
                (*jvmti)->GetThreadState(jvmti, threads[i], &state);

                const char *state_str = "UNKNOWN";
                if (state & JVMTI_THREAD_STATE_RUNNABLE) state_str = "RUNNABLE";
                else if (state & JVMTI_THREAD_STATE_BLOCKED_ON_MONITOR_ENTER) state_str = "BLOCKED";
                else if (state & JVMTI_THREAD_STATE_WAITING) state_str = "WAITING";
                else if (state & JVMTI_THREAD_STATE_TERMINATED) state_str = "TERMINATED";

                fprintf(f, "\"%s\" %s%s\n",
                        info.name ? info.name : "?", state_str,
                        info.is_daemon ? " daemon" : "");

                jvmtiFrameInfo frames[32];
                jint frame_count = 0;
                (*jvmti)->GetStackTrace(jvmti, threads[i], 0, 32, frames, &frame_count);
                int j;
                for (j = 0; j < frame_count; j++) {
                    char csig[256] = {0}, cname[256] = {0}, mname[256] = {0};
                    int32_t line;
                    agent_resolve_method(frames[j].method, csig, 256, mname, 256, NULL, 0);
                    mc_sig_to_java_name(csig, cname, (int)sizeof(cname));
                    line = agent_location_to_line(frames[j].method, frames[j].location);
                    if (line >= 0) fprintf(f, "    at %s.%s:%d\n", cname, mname, (int)line);
                    else fprintf(f, "    at %s.%s\n", cname, mname);
                }
                fprintf(f, "\n");

                if (info.name) (*jvmti)->Deallocate(jvmti, (unsigned char *)info.name);
            }
            (*jvmti)->Deallocate(jvmti, (unsigned char *)threads);
        }
    }

    /* OS info */
#ifndef _WIN32
    fprintf(f, "=== OS Info ===\n");
    FILE *status = fopen("/proc/self/status", "r");
    if (status != NULL) {
        char line[256];
        while (fgets(line, sizeof(line), status) != NULL) {
            if (strncmp(line, "VmRSS:", 6) == 0 || strncmp(line, "VmSize:", 7) == 0 ||
                strncmp(line, "Threads:", 8) == 0 || strncmp(line, "VmPeak:", 7) == 0) {
                fprintf(f, "%s", line);
            }
        }
        fclose(status);
    }
#endif

    fprintf(f, "\n=== End of Crash Dump ===\n");
    fclose(f);
    LOG_INFO("Crash dump saved to %s", filename);
}

/* ── Public API ──────────────────────────────────── */

crash_handler_t *crash_handler_create(jvmmon_agent_t *agent, const char *dump_dir) {
    crash_handler_t *ch = (crash_handler_t *)jvmmon_calloc(1, sizeof(crash_handler_t));
    if (ch == NULL) return NULL;
    ch->agent = agent;
    if (dump_dir != NULL && dump_dir[0] != '\0') {
        strncpy(ch->dump_path, dump_dir, sizeof(ch->dump_path) - 1);
        ch->dump_path[sizeof(ch->dump_path) - 1] = '\0';
    }

    /* Intentionally no sigaction() here: see file header. */
    ch->active = 1;
    LOG_INFO("Crash handler installed (dump on ResourceExhausted%s)",
             agent->shutdown_dump ? " and on VMDeath" : "");
    return ch;
}

void crash_handler_destroy(crash_handler_t *ch) {
    if (ch != NULL) {
        /* Signal dispositions are never touched, so nothing to restore */
        jvmmon_free(ch);
    }
}

void crash_handler_on_vm_death(crash_handler_t *ch, JNIEnv *jni) {
    (void)jni;
    if (ch == NULL || !ch->active) return;
    write_dump(ch, "jvmmonitor-crash", "VMDeath (normal or abnormal shutdown)");
}

void crash_handler_on_resource_exhausted(crash_handler_t *ch, int flags, const char *description) {
    char reason[512];
    int32_t now_sec, last;

    if (ch == NULL || !ch->active) return;

    /* Rate limit: OutOfMemoryError is often thrown repeatedly */
    now_sec = (int32_t)(jvmmon_time_millis() / 1000);
    last = jvmmon_atomic_load(&ch->last_oom_dump_sec);
    if (last != 0 && now_sec - last < OOM_DUMP_MIN_INTERVAL_SEC) return;
    if (jvmmon_atomic_cas(&ch->last_oom_dump_sec, last, now_sec) != last) return;

    snprintf(reason, sizeof(reason), "ResourceExhausted (%s%s%s): %s",
             (flags & JVMTI_RESOURCE_EXHAUSTED_OOM_ERROR) ? "OutOfMemoryError" : "no error thrown",
             (flags & JVMTI_RESOURCE_EXHAUSTED_JAVA_HEAP) ? ", Java heap" : "",
             (flags & JVMTI_RESOURCE_EXHAUSTED_THREADS) ? ", threads" : "",
             description ? description : "?");
    LOG_ERROR("%s: writing diagnostic dump", reason);
    write_dump(ch, "jvmmonitor-oom", reason);
}

void crash_handler_save_dump(crash_handler_t *ch, const char *reason) {
    if (ch == NULL || !ch->active) return;
    write_dump(ch, "jvmmonitor-crash", reason);
}

void crash_handler_on_signal(crash_handler_t *ch, int signum) {
    (void)ch; (void)signum;
    /* No signal handlers are installed (HotSpot owns fatal signals): no-op */
}
