/*
 * JVMMonitor - Method info cache (header-only, pure logic, no JVMTI calls)
 *
 * Used by the transport send thread to:
 *  - remember which jmethodIDs were already described to the current collector
 *    with a METHOD_INFO message (reset on every new collector connection, via a
 *    connection generation counter: O(1) reset);
 *  - cache the resolved class/method names and the line number table of each
 *    method, so that bytecode indexes (BCI) in CPU samples can be converted to
 *    source line numbers without calling JVMTI for every sample.
 *
 * Bounded: a fixed-size open-addressing table (MCACHE_SLOTS slots, at most
 * MCACHE_PROBES probes). When the probe window is full the entry in the home
 * slot is evicted (its heap data freed). Not thread-safe: single owner thread.
 */
#ifndef JVMMON_METHOD_CACHE_H
#define JVMMON_METHOD_CACHE_H

#include <stdint.h>
#include <string.h>
#include "platform.h"
#include "protocol.h"

#define MCACHE_SLOTS   4096   /* must be a power of 2 */
#define MCACHE_PROBES  8
#define MCACHE_NAME_MAX 400   /* max bytes of a class or method name sent */

/* Line number table row: first BCI of the row and its source line */
typedef struct {
    int32_t start_bci;
    int32_t line;
} mc_line_t;

typedef struct {
    uint64_t   id;          /* jmethodID; 0 = empty slot */
    uint32_t   sent_gen;    /* connection generation of the last METHOD_INFO sent; 0 = never */
    int32_t    resolved;    /* 1 = names valid, -1 = unresolvable (method unloaded / error) */
    int32_t    line_count;  /* number of rows in 'lines'; -1 = no line table */
    mc_line_t *lines;       /* heap, sorted by start_bci (NULL if line_count <= 0) */
    char      *names;       /* heap: "className\0methodName\0" (NULL if unresolved) */
} mc_entry_t;

typedef struct {
    mc_entry_t *slots;
    uint32_t    gen;        /* current connection generation (never 0) */
    uint32_t    count;      /* occupied slots */
    uint32_t    evictions;
} method_cache_t;

static inline void mc_entry_clear(mc_entry_t *e) {
    if (e->lines) jvmmon_free(e->lines);
    if (e->names) jvmmon_free(e->names);
    memset(e, 0, sizeof(*e));
}

static inline int mc_init(method_cache_t *mc) {
    memset(mc, 0, sizeof(*mc));
    mc->slots = (mc_entry_t *)jvmmon_calloc(MCACHE_SLOTS, sizeof(mc_entry_t));
    if (mc->slots == NULL) return -1;
    mc->gen = 1;
    return 0;
}

static inline void mc_destroy(method_cache_t *mc) {
    uint32_t i;
    if (mc->slots == NULL) return;
    for (i = 0; i < MCACHE_SLOTS; i++) {
        if (mc->slots[i].id != 0) mc_entry_clear(&mc->slots[i]);
    }
    jvmmon_free(mc->slots);
    mc->slots = NULL;
    mc->count = 0;
}

/* New collector connection: every method must be described again */
static inline void mc_new_connection(method_cache_t *mc) {
    mc->gen++;
    if (mc->gen == 0) {
        /* Wrapped: clear all sent marks so that no stale generation matches */
        uint32_t i;
        mc->gen = 1;
        if (mc->slots != NULL) {
            for (i = 0; i < MCACHE_SLOTS; i++) mc->slots[i].sent_gen = 0;
        }
    }
}

static inline uint32_t mc_hash(uint64_t id) {
    /* 64-bit mix (jmethodIDs are aligned pointers: low bits carry no entropy) */
    id ^= id >> 33;
    id *= 0xff51afd7ed558ccdULL;
    id ^= id >> 33;
    return (uint32_t)id & (MCACHE_SLOTS - 1);
}

static inline mc_entry_t *mc_lookup(method_cache_t *mc, uint64_t id) {
    uint32_t h, i;
    if (mc->slots == NULL || id == 0) return NULL;
    h = mc_hash(id);
    for (i = 0; i < MCACHE_PROBES; i++) {
        mc_entry_t *e = &mc->slots[(h + i) & (MCACHE_SLOTS - 1)];
        if (e->id == id) return e;
        if (e->id == 0) return NULL;
    }
    return NULL;
}

/* Insert a new (empty) entry for id. Evicts the home-slot entry when the probe
 * window is full. Returns NULL only if the cache is not initialized or id == 0. */
static inline mc_entry_t *mc_insert(method_cache_t *mc, uint64_t id) {
    uint32_t h, i;
    mc_entry_t *e;
    if (mc->slots == NULL || id == 0) return NULL;
    h = mc_hash(id);
    for (i = 0; i < MCACHE_PROBES; i++) {
        e = &mc->slots[(h + i) & (MCACHE_SLOTS - 1)];
        if (e->id == id) return e;
        if (e->id == 0) {
            e->id = id;
            mc->count++;
            return e;
        }
    }
    /* Window full: evict the home slot. Lookups stay correct because the
     * evicted slot is immediately reused (no hole is left in the chain). */
    e = &mc->slots[h];
    mc_entry_clear(e);
    e->id = id;
    mc->evictions++;
    return e;
}

