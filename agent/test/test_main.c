/*
 * JVMMonitor - Native Agent Unit Tests
 * Minimal test framework: no dependencies, just assert + counters.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* Simple test framework */
static int tests_run = 0;
static int tests_passed = 0;
static int tests_failed = 0;

#define TEST(name) static void name(void)
#define RUN_TEST(name) do { \
    printf("  %-50s", #name); \
    tests_run++; \
    name(); \
    tests_passed++; \
    printf(" PASS\n"); \
} while(0)

#define ASSERT(cond) do { \
    if (!(cond)) { \
        printf(" FAIL\n    Assertion failed: %s (%s:%d)\n", #cond, __FILE__, __LINE__); \
        tests_failed++; \
        tests_passed--; \
        return; \
    } \
} while(0)

#define ASSERT_EQ(a, b) do { \
    if ((a) != (b)) { \
        printf(" FAIL\n    Expected %lld == %lld (%s:%d)\n", \
               (long long)(a), (long long)(b), __FILE__, __LINE__); \
        tests_failed++; \
        tests_passed--; \
        return; \
    } \
} while(0)

#define ASSERT_STR_EQ(a, b) do { \
    if (strcmp((a), (b)) != 0) { \
        printf(" FAIL\n    Expected \"%s\" == \"%s\" (%s:%d)\n", (a), (b), __FILE__, __LINE__); \
        tests_failed++; \
        tests_passed--; \
        return; \
    } \
} while(0)

/* ================================================================
 * Include the code under test
 * ================================================================ */

#include "jvmmon/protocol.h"
#include "jvmmon/platform.h"
#include "jvmmon/ring_buffer.h"

/* ================================================================
 * Protocol Tests
 * ================================================================ */

TEST(test_protocol_encode_decode_u8) {
    uint8_t buf[1];
    protocol_encode_u8(buf, 0xAB);
    ASSERT_EQ(protocol_decode_u8(buf), 0xAB);
}

TEST(test_protocol_encode_decode_u16) {
    uint8_t buf[2];
    protocol_encode_u16(buf, 0x1234);
    ASSERT_EQ(protocol_decode_u16(buf), 0x1234);
    /* Verify big-endian: high byte first */
    ASSERT_EQ(buf[0], 0x12);
    ASSERT_EQ(buf[1], 0x34);
}

TEST(test_protocol_encode_decode_u32) {
    uint8_t buf[4];
    protocol_encode_u32(buf, 0xDEADBEEF);
    ASSERT_EQ(protocol_decode_u32(buf), 0xDEADBEEF);
    ASSERT_EQ(buf[0], 0xDE);
    ASSERT_EQ(buf[1], 0xAD);
    ASSERT_EQ(buf[2], 0xBE);
    ASSERT_EQ(buf[3], 0xEF);
}

TEST(test_protocol_encode_decode_u64) {
    uint8_t buf[8];
    uint64_t val = 0x0102030405060708ULL;
    protocol_encode_u64(buf, val);
    ASSERT_EQ(protocol_decode_u64(buf), val);
    ASSERT_EQ(buf[0], 0x01);
    ASSERT_EQ(buf[7], 0x08);
}

TEST(test_protocol_encode_decode_i32_negative) {
    uint8_t buf[4];
    protocol_encode_i32(buf, -12345);
    ASSERT_EQ(protocol_decode_i32(buf), -12345);
}

TEST(test_protocol_encode_decode_i64_negative) {
    uint8_t buf[8];
    protocol_encode_i64(buf, -9876543210LL);
    ASSERT_EQ(protocol_decode_i64(buf), -9876543210LL);
}

TEST(test_protocol_encode_string) {
    uint8_t buf[64];
    const char *str = "Hello";
    int len = protocol_encode_string(buf, str, 5);
    ASSERT_EQ(len, 7); /* 2 (length prefix) + 5 (data) */
    ASSERT_EQ(protocol_decode_u16(buf), 5);
    ASSERT(memcmp(buf + 2, "Hello", 5) == 0);
}

TEST(test_protocol_encode_string_empty) {
    uint8_t buf[16];
    int len = protocol_encode_string(buf, NULL, 0);
    ASSERT_EQ(len, 2); /* just the length prefix */
    ASSERT_EQ(protocol_decode_u16(buf), 0);
}

TEST(test_protocol_encode_header) {
    uint8_t buf[JVMMON_HEADER_SIZE];
    int len = protocol_encode_header(buf, JVMMON_MSG_CPU_SAMPLE, 256);
    ASSERT_EQ(len, JVMMON_HEADER_SIZE);
    ASSERT_EQ(protocol_decode_u32(buf), JVMMON_PROTOCOL_MAGIC);
    ASSERT_EQ(buf[4], JVMMON_PROTOCOL_VERSION);
    ASSERT_EQ(buf[5], JVMMON_MSG_CPU_SAMPLE);
    ASSERT_EQ(protocol_decode_u32(buf + 6), 256);
}

