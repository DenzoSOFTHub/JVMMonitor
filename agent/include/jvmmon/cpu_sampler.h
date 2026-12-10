/*
 * JVMMonitor - CPU Sampler (AsyncGetCallTrace)
 * Level 0 CORE: always-on sampling via timer thread + SIGPROF/SuspendThread.
 */
#ifndef JVMMON_CPU_SAMPLER_H
#define JVMMON_CPU_SAMPLER_H

#include "agent.h"

#define CPU_SAMPLER_MAX_FRAMES 128

struct cpu_sampler {
    jvmmon_agent_t  *agent;
    jvmmon_thread_t  timer_thread;
    volatile int32_t running;
    int              interval_ms;
};

cpu_sampler_t *cpu_sampler_create(jvmmon_agent_t *agent, int interval_ms);
int  cpu_sampler_start(cpu_sampler_t *cs);
void cpu_sampler_stop(cpu_sampler_t *cs);
void cpu_sampler_destroy(cpu_sampler_t *cs);

/* Java thread id (java.lang.Thread.getId()) of the calling thread, as seen by
 * the SIGPROF handler. Set from JVMTI callbacks that run on the thread itself
 * (ThreadStart, VMInit, exception/monitor events). Linux only: no-ops on
 * Windows, whose sampler reads the id of each sampled jthread directly. */
void  cpu_sampler_set_current_java_thread_id(jlong id);
jlong cpu_sampler_current_java_thread_id(void);

/* Replace the JNIEnv* -> Java thread id fallback map (threads without a
 * thread-local id, e.g. started before a late attach). Single writer (the
 * thread monitor poll thread); read lock-free from the signal handler. */
void  cpu_sampler_update_env_map(const uintptr_t *envs, const int64_t *ids, int n);

/* Java thread id for a sampled thread: thread-local id, else the env map,
 * else 0 (unknown). Async-signal-safe. */
int64_t cpu_sampler_lookup_java_thread_id(const void *env);

#endif /* JVMMON_CPU_SAMPLER_H */
