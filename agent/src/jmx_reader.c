/*
 * JVMMonitor - JMX MBean Reader Implementation
 * Accesses MBeanServer via JNI to enumerate and read MBean attributes.
 */
#include "jvmmon/jmx_reader.h"
#include "jvmmon/log.h"
#include "jvmmon/protocol.h"
#include <string.h>

/* New message type for JMX data */
#ifndef JVMMON_MSG_JMX_DATA
#define JVMMON_MSG_JMX_DATA 0xB0
#endif

/* ── JNI helpers to call MBeanServer ────────────────── */

static jobject get_platform_mbean_server(JNIEnv *env) {
    jclass mf = (*env)->FindClass(env, "java/lang/management/ManagementFactory");
    if (mf == NULL) return NULL;
    jmethodID getPBS = (*env)->GetStaticMethodID(env, mf,
        "getPlatformMBeanServer", "()Ljavax/management/MBeanServer;");
    if (getPBS == NULL) { (*env)->DeleteLocalRef(env, mf); return NULL; }
    jobject server = (*env)->CallStaticObjectMethod(env, mf, getPBS);
    (*env)->DeleteLocalRef(env, mf);
    return server;
}

static void send_mbean_list_impl(jmx_reader_t *jr, JNIEnv *env) {
    jobject server = get_platform_mbean_server(env);
    if (server == NULL) return;

    /* server.queryNames(null, null) → Set<ObjectName> */
    jclass serverClass = (*env)->GetObjectClass(env, server);
    jmethodID queryNames = (*env)->GetMethodID(env, serverClass, "queryNames",
        "(Ljavax/management/ObjectName;Ljavax/management/QueryExp;)Ljava/util/Set;");
    if (queryNames == NULL) goto cleanup;

    jobject nameSet = (*env)->CallObjectMethod(env, server, queryNames, NULL, NULL);
    if ((*env)->ExceptionCheck(env) || nameSet == NULL) goto cleanup;

    /* Convert Set to array */
    jclass setClass = (*env)->GetObjectClass(env, nameSet);
    jmethodID toArray = (*env)->GetMethodID(env, setClass, "toArray",
        "()[Ljava/lang/Object;");
    jobjectArray arr = (jobjectArray)(*env)->CallObjectMethod(env, nameSet, toArray);
    if (arr == NULL) goto cleanup;

    jint count = (*env)->GetArrayLength(env, arr);

    /* Encode MBean list: subtype(1) + timestamp(8) + count(u16) + names */
    uint8_t payload[JVMMON_MAX_PAYLOAD];
    int off = 0;
    off += protocol_encode_u8(payload + off, JMX_SUBTYPE_MBEAN_LIST);
    off += protocol_encode_u64(payload + off, jvmmon_time_millis());
    off += protocol_encode_u16(payload + off, (uint16_t)(count > 1000 ? 1000 : count));

    jint i;
    for (i = 0; i < count && i < 1000; i++) {
        if ((*env)->PushLocalFrame(env, 16) < 0) break;
        jobject objName = (*env)->GetObjectArrayElement(env, arr, i);
        if (objName == NULL) { (*env)->PopLocalFrame(env, NULL); continue; }

        /* ObjectName.toString() */
        jclass onClass = (*env)->GetObjectClass(env, objName);
        jmethodID toString = (*env)->GetMethodID(env, onClass, "toString",
            "()Ljava/lang/String;");
        jstring nameStr = (jstring)(*env)->CallObjectMethod(env, objName, toString);

        if (nameStr != NULL) {
            const char *nameChars = (*env)->GetStringUTFChars(env, nameStr, NULL);
            if (nameChars != NULL) {
                uint16_t nlen = (uint16_t)strlen(nameChars);
                if (nlen > 255) nlen = 255;
                if (off + 2 + nlen < JVMMON_MAX_PAYLOAD - 10) {
                    off += protocol_encode_string(payload + off, nameChars, nlen);
                }
                (*env)->ReleaseStringUTFChars(env, nameStr, nameChars);
            }
            (*env)->DeleteLocalRef(env, nameStr);
        }
        (*env)->PopLocalFrame(env, NULL);
    }

    agent_send_message(JVMMON_MSG_JMX_DATA, payload, (uint32_t)off);
    LOG_DEBUG("JMX: sent MBean list (%d beans)", (int)count);

cleanup:
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, server);
}

/**
 * Send MSG_CPU_USAGE (0xBF) in the format the collector expects.
 * Uses OperatingSystemMXBean for system/process CPU.
 */
static int ensure_cpu_cached(jmx_reader_t *jr, JNIEnv *env) {
    if (jr->cpu_cached) return 1;

    jclass mf = (*env)->FindClass(env, "java/lang/management/ManagementFactory");
    if (mf == NULL) { (*env)->ExceptionClear(env); return 0; }
    if (jr->mf_global == NULL) {
        jr->mf_global = (jclass)(*env)->NewGlobalRef(env, mf);
    }
    (*env)->DeleteLocalRef(env, mf);
    if (jr->mf_global == NULL) return 0;

    jr->getOS = (*env)->GetStaticMethodID(env, jr->mf_global,
        "getOperatingSystemMXBean", "()Ljava/lang/management/OperatingSystemMXBean;");
    if (jr->getOS == NULL) { (*env)->ExceptionClear(env); return 0; }

    jobject osBean = (*env)->CallStaticObjectMethod(env, jr->mf_global, jr->getOS);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (osBean == NULL) return 0;

    jclass osClass = (*env)->GetObjectClass(env, osBean);
    if (jr->os_class_global == NULL) {
        jr->os_class_global = (jclass)(*env)->NewGlobalRef(env, osClass);
    }
    (*env)->DeleteLocalRef(env, osClass);
    (*env)->DeleteLocalRef(env, osBean);

    jr->getProcs = (*env)->GetMethodID(env, jr->os_class_global, "getAvailableProcessors", "()I");
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);

    /* These may not exist on non-Sun JVMs — graceful NULL */
    jr->getSystemCpu = (*env)->GetMethodID(env, jr->os_class_global, "getSystemCpuLoad", "()D");
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); jr->getSystemCpu = NULL; }
    jr->getProcessCpu = (*env)->GetMethodID(env, jr->os_class_global, "getProcessCpuLoad", "()D");
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); jr->getProcessCpu = NULL; }
    jr->getProcessCpuTime = (*env)->GetMethodID(env, jr->os_class_global, "getProcessCpuTime", "()J");
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); jr->getProcessCpuTime = NULL; }

    jr->cpu_cached = 1;
    LOG_DEBUG("JMX CPU cache initialized (sysCpu=%s, procCpu=%s, cpuTime=%s)",
              jr->getSystemCpu ? "yes" : "no",
              jr->getProcessCpu ? "yes" : "no",
              jr->getProcessCpuTime ? "yes" : "no");
    return 1;
}