TEST(test_protocol_validate_header_valid) {
    uint8_t buf[JVMMON_HEADER_SIZE];
    protocol_encode_header(buf, JVMMON_MSG_GC_EVENT, 100);
    uint32_t payload_len = 0;
    int type = protocol_validate_header(buf, &payload_len);
    ASSERT_EQ(type, JVMMON_MSG_GC_EVENT);
    ASSERT_EQ(payload_len, 100);
}

TEST(test_protocol_validate_header_bad_magic) {
    uint8_t buf[JVMMON_HEADER_SIZE];
    protocol_encode_header(buf, JVMMON_MSG_GC_EVENT, 100);
    buf[0] = 0xFF; /* corrupt magic */
    uint32_t payload_len = 0;
    int type = protocol_validate_header(buf, &payload_len);
    ASSERT_EQ(type, -1);
}

TEST(test_protocol_validate_header_bad_version) {
    uint8_t buf[JVMMON_HEADER_SIZE];
    protocol_encode_header(buf, JVMMON_MSG_GC_EVENT, 100);
    buf[4] = 99; /* wrong version */
    uint32_t payload_len = 0;
    int type = protocol_validate_header(buf, &payload_len);
    ASSERT_EQ(type, -1);
}

TEST(test_protocol_validate_header_payload_too_large) {
    uint8_t buf[JVMMON_HEADER_SIZE];
    protocol_encode_header(buf, JVMMON_MSG_GC_EVENT, JVMMON_MAX_PAYLOAD + 1);
    uint32_t payload_len = 0;
    int type = protocol_validate_header(buf, &payload_len);
    ASSERT_EQ(type, -1);
}

TEST(test_protocol_encode_bytes) {
    uint8_t buf[64];
    uint8_t data[] = {0xAA, 0xBB, 0xCC};
    int len = protocol_encode_bytes(buf, data, 3);
    ASSERT_EQ(len, 7); /* 4 (length) + 3 (data) */
    ASSERT_EQ(protocol_decode_u32(buf), 3);
    ASSERT_EQ(buf[4], 0xAA);
    ASSERT_EQ(buf[5], 0xBB);
    ASSERT_EQ(buf[6], 0xCC);
}

TEST(test_protocol_all_message_types_distinct) {
    /* Ensure no two message type constants have the same value */
    int types[] = {
        JVMMON_MSG_HANDSHAKE, JVMMON_MSG_HEARTBEAT, JVMMON_MSG_COMMAND,
        JVMMON_MSG_COMMAND_RESP, JVMMON_MSG_CPU_SAMPLE, JVMMON_MSG_GC_EVENT,
        JVMMON_MSG_THREAD_SNAPSHOT, JVMMON_MSG_THREAD_EVENT,
        JVMMON_MSG_MEMORY_SNAPSHOT, JVMMON_MSG_CLASS_INFO, JVMMON_MSG_ALARM,
        JVMMON_MSG_MODULE_EVENT, JVMMON_MSG_ALLOC_SAMPLE,
        JVMMON_MSG_MONITOR_EVENT, JVMMON_MSG_METHOD_INFO
    };
    int n = sizeof(types) / sizeof(types[0]);
    int i, j;
    for (i = 0; i < n; i++) {
        for (j = i + 1; j < n; j++) {
            ASSERT(types[i] != types[j]);
        }
    }
}

/* ================================================================
 * Ring Buffer Tests
 * ================================================================ */

TEST(test_ring_buffer_init_destroy) {
    ring_buffer_t rb;
    ASSERT_EQ(ring_buffer_init(&rb), 0);
    ASSERT(ring_buffer_is_empty(&rb));
    ASSERT_EQ(ring_buffer_size(&rb), 0);
    ASSERT_EQ(ring_buffer_dropped(&rb), 0);
    ring_buffer_destroy(&rb);
}

TEST(test_ring_buffer_push_pop_single) {
    ring_buffer_t rb;
    ring_buffer_init(&rb);

    uint8_t data[] = {1, 2, 3, 4, 5};
    ASSERT_EQ(ring_buffer_push(&rb, data, 5), 0);
    ASSERT(!ring_buffer_is_empty(&rb));
    ASSERT_EQ(ring_buffer_size(&rb), 1);

    uint8_t out[RING_BUFFER_SLOT_SIZE];
    int len = ring_buffer_pop(&rb, out);
    ASSERT_EQ(len, 5);
    ASSERT(memcmp(out, data, 5) == 0);
    ASSERT(ring_buffer_is_empty(&rb));

    ring_buffer_destroy(&rb);
}