/* Store names (copied, truncated to MCACHE_NAME_MAX bytes each) */
static inline int mc_set_names(mc_entry_t *e, const char *cls, const char *mname) {
    size_t cl = strlen(cls), ml = strlen(mname);
    char *p;
    if (cl > MCACHE_NAME_MAX) cl = MCACHE_NAME_MAX;
    if (ml > MCACHE_NAME_MAX) ml = MCACHE_NAME_MAX;
    p = (char *)jvmmon_alloc(cl + ml + 2);
    if (p == NULL) return -1;
    memcpy(p, cls, cl);
    p[cl] = '\0';
    memcpy(p + cl + 1, mname, ml);
    p[cl + 1 + ml] = '\0';
    if (e->names) jvmmon_free(e->names);
    e->names = p;
    e->resolved = 1;
    return 0;
}

static inline const char *mc_class_name(const mc_entry_t *e) {
    return e->names ? e->names : "";
}

static inline const char *mc_method_name(const mc_entry_t *e) {
    return e->names ? e->names + strlen(e->names) + 1 : "";
}

/* Map a BCI to a source line using a line table sorted by start_bci.
 * Negative BCIs (native frames, unknown) are returned unchanged.
 * Returns -1 when there is no table or the BCI precedes the first row. */
static inline int32_t mc_line_for_bci(const mc_line_t *lines, int32_t count, int32_t bci) {
    int32_t lo, hi, best = -1;
    if (bci < 0) return bci;
    if (lines == NULL || count <= 0) return -1;
    lo = 0;
    hi = count - 1;
    while (lo <= hi) {
        int32_t mid = lo + (hi - lo) / 2;
        if (lines[mid].start_bci <= bci) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return best >= 0 ? lines[best].line : -1;
}

/* Sort rows by start_bci (insertion sort: tables are small and usually sorted) */
static inline void mc_sort_lines(mc_line_t *lines, int32_t count) {
    int32_t i, j;
    for (i = 1; i < count; i++) {
        mc_line_t key = lines[i];
        j = i - 1;
        while (j >= 0 && lines[j].start_bci > key.start_bci) {
            lines[j + 1] = lines[j];
            j--;
        }
        lines[j + 1] = key;
    }
}

/* JVM class signature to Java name: "Lcom/example/Foo;" -> "com.example.Foo".
 * Other signatures (arrays, primitives) only get '/' replaced by '.'. */
static inline void mc_sig_to_java_name(const char *sig, char *out, int out_len) {
    int si = 0, oi = 0, end;
    if (out_len <= 0) return;
    if (sig == NULL) { out[0] = '\0'; return; }
    end = (int)strlen(sig);
    if (sig[0] == 'L' && end >= 2 && sig[end - 1] == ';') {
        si = 1;
        end--;
    }
    while (si < end && oi < out_len - 1) {
        out[oi++] = (sig[si] == '/') ? '.' : sig[si];
        si++;
    }
    out[oi] = '\0';
}

/* Bytes a METHOD_INFO record takes: u64 id + string class + string method */
static inline int mc_method_info_size(const mc_entry_t *e) {
    return 8 + 2 + (int)strlen(mc_class_name(e)) + 2 + (int)strlen(mc_method_name(e));
}

/* Append one METHOD_INFO record to buf at off. Returns the new offset, or -1
 * if it does not fit in cap bytes (nothing written). */
static inline int mc_append_method_info(uint8_t *buf, int off, int cap, const mc_entry_t *e) {
    const char *cn = mc_class_name(e);
    const char *mn = mc_method_name(e);
    if (off + mc_method_info_size(e) > cap) return -1;
    off += protocol_encode_u64(buf + off, e->id);
    off += protocol_encode_string(buf + off, cn, (uint16_t)strlen(cn));
    off += protocol_encode_string(buf + off, mn, (uint16_t)strlen(mn));
    return off;
}

/* Skip a protocol string (u16 length + bytes) at off. Returns new offset or -1. */
static inline int mc_skip_string(const uint8_t *p, int off, int len) {
    uint16_t sl;
    if (off + 2 > len) return -1;
    sl = protocol_decode_u16(p + off);
    if (off + 2 + sl > len) return -1;
    return off + 2 + sl;
}

/* Offset of the u16 frame count in an EXCEPTION payload (layout written by
 * exception_tracker_on_exception), or -1 if malformed. Layout:
 *   u64 ts, i32 thrown, i32 caught, i32 dropped, str excClass, str message,
 *   str causeClass, str causeMessage, str throwClass, str throwMethod,
 *   i64 location, u8 caught, [str catchClass, str catchMethod], u16 frames ... */
static inline int mc_exception_frames_offset(const uint8_t *p, int len) {
    int off = 20, i;
    for (i = 0; i < 6; i++) {
        off = mc_skip_string(p, off, len);
        if (off < 0) return -1;
    }
    if (off + 9 > len) return -1;
    off += 8;
    if (p[off++] != 0) {
        off = mc_skip_string(p, off, len);
        if (off < 0) return -1;
        off = mc_skip_string(p, off, len);
        if (off < 0) return -1;
    }
    if (off + 2 > len) return -1;
    return off;
}

#endif /* JVMMON_METHOD_CACHE_H */