static void send_cpu_usage_msg(jmx_reader_t *jr, JNIEnv *env) {
    uint8_t payload[JVMMON_MAX_PAYLOAD];
    int off = 0;

    if (!ensure_cpu_cached(jr, env)) return;

    /* Only need local ref for the transient osBean object */
    jobject osBean = (*env)->CallStaticObjectMethod(env, jr->mf_global, jr->getOS);
    if (osBean == NULL) return;

    jint procs = 1;
    double sysCpu = 0, procCpu = 0;
    int64_t userTimeMs = 0;

    if (jr->getProcs) procs = (*env)->CallIntMethod(env, osBean, jr->getProcs);
    if (jr->getSystemCpu) {
        sysCpu = (*env)->CallDoubleMethod(env, osBean, jr->getSystemCpu) * 100.0;
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); sysCpu = 0; }
    }
    if (jr->getProcessCpu) {
        procCpu = (*env)->CallDoubleMethod(env, osBean, jr->getProcessCpu) * 100.0;
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); procCpu = 0; }
    }
    if (jr->getProcessCpuTime) {
        userTimeMs = (int64_t)((*env)->CallLongMethod(env, osBean, jr->getProcessCpuTime) / 1000000);
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); userTimeMs = 0; }
    }

    (*env)->DeleteLocalRef(env, osBean);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);

    off += protocol_encode_u64(payload + off, jvmmon_time_millis());
    off += protocol_encode_i64(payload + off, (int64_t)(sysCpu * 1000));
    off += protocol_encode_i32(payload + off, (int32_t)procs);
    off += protocol_encode_i64(payload + off, (int64_t)(procCpu * 1000));
    off += protocol_encode_i64(payload + off, userTimeMs);
    off += protocol_encode_i64(payload + off, 0); /* sysTime */
    off += protocol_encode_u16(payload + off, 0); /* thread count */

    agent_send_message(JVMMON_MSG_CPU_USAGE, payload, (uint32_t)off);
}