TEST(test_ring_buffer_push_pop_multiple) {
    ring_buffer_t rb;
    ring_buffer_init(&rb);

    uint8_t d1[] = {0xAA};
    uint8_t d2[] = {0xBB, 0xCC};
    uint8_t d3[] = {0xDD, 0xEE, 0xFF};
    ring_buffer_push(&rb, d1, 1);
    ring_buffer_push(&rb, d2, 2);
    ring_buffer_push(&rb, d3, 3);
    ASSERT_EQ(ring_buffer_size(&rb), 3);

    uint8_t out[RING_BUFFER_SLOT_SIZE];
    int len;

    len = ring_buffer_pop(&rb, out);
    ASSERT_EQ(len, 1);
    ASSERT_EQ(out[0], 0xAA);

    len = ring_buffer_pop(&rb, out);
    ASSERT_EQ(len, 2);
    ASSERT_EQ(out[0], 0xBB);
    ASSERT_EQ(out[1], 0xCC);

    len = ring_buffer_pop(&rb, out);
    ASSERT_EQ(len, 3);
    ASSERT_EQ(out[0], 0xDD);

    ASSERT(ring_buffer_is_empty(&rb));
    ring_buffer_destroy(&rb);
}

TEST(test_ring_buffer_pop_empty_returns_zero) {
    ring_buffer_t rb;
    ring_buffer_init(&rb);

    uint8_t out[RING_BUFFER_SLOT_SIZE];
    ASSERT_EQ(ring_buffer_pop(&rb, out), 0);

    ring_buffer_destroy(&rb);
}

TEST(test_ring_buffer_full_drops) {
    ring_buffer_t rb;
    ring_buffer_init(&rb);

    uint8_t data[] = {0x42};
    int i;
    /* Fill to capacity */
    for (i = 0; i < RING_BUFFER_CAPACITY; i++) {
        ASSERT_EQ(ring_buffer_push(&rb, data, 1), 0);
    }
    ASSERT_EQ(ring_buffer_size(&rb), RING_BUFFER_CAPACITY);

    /* Next push should fail */
    ASSERT_EQ(ring_buffer_push(&rb, data, 1), -1);
    ASSERT_EQ(ring_buffer_dropped(&rb), 1);

    /* Pop one, then push succeeds again */
    uint8_t out[RING_BUFFER_SLOT_SIZE];
    ring_buffer_pop(&rb, out);
    ASSERT_EQ(ring_buffer_push(&rb, data, 1), 0);

    ring_buffer_destroy(&rb);
}

TEST(test_ring_buffer_fifo_order) {
    ring_buffer_t rb;
    ring_buffer_init(&rb);

    int i;
    for (i = 0; i < 100; i++) {
        uint8_t data[4];
        protocol_encode_u32(data, (uint32_t)i);
        ring_buffer_push(&rb, data, 4);
    }

    for (i = 0; i < 100; i++) {
        uint8_t out[RING_BUFFER_SLOT_SIZE];
        int len = ring_buffer_pop(&rb, out);
        ASSERT_EQ(len, 4);
        ASSERT_EQ(protocol_decode_u32(out), (uint32_t)i);
    }

    ring_buffer_destroy(&rb);
}

TEST(test_ring_buffer_wrap_around) {
    ring_buffer_t rb;
    ring_buffer_init(&rb);

    uint8_t data[] = {0x01};
    uint8_t out[RING_BUFFER_SLOT_SIZE];
    int i;

    /* Push and pop more than capacity to test wrap-around */
    for (i = 0; i < RING_BUFFER_CAPACITY * 3; i++) {
        data[0] = (uint8_t)(i & 0xFF);
        ASSERT_EQ(ring_buffer_push(&rb, data, 1), 0);
        int len = ring_buffer_pop(&rb, out);
        ASSERT_EQ(len, 1);
        ASSERT_EQ(out[0], (uint8_t)(i & 0xFF));
    }

    ASSERT(ring_buffer_is_empty(&rb));
    ASSERT_EQ(ring_buffer_dropped(&rb), 0);

    ring_buffer_destroy(&rb);
}

/* ================================================================
 * Platform Tests
 * ================================================================ */

TEST(test_platform_time_nanos_monotonic) {
    uint64_t t1 = jvmmon_time_nanos();
    uint64_t t2 = jvmmon_time_nanos();
    ASSERT(t2 >= t1);
}

TEST(test_platform_time_millis_reasonable) {
    uint64_t ms = jvmmon_time_millis();
    /* Should be after 2020-01-01 in millis */
    ASSERT(ms > 1577836800000ULL);
}

TEST(test_platform_atomic_load_store) {
    volatile int32_t val = 0;
    jvmmon_atomic_store(&val, 42);
    ASSERT_EQ(jvmmon_atomic_load(&val), 42);
    jvmmon_atomic_store(&val, -1);
    ASSERT_EQ(jvmmon_atomic_load(&val), -1);
}

TEST(test_platform_atomic_add) {
    volatile int32_t val = 10;
    int32_t result = jvmmon_atomic_add(&val, 5);
    ASSERT_EQ(result, 15);
    ASSERT_EQ(jvmmon_atomic_load(&val), 15);
    result = jvmmon_atomic_add(&val, -3);
    ASSERT_EQ(result, 12);
}

TEST(test_platform_atomic_cas_success) {
    volatile int32_t val = 100;
    int32_t old = jvmmon_atomic_cas(&val, 100, 200);
    ASSERT_EQ(old, 100);
    ASSERT_EQ(jvmmon_atomic_load(&val), 200);
}

