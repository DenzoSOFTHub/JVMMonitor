/*
 * JVMMonitor - Crash Handler
 * Saves diagnostic data (thread dump, agent config, OS info) when the JVM runs out
 * of resources (JVMTI ResourceExhausted: OutOfMemoryError, native threads), and on
 * VMDeath only if the agent option shutdowndump=true is set (a normal JVM exit
 * writes no file). No fatal-signal handlers are installed:
 * HotSpot uses SIGSEGV/SIGBUS internally and owns crash reporting (hs_err_pid).
 * Saves: thread dump, heap summary, last events, GC state, system info.
 */
#ifndef JVMMON_CRASH_HANDLER_H
#define JVMMON_CRASH_HANDLER_H

#include "agent.h"

#define CRASH_DUMP_MAX_SIZE  (1024 * 1024)  /* 1 MB max dump */
#define OOM_DUMP_MIN_INTERVAL_SEC 60       /* at most one OOM dump per minute */

typedef struct crash_handler {
    jvmmon_agent_t  *agent;
    char             dump_path[512];
    volatile int32_t active;
    volatile int32_t last_oom_dump_sec; /* time of the last OOM dump (0 = none) */
} crash_handler_t;

crash_handler_t *crash_handler_create(jvmmon_agent_t *agent, const char *dump_dir);
void crash_handler_destroy(crash_handler_t *ch);

/* Called by the JVMTI ResourceExhausted callback (rate-limited dump) */
void crash_handler_on_resource_exhausted(crash_handler_t *ch, int flags, const char *description);

/* Called by JVMTI VMDeath callback (only with shutdowndump=true) */
void crash_handler_on_vm_death(crash_handler_t *ch, JNIEnv *jni);

/* Kept for API compatibility: no-op (no signal handlers are installed) */
void crash_handler_on_signal(crash_handler_t *ch, int signum);

/* Manual trigger */
void crash_handler_save_dump(crash_handler_t *ch, const char *reason);

#endif /* JVMMON_CRASH_HANDLER_H */