static void send_platform_info_impl(jmx_reader_t *jr, JNIEnv *env) {
    uint8_t payload[JVMMON_MAX_PAYLOAD];
    int off = 0;

    off += protocol_encode_u8(payload + off, JMX_SUBTYPE_PLATFORM_INFO);
    off += protocol_encode_u64(payload + off, jvmmon_time_millis());

    if ((*env)->PushLocalFrame(env, 64) < 0) return;

    /* Use cached ManagementFactory global ref if available (from CPU cache) */
    jclass mf = jr->mf_global ? jr->mf_global :
                (*env)->FindClass(env, "java/lang/management/ManagementFactory");
    if (mf != NULL) {
        /* OS info */
        jmethodID getOS = (*env)->GetStaticMethodID(env, mf,
            "getOperatingSystemMXBean",
            "()Ljava/lang/management/OperatingSystemMXBean;");
        if (getOS != NULL) {
            jobject osBean = (*env)->CallStaticObjectMethod(env, mf, getOS);
            if (osBean != NULL) {
                jclass osClass = (*env)->GetObjectClass(env, osBean);

                /* Available processors */
                jmethodID getProcs = (*env)->GetMethodID(env, osClass,
                    "getAvailableProcessors", "()I");
                if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
                if (getProcs != NULL && off + 22 + 2 + 8 < JVMMON_MAX_PAYLOAD - 20) {
                    jint procs = (*env)->CallIntMethod(env, osBean, getProcs);
                    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); }
                    else {
                        off += protocol_encode_string(payload + off, "os.availableProcessors", 22);
                        off += protocol_encode_i64(payload + off, (int64_t)procs);
                    }
                }

                /* System load average */
                jmethodID getLoad = (*env)->GetMethodID(env, osClass,
                    "getSystemLoadAverage", "()D");
                if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
                if (getLoad != NULL && off + 20 + 2 + 8 < JVMMON_MAX_PAYLOAD - 20) {
                    jdouble load = (*env)->CallDoubleMethod(env, osBean, getLoad);
                    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); }
                    else {
                        off += protocol_encode_string(payload + off, "os.systemLoadAverage", 20);
                        off += protocol_encode_i64(payload + off, (int64_t)(load * 1000));
                    }
                }

                /* Try com.sun.management for process CPU and system CPU */
                jmethodID getProcessCpu = (*env)->GetMethodID(env, osClass,
                    "getProcessCpuLoad", "()D");
                if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); getProcessCpu = NULL; }
                if (getProcessCpu != NULL && off + 17 + 2 + 8 < JVMMON_MAX_PAYLOAD - 20) {
                    jdouble cpu = (*env)->CallDoubleMethod(env, osBean, getProcessCpu);
                    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); }
                    else {
                        off += protocol_encode_string(payload + off, "os.processCpuLoad", 17);
                        off += protocol_encode_i64(payload + off, (int64_t)(cpu * 10000));
                    }
                }

                (*env)->DeleteLocalRef(env, osClass);
                (*env)->DeleteLocalRef(env, osBean);
            }
        }

        /* ── RuntimeMXBean ──────────────────── */
        jmethodID getRT = (*env)->GetStaticMethodID(env, mf,
            "getRuntimeMXBean", "()Ljava/lang/management/RuntimeMXBean;");
        if (getRT != NULL) {
            jobject rtBean = (*env)->CallStaticObjectMethod(env, mf, getRT);
            if (rtBean != NULL) {
                jclass rtClass = (*env)->GetObjectClass(env, rtBean);

                jmethodID getUptime = (*env)->GetMethodID(env, rtClass, "getUptime", "()J");
                if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
                if (getUptime != NULL && off + 16 + 2 + 8 < JVMMON_MAX_PAYLOAD - 20) {
                    jlong uptime = (*env)->CallLongMethod(env, rtBean, getUptime);
                    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); }
                    else {
                        off += protocol_encode_string(payload + off, "runtime.uptimeMs", 16);
                        off += protocol_encode_i64(payload + off, (int64_t)uptime);
                    }
                }

                jmethodID getVmName = (*env)->GetMethodID(env, rtClass, "getVmName",
                    "()Ljava/lang/String;");
                if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
                if (getVmName != NULL) {
                    jstring vmName = (jstring)(*env)->CallObjectMethod(env, rtBean, getVmName);
                    if (vmName != NULL) {
                        const char *s = (*env)->GetStringUTFChars(env, vmName, NULL);
                        if (s != NULL) {
                            uint16_t slen = (uint16_t)strlen(s);
                            if (slen > 200) slen = 200;
                            if (off + 14 + 2 + slen + 2 + 2 < JVMMON_MAX_PAYLOAD - 20) {
                                off += protocol_encode_string(payload + off, "runtime.vmName", 14);
                                off += protocol_encode_string(payload + off, s, slen);
                            }
                            (*env)->ReleaseStringUTFChars(env, vmName, s);
                        }
                        (*env)->DeleteLocalRef(env, vmName);
                    }
                }

                (*env)->DeleteLocalRef(env, rtClass);
                (*env)->DeleteLocalRef(env, rtBean);
            }
        }

        /* ── CompilationMXBean ──────────────── */
        jmethodID getComp = (*env)->GetStaticMethodID(env, mf,
            "getCompilationMXBean", "()Ljava/lang/management/CompilationMXBean;");
        if (getComp != NULL) {
            jobject compBean = (*env)->CallStaticObjectMethod(env, mf, getComp);
            if (compBean != NULL) {
                jclass compClass = (*env)->GetObjectClass(env, compBean);
                jmethodID getCompTime = (*env)->GetMethodID(env, compClass,
                    "getTotalCompilationTime", "()J");
                if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
                if (getCompTime != NULL && off + 23 + 2 + 8 < JVMMON_MAX_PAYLOAD - 20) {
                    jlong compTime = (*env)->CallLongMethod(env, compBean, getCompTime);
                    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); }
                    else {
                        off += protocol_encode_string(payload + off, "compilation.totalTimeMs", 23);
                        off += protocol_encode_i64(payload + off, (int64_t)compTime);
                    }
                }
                (*env)->DeleteLocalRef(env, compClass);
                (*env)->DeleteLocalRef(env, compBean);
            }
        }

        /* ── Memory Pool MBeans ─────────────── */
        jmethodID getMemPools = (*env)->GetStaticMethodID(env, mf,
            "getMemoryPoolMXBeans", "()Ljava/util/List;");
        if (getMemPools != NULL) {
            jobject poolList = (*env)->CallStaticObjectMethod(env, mf, getMemPools);
            if (poolList != NULL) {
                jclass listClass = (*env)->GetObjectClass(env, poolList);
                jmethodID listSize = (*env)->GetMethodID(env, listClass, "size", "()I");
                jmethodID listGet = (*env)->GetMethodID(env, listClass, "get",
                    "(I)Ljava/lang/Object;");
                jint poolCount = (*env)->CallIntMethod(env, poolList, listSize);

                jint p;
                for (p = 0; p < poolCount && off < JVMMON_MAX_PAYLOAD - 200; p++) {
                    jobject pool = (*env)->CallObjectMethod(env, poolList, listGet, p);
                    if (pool == NULL) continue;

                    jclass poolClass = (*env)->GetObjectClass(env, pool);
                    jmethodID getName = (*env)->GetMethodID(env, poolClass, "getName",
                        "()Ljava/lang/String;");
                    jmethodID getUsage = (*env)->GetMethodID(env, poolClass, "getUsage",
                        "()Ljava/lang/management/MemoryUsage;");

                    jstring poolName = (jstring)(*env)->CallObjectMethod(env, pool, getName);
                    jobject usage = (*env)->CallObjectMethod(env, pool, getUsage);

                    if (poolName != NULL && usage != NULL) {
                        const char *pname = (*env)->GetStringUTFChars(env, poolName, NULL);
                        if (pname != NULL) {
                            jclass usageClass = (*env)->GetObjectClass(env, usage);
                            jmethodID getUsed = (*env)->GetMethodID(env, usageClass,
                                "getUsed", "()J");
                            jmethodID getMax = (*env)->GetMethodID(env, usageClass,
                                "getMax", "()J");
                            jmethodID getComm = (*env)->GetMethodID(env, usageClass,
                                "getCommitted", "()J");

                            jlong used = (*env)->CallLongMethod(env, usage, getUsed);
                            jlong max = (*env)->CallLongMethod(env, usage, getMax);
                            jlong committed = (*env)->CallLongMethod(env, usage, getComm);

                            /* Encode: pool.<name>.used, pool.<name>.max, pool.<name>.committed */
                            char key[128];
                            snprintf(key, sizeof(key), "pool.%s.used", pname);
                            uint16_t klen = (uint16_t)strlen(key);
                            /* Each key-value pair needs: 2(strlen) + klen + 8(i64) */
                            if (off + (klen + 2 + 8) * 3 + 60 >= JVMMON_MAX_PAYLOAD - 20) {
                                (*env)->ReleaseStringUTFChars(env, poolName, pname);
                                (*env)->DeleteLocalRef(env, usageClass);
                                goto pool_next;
                            }
                            off += protocol_encode_string(payload + off, key, klen);
                            off += protocol_encode_i64(payload + off, (int64_t)used);

                            snprintf(key, sizeof(key), "pool.%s.max", pname);
                            klen = (uint16_t)strlen(key);
                            off += protocol_encode_string(payload + off, key, klen);
                            off += protocol_encode_i64(payload + off, (int64_t)max);

                            snprintf(key, sizeof(key), "pool.%s.committed", pname);
                            klen = (uint16_t)strlen(key);
                            off += protocol_encode_string(payload + off, key, klen);
                            off += protocol_encode_i64(payload + off, (int64_t)committed);

                            (*env)->ReleaseStringUTFChars(env, poolName, pname);
                            (*env)->DeleteLocalRef(env, usageClass);
                        }
                    }

                pool_next:
                    if (poolName) (*env)->DeleteLocalRef(env, poolName);
                    if (usage) (*env)->DeleteLocalRef(env, usage);
                    (*env)->DeleteLocalRef(env, poolClass);
                    (*env)->DeleteLocalRef(env, pool);
                }
                (*env)->DeleteLocalRef(env, listClass);
                (*env)->DeleteLocalRef(env, poolList);
            }
        }

        /* Only delete when mf is a local ref (never the cached global ref) */
        if (mf != jr->mf_global) (*env)->DeleteLocalRef(env, mf);
    }

    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);

    /* Terminate with empty key */
    if (off + 2 <= JVMMON_MAX_PAYLOAD) {
        off += protocol_encode_u16(payload + off, 0);
    }

    (*env)->PopLocalFrame(env, NULL);
    agent_send_message(JVMMON_MSG_JMX_DATA, payload, (uint32_t)off);
    LOG_DEBUG("JMX: sent platform info (%d bytes)", off);
}