TEST(test_platform_atomic_cas_failure) {
    volatile int32_t val = 100;
    int32_t old = jvmmon_atomic_cas(&val, 999, 200);
    ASSERT_EQ(old, 100); /* returns old value, no swap */
    ASSERT_EQ(jvmmon_atomic_load(&val), 100); /* unchanged */
}

TEST(test_platform_alloc_free) {
    void *p = jvmmon_alloc(1024);
    ASSERT(p != NULL);
    memset(p, 0xAA, 1024);
    jvmmon_free(p);
}

TEST(test_platform_calloc_zeroed) {
    uint8_t *p = (uint8_t *)jvmmon_calloc(256, 1);
    ASSERT(p != NULL);
    int i;
    for (i = 0; i < 256; i++) {
        ASSERT_EQ(p[i], 0);
    }
    jvmmon_free(p);
}

TEST(test_platform_getpid) {
    int pid = jvmmon_getpid();
    ASSERT(pid > 0);
}

TEST(test_platform_gethostname) {
    char buf[256] = {0};
    int ret = jvmmon_gethostname(buf, sizeof(buf));
    ASSERT_EQ(ret, 0);
    ASSERT(strlen(buf) > 0);
}

TEST(test_platform_sleep) {
    uint64_t t1 = jvmmon_time_nanos();
    jvmmon_sleep_ms(50);
    uint64_t t2 = jvmmon_time_nanos();
    uint64_t elapsed_ms = (t2 - t1) / 1000000;
    ASSERT(elapsed_ms >= 40); /* allow some slack */
    ASSERT(elapsed_ms < 200);
}

/* ================================================================
 * Protocol Full Message Roundtrip Tests
 * ================================================================ */

TEST(test_protocol_gc_event_roundtrip) {
    uint8_t buf[JVMMON_HEADER_SIZE + 64];
    uint8_t *payload = buf + JVMMON_HEADER_SIZE;
    int off = 0;

    uint64_t ts = 1711700000000ULL;
    uint8_t gc_type = 3;
    uint64_t duration = 150000000ULL; /* 150ms in nanos */
    int32_t gc_count = 42;
    int32_t full_gc_count = 5;

    off += protocol_encode_u64(payload + off, ts);
    off += protocol_encode_u8(payload + off, gc_type);
    off += protocol_encode_u64(payload + off, duration);
    off += protocol_encode_i32(payload + off, gc_count);
    off += protocol_encode_i32(payload + off, full_gc_count);

    protocol_encode_header(buf, JVMMON_MSG_GC_EVENT, (uint32_t)off);

    /* Decode */
    uint32_t plen;
    int type = protocol_validate_header(buf, &plen);
    ASSERT_EQ(type, JVMMON_MSG_GC_EVENT);
    ASSERT_EQ(plen, (uint32_t)off);

    int roff = 0;
    ASSERT_EQ(protocol_decode_u64(payload + roff), ts); roff += 8;
    ASSERT_EQ(protocol_decode_u8(payload + roff), gc_type); roff += 1;
    ASSERT_EQ(protocol_decode_u64(payload + roff), duration); roff += 8;
    ASSERT_EQ(protocol_decode_i32(payload + roff), gc_count); roff += 4;
    ASSERT_EQ(protocol_decode_i32(payload + roff), full_gc_count);
}

TEST(test_protocol_memory_snapshot_roundtrip) {
    uint8_t payload[64];
    int off = 0;

    int64_t heap_used = 536870912LL;  /* 512MB */
    int64_t heap_max = 1073741824LL;  /* 1GB */
    int64_t nonheap_used = 67108864LL; /* 64MB */
    int64_t nonheap_max = 268435456LL; /* 256MB */

    off += protocol_encode_u64(payload + off, 1711700000000ULL);
    off += protocol_encode_i64(payload + off, heap_used);
    off += protocol_encode_i64(payload + off, heap_max);
    off += protocol_encode_i64(payload + off, nonheap_used);
    off += protocol_encode_i64(payload + off, nonheap_max);

    int roff = 8; /* skip timestamp */
    ASSERT_EQ(protocol_decode_i64(payload + roff), heap_used); roff += 8;
    ASSERT_EQ(protocol_decode_i64(payload + roff), heap_max); roff += 8;
    ASSERT_EQ(protocol_decode_i64(payload + roff), nonheap_used); roff += 8;
    ASSERT_EQ(protocol_decode_i64(payload + roff), nonheap_max);
}

TEST(test_protocol_alarm_roundtrip) {
    uint8_t payload[256];
    int off = 0;
    const char *msg = "GC pause > 200ms";
    uint16_t msg_len = (uint16_t)strlen(msg);

    off += protocol_encode_u64(payload + off, jvmmon_time_millis());
    off += protocol_encode_u8(payload + off, 2);  /* alarm type */
    off += protocol_encode_u8(payload + off, 1);  /* severity WARNING */
    off += protocol_encode_u64(payload + off, 250000ULL); /* value * 1000 */
    off += protocol_encode_u64(payload + off, 200000ULL); /* threshold * 1000 */
    off += protocol_encode_string(payload + off, msg, msg_len);

    int roff = 8; /* skip ts */
    ASSERT_EQ(protocol_decode_u8(payload + roff), 2); roff++;
    ASSERT_EQ(protocol_decode_u8(payload + roff), 1); roff++;
    ASSERT_EQ(protocol_decode_u64(payload + roff), 250000ULL); roff += 8;
    ASSERT_EQ(protocol_decode_u64(payload + roff), 200000ULL); roff += 8;
    uint16_t slen = protocol_decode_u16(payload + roff); roff += 2;
    ASSERT_EQ(slen, msg_len);
    ASSERT(memcmp(payload + roff, msg, msg_len) == 0);
}

/* ================================================================
 * Platform thread / socket lifecycle tests
 * ================================================================ */

static volatile int32_t g_test_thread_ran = 0;

static void *test_thread_fn(void *arg) {
    (void)arg;
    jvmmon_atomic_store(&g_test_thread_ran, 1);
    return NULL;
}

TEST(test_platform_thread_join_idempotent) {
    jvmmon_thread_t never_started;
    jvmmon_thread_t t;
    memset(&never_started, 0, sizeof(never_started));
    memset(&t, 0, sizeof(t));
    /* Joining a zeroed (never started) thread must be a no-op, not a crash */
    jvmmon_thread_join(&never_started);
    jvmmon_atomic_store(&g_test_thread_ran, 0);
    ASSERT_EQ(jvmmon_thread_create(&t, test_thread_fn, NULL), 0);
    jvmmon_thread_join(&t);
    ASSERT_EQ(jvmmon_atomic_load(&g_test_thread_ran), 1);
    /* Second join must be a no-op */
    jvmmon_thread_join(&t);
    ASSERT_EQ(t.started, 0);
}

static void *test_self_join_fn(void *arg) {
    jvmmon_thread_t *self = (jvmmon_thread_t *)arg;
    /* Wait until the creator has published the handle */
    while (!self->started) jvmmon_sleep_ms(1);
    if (jvmmon_thread_is_current(self)) {
        jvmmon_thread_join(self);   /* must not deadlock */
        jvmmon_atomic_store(&g_test_thread_ran, 2);
    }
    return NULL;
}

TEST(test_platform_thread_self_join_skipped) {
    static jvmmon_thread_t t;
    int waited = 0;
    memset(&t, 0, sizeof(t));
    jvmmon_atomic_store(&g_test_thread_ran, 0);
    ASSERT(!jvmmon_thread_is_current(&t));
    ASSERT_EQ(jvmmon_thread_create(&t, test_self_join_fn, &t), 0);
    while (jvmmon_atomic_load(&g_test_thread_ran) != 2 && waited < 2000) {
        jvmmon_sleep_ms(5);
        waited += 5;
    }
    ASSERT_EQ(jvmmon_atomic_load(&g_test_thread_ran), 2);
    ASSERT(!jvmmon_thread_is_current(&t));
}

TEST(test_platform_socket_wait_readable_timeout) {
    jvmmon_socket_t s = jvmmon_socket_listen("127.0.0.1", 0, 1);
    ASSERT(s != JVMMON_INVALID_SOCKET);
    uint64_t t0 = jvmmon_time_millis();
    ASSERT_EQ(jvmmon_socket_wait_readable(s, 50), 0);
    ASSERT(jvmmon_time_millis() - t0 >= 40);
    jvmmon_socket_close(s);
}

static jvmmon_socket_t g_test_listen_sock = JVMMON_INVALID_SOCKET;
static volatile int32_t g_test_accept_returned = 0;

static void *test_accept_fn(void *arg) {
    (void)arg;
    jvmmon_socket_t c = jvmmon_socket_accept(g_test_listen_sock);
    if (c != JVMMON_INVALID_SOCKET) jvmmon_socket_close(c);
    jvmmon_atomic_store(&g_test_accept_returned, 1);
    return NULL;
}

TEST(test_platform_socket_shutdown_wakes_accept) {
    jvmmon_thread_t t;
    int waited = 0;
    memset(&t, 0, sizeof(t));
    g_test_listen_sock = jvmmon_socket_listen("127.0.0.1", 0, 1);
    ASSERT(g_test_listen_sock != JVMMON_INVALID_SOCKET);
    jvmmon_atomic_store(&g_test_accept_returned, 0);
    ASSERT_EQ(jvmmon_thread_create(&t, test_accept_fn, NULL), 0);
    jvmmon_sleep_ms(50);    /* let the thread block in accept() */
    jvmmon_socket_shutdown(g_test_listen_sock);
    while (!jvmmon_atomic_load(&g_test_accept_returned) && waited < 2000) {
        jvmmon_sleep_ms(5);
        waited += 5;
    }
    ASSERT_EQ(jvmmon_atomic_load(&g_test_accept_returned), 1);
    jvmmon_thread_join(&t);
    jvmmon_socket_close(g_test_listen_sock);
    g_test_listen_sock = JVMMON_INVALID_SOCKET;
}