static void send_subscribed_mbean(jmx_reader_t *jr, JNIEnv *env,
                                   const char *mbean_name) {
    jobject server = get_platform_mbean_server(env);
    if (server == NULL) return;

    /* Create ObjectName from string */
    jclass onClass = (*env)->FindClass(env, "javax/management/ObjectName");
    if (onClass == NULL) goto cleanup;
    jmethodID onCtor = (*env)->GetMethodID(env, onClass, "<init>", "(Ljava/lang/String;)V");
    if (onCtor == NULL) goto cleanup;
    jstring jname = (*env)->NewStringUTF(env, mbean_name);
    if (jname == NULL) goto cleanup;
    jobject objName = (*env)->NewObject(env, onClass, onCtor, jname);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        (*env)->DeleteLocalRef(env, jname);
        goto cleanup;
    }

    /* server.getMBeanInfo(objName).getAttributes() */
    jclass serverClass = (*env)->GetObjectClass(env, server);
    jmethodID getInfo = (*env)->GetMethodID(env, serverClass, "getMBeanInfo",
        "(Ljavax/management/ObjectName;)Ljavax/management/MBeanInfo;");
    if (getInfo == NULL) goto cleanup;

    jobject mbeanInfo = (*env)->CallObjectMethod(env, server, getInfo, objName);
    if ((*env)->ExceptionCheck(env) || mbeanInfo == NULL) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        goto cleanup;
    }

    jclass infoClass = (*env)->GetObjectClass(env, mbeanInfo);
    jmethodID getAttrs = (*env)->GetMethodID(env, infoClass, "getAttributes",
        "()[Ljavax/management/MBeanAttributeInfo;");
    if (getAttrs == NULL) goto cleanup;
    jobjectArray attrInfos = (jobjectArray)(*env)->CallObjectMethod(env, mbeanInfo, getAttrs);
    if ((*env)->ExceptionCheck(env) || attrInfos == NULL) goto cleanup;

    jint attrCount = (*env)->GetArrayLength(env, attrInfos);

    /* Encode attributes */
    uint8_t payload[JVMMON_MAX_PAYLOAD];
    int off = 0;
    off += protocol_encode_u8(payload + off, JMX_SUBTYPE_MBEAN_ATTRS);
    off += protocol_encode_u64(payload + off, jvmmon_time_millis());

    uint16_t nameLen = (uint16_t)strlen(mbean_name);
    if (nameLen > 255) nameLen = 255;
    off += protocol_encode_string(payload + off, mbean_name, nameLen);

    /* getAttribute for each readable attribute */
    jmethodID getAttribute = (*env)->GetMethodID(env, serverClass, "getAttribute",
        "(Ljavax/management/ObjectName;Ljava/lang/String;)Ljava/lang/Object;");
    jclass attrInfoClass = (*env)->FindClass(env, "javax/management/MBeanAttributeInfo");
    jmethodID getAttrName = (*env)->GetMethodID(env, attrInfoClass, "getName",
        "()Ljava/lang/String;");
    jmethodID isReadable = (*env)->GetMethodID(env, attrInfoClass, "isReadable", "()Z");
    if (getAttribute == NULL || getAttrName == NULL || isReadable == NULL) goto cleanup;

    int sentAttrs = 0;
    jint ai;
    for (ai = 0; ai < attrCount && off < JVMMON_MAX_PAYLOAD - 100; ai++) {
        jobject attrInfo = (*env)->GetObjectArrayElement(env, attrInfos, ai);
        if (attrInfo == NULL) continue;

        jboolean readable = (*env)->CallBooleanMethod(env, attrInfo, isReadable);
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); readable = JNI_FALSE; }
        if (!readable) {
            (*env)->DeleteLocalRef(env, attrInfo);
            continue;
        }

        jstring attrNameStr = (jstring)(*env)->CallObjectMethod(env, attrInfo, getAttrName);
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); attrNameStr = NULL; }
        if (attrNameStr == NULL) {
            (*env)->DeleteLocalRef(env, attrInfo);
            continue;
        }

        /* Try to get attribute value */
        jobject attrValue = (*env)->CallObjectMethod(env, server, getAttribute,
            objName, attrNameStr);
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            (*env)->DeleteLocalRef(env, attrNameStr);
            (*env)->DeleteLocalRef(env, attrInfo);
            continue;
        }

        const char *aname = (*env)->GetStringUTFChars(env, attrNameStr, NULL);
        if (aname != NULL && attrValue != NULL) {
            /* Convert value to string via toString() */
            jclass valClass = (*env)->GetObjectClass(env, attrValue);
            jmethodID toString = (*env)->GetMethodID(env, valClass, "toString",
                "()Ljava/lang/String;");
            jstring valStr = (jstring)(*env)->CallObjectMethod(env, attrValue, toString);
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); valStr = NULL; }

            if (valStr != NULL) {
                const char *vchars = (*env)->GetStringUTFChars(env, valStr, NULL);
                if (vchars != NULL) {
                    uint16_t alen = (uint16_t)strlen(aname);
                    uint16_t vlen = (uint16_t)strlen(vchars);
                    if (alen > 200) alen = 200;
                    if (vlen > 500) vlen = 500;
                    if (off + 4 + alen + vlen < JVMMON_MAX_PAYLOAD - 10) {
                        off += protocol_encode_string(payload + off, aname, alen);
                        off += protocol_encode_string(payload + off, vchars, vlen);
                        sentAttrs++;
                    }
                    (*env)->ReleaseStringUTFChars(env, valStr, vchars);
                }
                (*env)->DeleteLocalRef(env, valStr);
            }
            (*env)->DeleteLocalRef(env, valClass);
        }
        if (aname != NULL) (*env)->ReleaseStringUTFChars(env, attrNameStr, aname);

        if (attrValue) (*env)->DeleteLocalRef(env, attrValue);
        (*env)->DeleteLocalRef(env, attrNameStr);
        (*env)->DeleteLocalRef(env, attrInfo);
    }

    /* Terminate with empty key */
    if (off + 2 <= JVMMON_MAX_PAYLOAD) {
        off += protocol_encode_u16(payload + off, 0);
    }

    agent_send_message(JVMMON_MSG_JMX_DATA, payload, (uint32_t)off);
    LOG_DEBUG("JMX: sent %d attrs for %s", sentAttrs, mbean_name);

cleanup:
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->DeleteLocalRef(env, server);
}