/* ================================================================
 * Main
 * ================================================================ */

/* ================================================================
 * Method info cache tests (jvmmon/method_cache.h, header-only)
 * ================================================================ */

#include "jvmmon/method_cache.h"

TEST(test_mcache_insert_lookup) {
    method_cache_t mc;
    mc_entry_t *e;
    ASSERT_EQ(mc_init(&mc), 0);
    ASSERT(mc_lookup(&mc, 0x1000) == NULL);
    e = mc_insert(&mc, 0x1000);
    ASSERT(e != NULL);
    ASSERT_EQ(mc_set_names(e, "com.example.Foo", "bar"), 0);
    ASSERT(mc_lookup(&mc, 0x1000) == e);
    ASSERT_STR_EQ(mc_class_name(e), "com.example.Foo");
    ASSERT_STR_EQ(mc_method_name(e), "bar");
    ASSERT(mc_insert(&mc, 0x1000) == e);      /* no duplicate */
    ASSERT(mc_insert(&mc, 0) == NULL);        /* 0 is the empty marker */
    mc_destroy(&mc);
    ASSERT(mc.slots == NULL);
}

TEST(test_mcache_bounded_eviction) {
    method_cache_t mc;
    uint64_t id;
    uint32_t i, found = 0;
    ASSERT_EQ(mc_init(&mc), 0);
    /* 4x the capacity: the table never grows, every id stays findable right after insert */
    for (id = 1; id <= MCACHE_SLOTS * 4; id++) {
        mc_entry_t *e = mc_insert(&mc, id * 16);
        ASSERT(e != NULL);
        ASSERT_EQ(mc_set_names(e, "C", "m"), 0);
        ASSERT(mc_lookup(&mc, id * 16) == e);
    }
    ASSERT(mc.count <= MCACHE_SLOTS);
    ASSERT(mc.evictions > 0);
    for (i = 0; i < MCACHE_SLOTS; i++) if (mc.slots[i].id != 0) found++;
    ASSERT_EQ(found, mc.count);
    mc_destroy(&mc);
}

TEST(test_mcache_generation_reset) {
    method_cache_t mc;
    mc_entry_t *e;
    ASSERT_EQ(mc_init(&mc), 0);
    e = mc_insert(&mc, 0x2000);
    ASSERT(e->sent_gen != mc.gen);            /* never sent */
    e->sent_gen = mc.gen;                     /* METHOD_INFO sent on this connection */
    ASSERT(e->sent_gen == mc.gen);
    mc_new_connection(&mc);                   /* new collector: must be re-sent */
    ASSERT(e->sent_gen != mc.gen);
    mc.gen = 0xFFFFFFFFu;                     /* wrap-around clears marks */
    e->sent_gen = mc.gen;
    mc_new_connection(&mc);
    ASSERT_EQ(mc.gen, 1);
    ASSERT_EQ(e->sent_gen, 0);
    mc_destroy(&mc);
}

TEST(test_mcache_line_for_bci) {
    /* Unsorted on purpose: mc_sort_lines orders by BCI */
    mc_line_t lines[4] = { {10, 22}, {0, 20}, {25, 30}, {4, 21} };
    mc_sort_lines(lines, 4);
    ASSERT_EQ(lines[0].start_bci, 0);
    ASSERT_EQ(lines[3].start_bci, 25);
    ASSERT_EQ(mc_line_for_bci(lines, 4, 0), 20);
    ASSERT_EQ(mc_line_for_bci(lines, 4, 3), 20);
    ASSERT_EQ(mc_line_for_bci(lines, 4, 4), 21);
    ASSERT_EQ(mc_line_for_bci(lines, 4, 24), 22);
    ASSERT_EQ(mc_line_for_bci(lines, 4, 1000), 30);
    ASSERT_EQ(mc_line_for_bci(lines, 4, -3), -3);   /* native frame kept */
    ASSERT_EQ(mc_line_for_bci(NULL, -1, 7), -1);    /* no line table */
    ASSERT_EQ(mc_line_for_bci(lines + 3, 1, 5), -1); /* before first row */
}

TEST(test_mcache_sig_to_java_name) {
    char buf[64];
    mc_sig_to_java_name("Lcom/example/Foo;", buf, sizeof(buf));
    ASSERT_STR_EQ(buf, "com.example.Foo");
    mc_sig_to_java_name("Ljava/util/Map$Entry;", buf, sizeof(buf));
    ASSERT_STR_EQ(buf, "java.util.Map$Entry");
    mc_sig_to_java_name("[Ljava/lang/String;", buf, sizeof(buf));
    ASSERT_STR_EQ(buf, "[Ljava.lang.String;");
    mc_sig_to_java_name("Lcom/example/VeryLongName;", buf, 8);
    ASSERT_STR_EQ(buf, "com.exa");
    mc_sig_to_java_name(NULL, buf, sizeof(buf));
    ASSERT_STR_EQ(buf, "");
}