/* ── Polling thread ─────────────────────────────────── */

static void *jmx_poll_thread_fn(void *arg) {
    jmx_reader_t *jr = (jmx_reader_t *)arg;
    JNIEnv *env;

    if (agent_attach_thread("JVMMonitor-Jmx", &env) != 0) {
        LOG_ERROR("JMX reader: failed to attach thread to JVM");
        return NULL;
    }

    /* Send initial platform info and MBean list */
    jvmmon_sleep_while(&jr->running, 2000); /* wait for agent to fully start */
    if (jvmmon_atomic_load(&jr->running)) {
        send_platform_info_impl(jr, env);
        send_mbean_list_impl(jr, env);
    }

    while (jvmmon_atomic_load(&jr->running)) {
        /* PushLocalFrame/PopLocalFrame to prevent JNI local reference overflow.
         * Each iteration creates many local refs (FindClass, CallMethod, etc.)
         * Without this, the local ref table overflows after ~500 iterations. */
        if ((*env)->PushLocalFrame(env, 128) != 0) {
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
            jvmmon_sleep_while(&jr->running, jr->interval_ms);
            continue;
        }

        /* Send CPU usage (MSG_CPU_USAGE) — this is the most important for Dashboard */
        send_cpu_usage_msg(jr, env);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);

        /* Send platform info periodically (JMX_DATA) */
        send_platform_info_impl(jr, env);
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);

        /* Send subscribed MBean data */
        jvmmon_mutex_lock(&jr->lock);
        int i;
        for (i = 0; i < jr->subscribed_count; i++) {
            send_subscribed_mbean(jr, env, jr->subscribed[i]);
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        }
        jvmmon_mutex_unlock(&jr->lock);

        /* Clear any lingering exceptions and release all local references */
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        (*env)->PopLocalFrame(env, NULL);

        jvmmon_sleep_while(&jr->running, jr->interval_ms);
    }

    (*jr->agent->jvm)->DetachCurrentThread(jr->agent->jvm);
    return NULL;
}

/* ── Public API ─────────────────────────────────────── */

jmx_reader_t *jmx_reader_create(jvmmon_agent_t *agent, int interval_ms) {
    jmx_reader_t *jr = (jmx_reader_t *)jvmmon_calloc(1, sizeof(jmx_reader_t));
    if (jr == NULL) return NULL;
    jr->agent = agent;
    jr->interval_ms = interval_ms > 0 ? interval_ms : 5000;
    jr->running = 0;
    jr->subscribed_count = 0;
    jvmmon_mutex_init(&jr->lock);
    return jr;
}

int jmx_reader_start(jmx_reader_t *jr) {
    jvmmon_atomic_store(&jr->running, 1);
    return jvmmon_thread_create(&jr->poll_thread, jmx_poll_thread_fn, jr);
}

void jmx_reader_stop(jmx_reader_t *jr) {
    jvmmon_atomic_store(&jr->running, 0);
    jvmmon_thread_join(&jr->poll_thread);
}

void jmx_reader_destroy(jmx_reader_t *jr) {
    if (jr != NULL) {
        jvmmon_mutex_destroy(&jr->lock);
        jvmmon_free(jr);
    }
}

void jmx_reader_send_mbean_list(jmx_reader_t *jr) {
    JNIEnv *env;
    if ((*jr->agent->jvm)->GetEnv(jr->agent->jvm, (void **)&env, JNI_VERSION_1_6) == JNI_OK) {
        send_mbean_list_impl(jr, env);
    }
}

/* ── MBean attributes (JMX browser: DIAG_CMD_JMX_GET_ATTRS 0x34) ──────────
 * Same response as the Java agent (JmxBrowser.handleGetAttrs):
 *   u8 MBEAN_ATTRS, u64 timestamp, str mbeanName,
 *   { str key, str value }*, str "", str ""   (empty key terminates)
 * CompositeData values are decomposed into "attr.subkey" pairs, TabularData
 * shows its row count, arrays are formatted like Arrays.toString (Object[]:
 * first 10 elements). Keys are cut at 200 bytes, values at 500; pairs are added
 * while they fit in a 7800-byte budget (protocol payload cap is 8192).
 * On failure (bad name, unknown MBean) a single "_error" pair is sent. */

#define JMX_ATTR_BUDGET  7800
#define JMX_KEY_MAX      200
#define JMX_VALUE_MAX    500
#define JMX_ERROR_MAX    1000

typedef struct {
    uint8_t *buf;
    int      off;
    int      budget;
} jmx_attr_out_t;

typedef struct {
    jclass    object_array;      /* [Ljava/lang/Object; */
    jclass    composite_data;
    jclass    tabular_data;
    jclass    arrays;
    jmethodID obj_to_string;
    jmethodID obj_get_class;
    jmethodID class_get_name;
    jmethodID cd_get_type;       /* CompositeData.getCompositeType() */
    jmethodID cd_get;            /* CompositeData.get(String) */
    jmethodID ct_key_set;        /* CompositeType.keySet() */
    jmethodID set_to_array;      /* Set.toArray() */
    jmethodID td_size;           /* TabularData.size() */
} jmx_fmt_ctx_t;

/* Length of s cut to at most max bytes without splitting a UTF-8 sequence */
static uint16_t utf8_cut_len(const char *s, int max) {
    int len = (int)strlen(s);
    if (len <= max) return (uint16_t)len;
    len = max;
    while (len > 0 && (((unsigned char)s[len]) & 0xC0) == 0x80) len--;
    return (uint16_t)len;
}

/* Append a (key, value) pair if it fits the remaining budget. When it does not
 * fit nothing is written and the budget becomes negative (stops enumeration). */
static int jmx_attr_append(jmx_attr_out_t *o, const char *key, const char *value) {
    uint16_t kl, vl;
    int size;
    if (key == NULL) key = "";
    if (value == NULL) value = "null";
    kl = utf8_cut_len(key, JMX_KEY_MAX);
    vl = utf8_cut_len(value, JMX_VALUE_MAX);
    size = 4 + kl + vl;
    if (size > o->budget) {
        o->budget = -1;
        return -1;
    }
    o->off += protocol_encode_string(o->buf + o->off, key, kl);
    o->off += protocol_encode_string(o->buf + o->off, value, vl);
    o->budget -= size;
    return 0;
}

/* Copy a Java string (modified UTF-8) into out, cut at a character boundary */
static void jstring_copy(JNIEnv *env, jstring s, char *out, int out_len) {
    const char *chars;
    uint16_t n;
    out[0] = '\0';
    if (s == NULL || out_len <= 1) return;
    chars = (*env)->GetStringUTFChars(env, s, NULL);
    if (chars == NULL) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        return;
    }
    n = utf8_cut_len(chars, out_len - 1);
    memcpy(out, chars, n);
    out[n] = '\0';
    (*env)->ReleaseStringUTFChars(env, s, chars);
}

/* obj.toString() into out ("null" for NULL, "?" if toString throws) */
static void jobject_to_cstr(JNIEnv *env, jmx_fmt_ctx_t *c, jobject obj, char *out, int out_len) {
    jstring s;
    if (obj == NULL) {
        snprintf(out, (size_t)out_len, "null");
        return;
    }
    s = (jstring)(*env)->CallObjectMethod(env, obj, c->obj_to_string);
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        snprintf(out, (size_t)out_len, "?");
        return;
    }
    jstring_copy(env, s, out, out_len);
    if (s) (*env)->DeleteLocalRef(env, s);
}

/* Format a value like JmxBrowser.formatValue / formatArray */
static void jmx_format_value(JNIEnv *env, jmx_fmt_ctx_t *c, jobject v, char *out, int out_len) {
    jclass cls;
    jstring jname;
    char cname[64];

    if (v == NULL) {
        snprintf(out, (size_t)out_len, "null");
        return;
    }
    if (c->object_array != NULL && (*env)->IsInstanceOf(env, v, c->object_array)) {
        jsize n = (*env)->GetArrayLength(env, (jobjectArray)v);
        jsize i, limit = n < 10 ? n : 10;
        int pos;
        if (n == 0) {
            snprintf(out, (size_t)out_len, "[]");
            return;
        }
        pos = snprintf(out, (size_t)out_len, "[");
        for (i = 0; i < limit && pos < out_len - 1; i++) {
            char elem[JMX_VALUE_MAX + 1];
            jobject e = (*env)->GetObjectArrayElement(env, (jobjectArray)v, i);
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); e = NULL; }
            jobject_to_cstr(env, c, e, elem, (int)sizeof(elem));
            if (e) (*env)->DeleteLocalRef(env, e);
            pos += snprintf(out + pos, (size_t)(out_len - pos), "%s%s", i > 0 ? ", " : "", elem);
        }
        if (pos < out_len - 1 && n > limit) {
            pos += snprintf(out + pos, (size_t)(out_len - pos), ", ... (%d total)", (int)n);
        }
        if (pos < out_len - 1) snprintf(out + pos, (size_t)(out_len - pos), "]");
        return;
    }

    /* Primitive arrays: java.util.Arrays.toString(x[]) */
    cls = (jclass)(*env)->CallObjectMethod(env, v, c->obj_get_class);
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); cls = NULL; }
    cname[0] = '\0';
    if (cls != NULL) {
        jname = (jstring)(*env)->CallObjectMethod(env, cls, c->class_get_name);
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); jname = NULL; }
        jstring_copy(env, jname, cname, (int)sizeof(cname));
        if (jname) (*env)->DeleteLocalRef(env, jname);
        (*env)->DeleteLocalRef(env, cls);
    }
    if (cname[0] == '[' && cname[1] != '\0' && cname[2] == '\0' && c->arrays != NULL) {
        char sig[32];
        jmethodID ts;
        snprintf(sig, sizeof(sig), "(%s)Ljava/lang/String;", cname);
        ts = (*env)->GetStaticMethodID(env, c->arrays, "toString", sig);
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); ts = NULL; }
        if (ts != NULL) {
            jstring s = (jstring)(*env)->CallStaticObjectMethod(env, c->arrays, ts, v);
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); s = NULL; }
            if (s != NULL) {
                jstring_copy(env, s, out, out_len);
                (*env)->DeleteLocalRef(env, s);
                return;
            }
        }
    }
    jobject_to_cstr(env, c, v, out, out_len);
}

/* "SimpleName: message" of the pending Java exception (cleared) */
static void jmx_describe_exception(JNIEnv *env, jmx_fmt_ctx_t *c, char *out, int out_len) {
    jthrowable t = (*env)->ExceptionOccurred(env);
    jclass tc;
    char simple[256] = "Exception";
    char msg[JMX_ERROR_MAX] = "";

    (*env)->ExceptionClear(env);
    if (t == NULL) {
        snprintf(out, (size_t)out_len, "Error: unknown failure");
        return;
    }
    tc = (*env)->GetObjectClass(env, t);
    if (tc != NULL) {
        jmethodID gsn = (*env)->GetMethodID(env, tc, "getClass", "()Ljava/lang/Class;");
        jmethodID gm = (*env)->GetMethodID(env, tc, "getMessage", "()Ljava/lang/String;");
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); gsn = NULL; gm = NULL; }
        if (gsn != NULL) {
            jobject k = (*env)->CallObjectMethod(env, t, gsn);
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); k = NULL; }
            if (k != NULL) {
                jclass classClass = (*env)->GetObjectClass(env, k);
                jmethodID getSimple = (*env)->GetMethodID(env, classClass, "getSimpleName",
                                                          "()Ljava/lang/String;");
                if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); getSimple = NULL; }
                if (getSimple != NULL) {
                    jstring sn = (jstring)(*env)->CallObjectMethod(env, k, getSimple);
                    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); sn = NULL; }
                    jstring_copy(env, sn, simple, (int)sizeof(simple));
                    if (sn) (*env)->DeleteLocalRef(env, sn);
                }
                (*env)->DeleteLocalRef(env, classClass);
                (*env)->DeleteLocalRef(env, k);
            }
        }
        if (gm != NULL) {
            jstring m = (jstring)(*env)->CallObjectMethod(env, t, gm);
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); m = NULL; }
            if (m != NULL) {
                jstring_copy(env, m, msg, (int)sizeof(msg));
                (*env)->DeleteLocalRef(env, m);
            } else {
                snprintf(msg, sizeof(msg), "null");
            }
        }
        (*env)->DeleteLocalRef(env, tc);
    }
    (*env)->DeleteLocalRef(env, t);
    (void)c;
    snprintf(out, (size_t)out_len, "%s: %s", simple, msg);
}

static int jmx_attrs_header(uint8_t *payload, const char *mbean_name, uint16_t nlen) {
    int off = 0;
    off += protocol_encode_u8(payload + off, JMX_SUBTYPE_MBEAN_ATTRS);
    off += protocol_encode_u64(payload + off, jvmmon_time_millis());
    off += protocol_encode_string(payload + off, mbean_name, nlen);
    return off;
}