TEST(test_mcache_method_info_encoding) {
    method_cache_t mc;
    mc_entry_t *e;
    uint8_t buf[64];
    int off;
    ASSERT_EQ(mc_init(&mc), 0);
    e = mc_insert(&mc, 0x7f00deadbeefULL);
    mc_set_names(e, "a.B", "run");
    off = mc_append_method_info(buf, 0, sizeof(buf), e);
    ASSERT_EQ(off, 8 + 2 + 3 + 2 + 3);
    /* Wire format read by AgentConnection.processMethodInfo */
    ASSERT_EQ(protocol_decode_u64(buf), 0x7f00deadbeefULL);
    ASSERT_EQ(protocol_decode_u16(buf + 8), 3);
    ASSERT(memcmp(buf + 10, "a.B", 3) == 0);
    ASSERT_EQ(protocol_decode_u16(buf + 13), 3);
    ASSERT(memcmp(buf + 15, "run", 3) == 0);
    /* Does not fit: nothing written */
    ASSERT_EQ(mc_append_method_info(buf, off, off + 10, e), -1);
    mc_destroy(&mc);
}

TEST(test_mcache_exception_frames_offset) {
    uint8_t p[256];
    int off = 0, expect;
    off += protocol_encode_u64(p + off, 1);
    off += protocol_encode_i32(p + off, 1);
    off += protocol_encode_i32(p + off, 2);
    off += protocol_encode_i32(p + off, 3);
    off += protocol_encode_string(p + off, "Ljava/lang/X;", 13);
    off += protocol_encode_string(p + off, "msg", 3);
    off += protocol_encode_string(p + off, "", 0);
    off += protocol_encode_string(p + off, "", 0);
    off += protocol_encode_string(p + off, "LFoo;", 5);
    off += protocol_encode_string(p + off, "bar", 3);
    off += protocol_encode_i64(p + off, 7);
    off += protocol_encode_u8(p + off, 1);
    off += protocol_encode_string(p + off, "LCatch;", 7);
    off += protocol_encode_string(p + off, "handle", 6);
    expect = off;
    off += protocol_encode_u16(p + off, 1);
    off += protocol_encode_u64(p + off, 0x1234);
    off += protocol_encode_i32(p + off, 5);
    ASSERT_EQ(mc_exception_frames_offset(p, off), expect);
    ASSERT_EQ(mc_exception_frames_offset(p, expect - 1), -1);   /* truncated */
    /* Not caught: no catch strings */
    p[expect - 2 - 7 - 2 - 6 - 1] = 0;
    ASSERT_EQ(mc_exception_frames_offset(p, off), expect - 2 - 7 - 2 - 6);
}

/* ================================================================
 * Module registry: base level and auto-disable timers
 * (module_registry.c compiled in, agent_send_message stubbed)
 * ================================================================ */

#include "../src/module_registry.c"

static int stub_msgs = 0;
int agent_send_message(uint8_t msg_type, const uint8_t *payload, uint32_t payload_len) {
    (void)msg_type; (void)payload; (void)payload_len;
    stub_msgs++;
    return 0;
}

static int fake_level = 0, fake_activations = 0, fake_deactivations = 0;
static int fake_activate(int level, const char *target, void *ctx) {
    (void)target; (void)ctx;
    fake_level = level;
    fake_activations++;
    return 0;
}
static int fake_deactivate(int level, void *ctx) {
    (void)level; (void)ctx;
    fake_level = 0;
    fake_deactivations++;
    return 0;
}

static jvmmon_agent_t fake_agent;

static module_registry_t *fake_registry(void) {
    module_registry_t *mr;
    memset(&fake_agent, 0, sizeof(fake_agent));
    fake_agent.running = 1;
    mr = module_registry_create(&fake_agent);
    fake_level = fake_activations = fake_deactivations = 0;
    module_registry_register(mr, "os", 3, fake_activate, fake_deactivate, NULL, NULL, NULL);
    return mr;
}

TEST(test_registry_base_level_timed_enable_is_permanent) {
    module_registry_t *mr = fake_registry();
    jvmmon_module_t *m;
    ASSERT_EQ(module_registry_enable_base(mr, "os", 1), 0);
    m = module_registry_find(mr, "os");
    ASSERT_EQ(m->base_level, 1);
    ASSERT_EQ(m->current_level, 1);
    ASSERT_EQ(fake_activations, 1);
    /* GUI "Enable" (level 1, 300 s) on an auto-activated module: no timer */
    ASSERT_EQ(module_registry_enable(mr, "os", 1, NULL, 300), 0);
    ASSERT_EQ(m->auto_disable_at, 0);
    ASSERT_EQ(fake_activations, 1);      /* not activated twice */
    module_registry_check_timers(mr);
    ASSERT_EQ(m->current_level, 1);
    module_registry_destroy(mr);
}