static void jmx_send_attrs_error(const char *mbean_name, uint16_t nlen, const char *desc) {
    uint8_t payload[JVMMON_MAX_PAYLOAD];
    int off = jmx_attrs_header(payload, mbean_name, nlen);
    uint16_t dl = utf8_cut_len(desc, JMX_ERROR_MAX);
    off += protocol_encode_string(payload + off, "_error", 6);
    off += protocol_encode_string(payload + off, desc, dl);
    off += protocol_encode_string(payload + off, "", 0);
    off += protocol_encode_string(payload + off, "", 0);
    agent_send_message(JVMMON_MSG_JMX_DATA, payload, (uint32_t)off);
}

static jclass find_class_quiet(JNIEnv *env, const char *name) {
    jclass c = (*env)->FindClass(env, name);
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); c = NULL; }
    return c;
}

static jmethodID method_quiet(JNIEnv *env, jclass c, const char *name, const char *sig) {
    jmethodID m;
    if (c == NULL) return NULL;
    m = (*env)->GetMethodID(env, c, name, sig);
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); m = NULL; }
    return m;
}

/* Called inside a local frame (all local refs are released by the caller) */
static void send_mbean_attrs_impl(JNIEnv *env, const char *mbean_name) {
    uint8_t payload[JVMMON_MAX_PAYLOAD];
    char err[JMX_ERROR_MAX + 64];
    jmx_attr_out_t out;
    jmx_fmt_ctx_t c;
    uint16_t nlen = utf8_cut_len(mbean_name, 1024);
    jobject server, objName, info;
    jobjectArray attrInfos;
    jclass onClass, serverIf, infoClass, attrInfoClass, objectClass, classClass, compositeType, setIf;
    jmethodID onCtor, getInfo, getAttribute, getAttrs, getAttrName, isReadable;
    jstring jname;
    jint attrCount, ai;

    memset(&c, 0, sizeof(c));
    server = get_platform_mbean_server(env);
    if ((*env)->ExceptionCheck(env) || server == NULL) {
        if ((*env)->ExceptionCheck(env)) jmx_describe_exception(env, &c, err, (int)sizeof(err));
        else snprintf(err, sizeof(err), "MBeanServer not available");
        jmx_send_attrs_error(mbean_name, nlen, err);
        return;
    }

    objectClass   = find_class_quiet(env, "java/lang/Object");
    classClass    = find_class_quiet(env, "java/lang/Class");
    onClass       = find_class_quiet(env, "javax/management/ObjectName");
    serverIf      = find_class_quiet(env, "javax/management/MBeanServer");
    infoClass     = find_class_quiet(env, "javax/management/MBeanInfo");
    attrInfoClass = find_class_quiet(env, "javax/management/MBeanAttributeInfo");
    compositeType = find_class_quiet(env, "javax/management/openmbean/CompositeType");
    setIf         = find_class_quiet(env, "java/util/Set");
    c.object_array   = find_class_quiet(env, "[Ljava/lang/Object;");
    c.composite_data = find_class_quiet(env, "javax/management/openmbean/CompositeData");
    c.tabular_data   = find_class_quiet(env, "javax/management/openmbean/TabularData");
    c.arrays         = find_class_quiet(env, "java/util/Arrays");

    c.obj_to_string  = method_quiet(env, objectClass, "toString", "()Ljava/lang/String;");
    c.obj_get_class  = method_quiet(env, objectClass, "getClass", "()Ljava/lang/Class;");
    c.class_get_name = method_quiet(env, classClass, "getName", "()Ljava/lang/String;");
    c.cd_get_type    = method_quiet(env, c.composite_data, "getCompositeType",
                                    "()Ljavax/management/openmbean/CompositeType;");
    c.cd_get         = method_quiet(env, c.composite_data, "get", "(Ljava/lang/String;)Ljava/lang/Object;");
    c.ct_key_set     = method_quiet(env, compositeType, "keySet", "()Ljava/util/Set;");
    c.set_to_array   = method_quiet(env, setIf, "toArray", "()[Ljava/lang/Object;");
    c.td_size        = method_quiet(env, c.tabular_data, "size", "()I");

    onCtor       = method_quiet(env, onClass, "<init>", "(Ljava/lang/String;)V");
    getInfo      = method_quiet(env, serverIf, "getMBeanInfo",
                                "(Ljavax/management/ObjectName;)Ljavax/management/MBeanInfo;");
    getAttribute = method_quiet(env, serverIf, "getAttribute",
                                "(Ljavax/management/ObjectName;Ljava/lang/String;)Ljava/lang/Object;");
    getAttrs     = method_quiet(env, infoClass, "getAttributes",
                                "()[Ljavax/management/MBeanAttributeInfo;");
    getAttrName  = method_quiet(env, attrInfoClass, "getName", "()Ljava/lang/String;");
    isReadable   = method_quiet(env, attrInfoClass, "isReadable", "()Z");

    if (c.obj_to_string == NULL || c.obj_get_class == NULL || c.class_get_name == NULL ||
        onCtor == NULL || getInfo == NULL || getAttribute == NULL || getAttrs == NULL ||
        getAttrName == NULL || isReadable == NULL) {
        jmx_send_attrs_error(mbean_name, nlen, "Error: JMX classes not available");
        return;
    }

    jname = (*env)->NewStringUTF(env, mbean_name);
    if (jname == NULL) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        jmx_send_attrs_error(mbean_name, nlen, "Error: out of memory");
        return;
    }
    objName = (*env)->NewObject(env, onClass, onCtor, jname);
    if ((*env)->ExceptionCheck(env) || objName == NULL) {
        jmx_describe_exception(env, &c, err, (int)sizeof(err));
        jmx_send_attrs_error(mbean_name, nlen, err);
        return;
    }
    info = (*env)->CallObjectMethod(env, server, getInfo, objName);
    if ((*env)->ExceptionCheck(env) || info == NULL) {
        if ((*env)->ExceptionCheck(env)) jmx_describe_exception(env, &c, err, (int)sizeof(err));
        else snprintf(err, sizeof(err), "Error: no MBeanInfo");
        jmx_send_attrs_error(mbean_name, nlen, err);
        return;
    }
    attrInfos = (jobjectArray)(*env)->CallObjectMethod(env, info, getAttrs);
    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); attrInfos = NULL; }
    attrCount = attrInfos ? (*env)->GetArrayLength(env, attrInfos) : 0;

    out.buf = payload;
    out.off = jmx_attrs_header(payload, mbean_name, nlen);
    /* Budget: header + name + terminator (2 empty strings) */
    out.budget = JMX_ATTR_BUDGET - 1 - 8 - 2 - (int)nlen - 4;

    for (ai = 0; ai < attrCount && out.budget > 0; ai++) {
        jobject attrInfo, value;
        jstring attrNameStr;
        jboolean readable;
        char aname[JMX_KEY_MAX + 1];
        char vbuf[JMX_VALUE_MAX + 1];

        if ((*env)->PushLocalFrame(env, 32) != 0) {
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
            break;
        }
        attrInfo = (*env)->GetObjectArrayElement(env, attrInfos, ai);
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); attrInfo = NULL; }
        if (attrInfo == NULL) goto next;

        readable = (*env)->CallBooleanMethod(env, attrInfo, isReadable);
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); readable = JNI_FALSE; }
        if (!readable) goto next;

        attrNameStr = (jstring)(*env)->CallObjectMethod(env, attrInfo, getAttrName);
        if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); attrNameStr = NULL; }
        if (attrNameStr == NULL) goto next;
        jstring_copy(env, attrNameStr, aname, (int)sizeof(aname));

        value = (*env)->CallObjectMethod(env, server, getAttribute, objName, attrNameStr);
        if ((*env)->ExceptionCheck(env)) {
            /* Unreadable at runtime (e.g. UnsupportedOperationException): skip */
            (*env)->ExceptionClear(env);
            goto next;
        }

        if (value == NULL) {
            jmx_attr_append(&out, aname, "null");
        } else if (c.composite_data != NULL && c.cd_get_type != NULL && c.cd_get != NULL &&
                   c.ct_key_set != NULL && c.set_to_array != NULL &&
                   (*env)->IsInstanceOf(env, value, c.composite_data)) {
            /* Decompose: "attr.subkey" = subvalue for each composite field */
            jobject type = (*env)->CallObjectMethod(env, value, c.cd_get_type);
            jobject keys = NULL;
            jobjectArray karr = NULL;
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); type = NULL; }
            if (type != NULL) keys = (*env)->CallObjectMethod(env, type, c.ct_key_set);
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); keys = NULL; }
            if (keys != NULL) karr = (jobjectArray)(*env)->CallObjectMethod(env, keys, c.set_to_array);
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); karr = NULL; }
            if (karr != NULL) {
                jsize k, kn = (*env)->GetArrayLength(env, karr);
                for (k = 0; k < kn && out.budget > 0; k++) {
                    char key[JMX_KEY_MAX * 2 + 2];
                    char sub[JMX_KEY_MAX + 1];
                    jobject kobj = (*env)->GetObjectArrayElement(env, karr, k);
                    jobject sv;
                    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); kobj = NULL; }
                    if (kobj == NULL) continue;
                    jobject_to_cstr(env, &c, kobj, sub, (int)sizeof(sub));
                    sv = (*env)->CallObjectMethod(env, value, c.cd_get, kobj);
                    if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); sv = NULL; }
                    jmx_format_value(env, &c, sv, vbuf, (int)sizeof(vbuf));
                    snprintf(key, sizeof(key), "%s.%s", aname, sub);
                    jmx_attr_append(&out, key, vbuf);
                    if (sv) (*env)->DeleteLocalRef(env, sv);
                    (*env)->DeleteLocalRef(env, kobj);
                }
            }
        } else if (c.tabular_data != NULL && c.td_size != NULL &&
                   (*env)->IsInstanceOf(env, value, c.tabular_data)) {
            jint rows = (*env)->CallIntMethod(env, value, c.td_size);
            if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); rows = 0; }
            snprintf(vbuf, sizeof(vbuf), "<TabularData rows=%d>", (int)rows);
            jmx_attr_append(&out, aname, vbuf);
        } else {
            jmx_format_value(env, &c, value, vbuf, (int)sizeof(vbuf));
            jmx_attr_append(&out, aname, vbuf);
        }
    next:
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        (*env)->PopLocalFrame(env, NULL);
    }

    /* Terminator: empty key + empty value */
    out.off += protocol_encode_string(payload + out.off, "", 0);
    out.off += protocol_encode_string(payload + out.off, "", 0);
    agent_send_message(JVMMON_MSG_JMX_DATA, payload, (uint32_t)out.off);
    LOG_DEBUG("JMX: sent attrs for %s (%d bytes)", mbean_name, out.off);
}

void jmx_reader_send_mbean_attrs(jmx_reader_t *jr, const char *mbean_name) {
    JNIEnv *env;
    if (jr == NULL || mbean_name == NULL || mbean_name[0] == '\0') return;
    if ((*jr->agent->jvm)->GetEnv(jr->agent->jvm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) return;
    if ((*env)->PushLocalFrame(env, 64) != 0) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        return;
    }
    send_mbean_attrs_impl(env, mbean_name);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->PopLocalFrame(env, NULL);
}

void jmx_reader_send_platform_info(jmx_reader_t *jr) {
    JNIEnv *env;
    if ((*jr->agent->jvm)->GetEnv(jr->agent->jvm, (void **)&env, JNI_VERSION_1_6) == JNI_OK) {
        send_platform_info_impl(jr, env);
    }
}

void jmx_reader_subscribe(jmx_reader_t *jr, const char *mbean_name) {
    jvmmon_mutex_lock(&jr->lock);
    if (jr->subscribed_count < 64) {
        /* Check for duplicate */
        int i;
        for (i = 0; i < jr->subscribed_count; i++) {
            if (strcmp(jr->subscribed[i], mbean_name) == 0) {
                jvmmon_mutex_unlock(&jr->lock);
                return;
            }
        }
        strncpy(jr->subscribed[jr->subscribed_count], mbean_name, 255);
        jr->subscribed[jr->subscribed_count][255] = '\0';
        jr->subscribed_count++;
        LOG_INFO("JMX: subscribed to '%s'", mbean_name);
    }
    jvmmon_mutex_unlock(&jr->lock);
}

void jmx_reader_unsubscribe(jmx_reader_t *jr, const char *mbean_name) {
    jvmmon_mutex_lock(&jr->lock);
    int i;
    for (i = 0; i < jr->subscribed_count; i++) {
        if (strcmp(jr->subscribed[i], mbean_name) == 0) {
            /* Shift remaining */
            int j;
            for (j = i; j < jr->subscribed_count - 1; j++) {
                strncpy(jr->subscribed[j], jr->subscribed[j + 1], 255);
            }
            jr->subscribed_count--;
            LOG_INFO("JMX: unsubscribed from '%s'", mbean_name);
            break;
        }
    }
    jvmmon_mutex_unlock(&jr->lock);
}