TEST(test_registry_timer_reverts_to_base_level) {
    module_registry_t *mr = fake_registry();
    jvmmon_module_t *m;
    module_registry_enable_base(mr, "os", 1);
    m = module_registry_find(mr, "os");
    ASSERT_EQ(module_registry_enable(mr, "os", 2, NULL, 300), 0);
    ASSERT_EQ(m->current_level, 2);
    ASSERT(m->auto_disable_at > 0);
    m->auto_disable_at = 1;              /* expired */
    stub_msgs = 0;
    module_registry_check_timers(mr);
    ASSERT_EQ(m->current_level, 1);      /* back to base, not off */
    ASSERT_EQ(fake_level, 1);
    ASSERT_EQ(m->auto_disable_at, 0);
    ASSERT_EQ(stub_msgs, 1);             /* MODULE_EVENT 2 -> 1 */
    module_registry_destroy(mr);
}

TEST(test_registry_timer_disables_on_demand_module) {
    module_registry_t *mr = fake_registry();
    jvmmon_module_t *m = module_registry_find(mr, "os");
    ASSERT_EQ(m->base_level, 0);
    ASSERT_EQ(module_registry_enable(mr, "os", 1, NULL, 300), 0);
    ASSERT(m->auto_disable_at > 0);
    m->auto_disable_at = 1;
    module_registry_check_timers(mr);
    ASSERT_EQ(m->current_level, 0);
    ASSERT_EQ(fake_level, 0);
    ASSERT_EQ(fake_deactivations, 1);
    module_registry_destroy(mr);
}

int main(void) {
    jvmmon_socket_init();

    printf("\n=== Protocol Tests ===\n");
    RUN_TEST(test_protocol_encode_decode_u8);
    RUN_TEST(test_protocol_encode_decode_u16);
    RUN_TEST(test_protocol_encode_decode_u32);
    RUN_TEST(test_protocol_encode_decode_u64);
    RUN_TEST(test_protocol_encode_decode_i32_negative);
    RUN_TEST(test_protocol_encode_decode_i64_negative);
    RUN_TEST(test_protocol_encode_string);
    RUN_TEST(test_protocol_encode_string_empty);
    RUN_TEST(test_protocol_encode_header);
    RUN_TEST(test_protocol_validate_header_valid);
    RUN_TEST(test_protocol_validate_header_bad_magic);
    RUN_TEST(test_protocol_validate_header_bad_version);
    RUN_TEST(test_protocol_validate_header_payload_too_large);
    RUN_TEST(test_protocol_encode_bytes);
    RUN_TEST(test_protocol_all_message_types_distinct);

    printf("\n=== Ring Buffer Tests ===\n");
    RUN_TEST(test_ring_buffer_init_destroy);
    RUN_TEST(test_ring_buffer_push_pop_single);
    RUN_TEST(test_ring_buffer_push_pop_multiple);
    RUN_TEST(test_ring_buffer_pop_empty_returns_zero);
    RUN_TEST(test_ring_buffer_full_drops);
    RUN_TEST(test_ring_buffer_fifo_order);
    RUN_TEST(test_ring_buffer_wrap_around);

    printf("\n=== Platform Tests ===\n");
    RUN_TEST(test_platform_time_nanos_monotonic);
    RUN_TEST(test_platform_time_millis_reasonable);
    RUN_TEST(test_platform_atomic_load_store);
    RUN_TEST(test_platform_atomic_add);
    RUN_TEST(test_platform_atomic_cas_success);
    RUN_TEST(test_platform_atomic_cas_failure);
    RUN_TEST(test_platform_alloc_free);
    RUN_TEST(test_platform_calloc_zeroed);
    RUN_TEST(test_platform_getpid);
    RUN_TEST(test_platform_gethostname);
    RUN_TEST(test_platform_sleep);
    RUN_TEST(test_platform_thread_join_idempotent);
    RUN_TEST(test_platform_thread_self_join_skipped);
    RUN_TEST(test_platform_socket_wait_readable_timeout);
    RUN_TEST(test_platform_socket_shutdown_wakes_accept);

    printf("\n=== Protocol Roundtrip Tests ===\n");
    RUN_TEST(test_protocol_gc_event_roundtrip);
    RUN_TEST(test_protocol_memory_snapshot_roundtrip);
    RUN_TEST(test_protocol_alarm_roundtrip);

    printf("\n=== Method Cache Tests ===\n");
    RUN_TEST(test_mcache_insert_lookup);
    RUN_TEST(test_mcache_bounded_eviction);
    RUN_TEST(test_mcache_generation_reset);
    RUN_TEST(test_mcache_line_for_bci);
    RUN_TEST(test_mcache_sig_to_java_name);
    RUN_TEST(test_mcache_method_info_encoding);
    RUN_TEST(test_mcache_exception_frames_offset);

    printf("\n=== Module Registry Tests ===\n");
    RUN_TEST(test_registry_base_level_timed_enable_is_permanent);
    RUN_TEST(test_registry_timer_reverts_to_base_level);
    RUN_TEST(test_registry_timer_disables_on_demand_module);

    jvmmon_socket_cleanup();

    printf("\n========================================\n");
    printf("Results: %d/%d passed, %d failed\n", tests_passed, tests_run, tests_failed);
    printf("========================================\n\n");

    return tests_failed > 0 ? 1 : 0;
}
