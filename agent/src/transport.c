/*
 * JVMMonitor - TCP Transport Implementation
 * Agent is the SERVER: listens on a port, accepts one client at a time.
 * When a client connects, sends handshake, then streams ring buffer data.
 * When client disconnects, goes back to accepting.
 */
#include "jvmmon/transport.h"
#include "jvmmon/protocol.h"
#include "jvmmon/module_registry.h"
#include <string.h>

#define HEARTBEAT_INTERVAL_MS  5000
#define SOCKET_POLL_MS         200   /* max wait in accept/recv before re-checking 'running' */

/* ── Client socket ownership ───────────────────────────
 * client_sock is published and cleared only under sock_lock. The send and
 * recv threads take a reference while they use it. disconnect_client() only
 * shuts the socket down (waking blocked send/recv); the descriptor is closed
 * by whoever drops the last reference, so a descriptor number can never be
 * closed (and reused) while another thread is still using it. */

static void close_client_locked(transport_ctx_t *ctx) {
    jvmmon_socket_close(ctx->client_sock);
    ctx->client_sock = JVMMON_INVALID_SOCKET;
    ctx->client_dead = 0;
}

static void disconnect_client(transport_ctx_t *ctx) {
    jvmmon_mutex_lock(&ctx->sock_lock);
    jvmmon_atomic_store(&ctx->connected, 0);
    if (ctx->client_sock != JVMMON_INVALID_SOCKET) {
        if (!ctx->client_dead) {
            jvmmon_socket_shutdown(ctx->client_sock);
            ctx->client_dead = 1;
        }
        if (ctx->client_refs == 0) {
            close_client_locked(ctx);
        }
    }
    jvmmon_mutex_unlock(&ctx->sock_lock);
}

static jvmmon_socket_t acquire_client(transport_ctx_t *ctx) {
    jvmmon_socket_t s = JVMMON_INVALID_SOCKET;
    jvmmon_mutex_lock(&ctx->sock_lock);
    if (jvmmon_atomic_load(&ctx->connected) &&
        ctx->client_sock != JVMMON_INVALID_SOCKET && !ctx->client_dead) {
        ctx->client_refs++;
        s = ctx->client_sock;
    }
    jvmmon_mutex_unlock(&ctx->sock_lock);
    return s;
}

static void release_client(transport_ctx_t *ctx, jvmmon_socket_t s) {
    jvmmon_mutex_lock(&ctx->sock_lock);
    if (ctx->client_refs > 0) ctx->client_refs--;
    if (ctx->client_dead && ctx->client_refs == 0 && ctx->client_sock == s) {
        close_client_locked(ctx);
    }
    jvmmon_mutex_unlock(&ctx->sock_lock);
}

static int client_slot_free(transport_ctx_t *ctx) {
    int is_free;
    jvmmon_mutex_lock(&ctx->sock_lock);
    is_free = (ctx->client_sock == JVMMON_INVALID_SOCKET);
    jvmmon_mutex_unlock(&ctx->sock_lock);
    return is_free;
}

static int send_handshake(transport_ctx_t *ctx, jvmmon_socket_t sock) {
    uint8_t buf[JVMMON_HEADER_SIZE + JVMMON_MAX_PAYLOAD];
    uint8_t *payload = buf + JVMMON_HEADER_SIZE;
    int off = 0;
    uint16_t hlen, jlen;

    off += protocol_encode_u32(payload + off, ctx->agent_version);
    off += protocol_encode_u32(payload + off, ctx->pid);

    hlen = (uint16_t)strlen(ctx->hostname);
    off += protocol_encode_string(payload + off, ctx->hostname, hlen);

    jlen = (uint16_t)strlen(ctx->jvm_info);
    off += protocol_encode_string(payload + off, ctx->jvm_info, jlen);

    protocol_encode_header(buf, JVMMON_MSG_HANDSHAKE, (uint32_t)off);

    return jvmmon_socket_send(sock, buf, JVMMON_HEADER_SIZE + off);
}

static int thread_hook_attach(transport_ctx_t *ctx, const char *name) {
    if (ctx->thread_attach == NULL) return 0;
    return ctx->thread_attach(name, ctx->thread_hook_user_data) == 0 ? 1 : 0;
}

/* The hook is cached when the thread starts: after a DETACH the agent state
 * (and this ctx) may already be wiped by a re-attach when the thread exits. */
typedef struct {
    transport_thread_detach_fn fn;
    void *user_data;
} thread_detach_hook_t;

static thread_detach_hook_t thread_hook_capture(transport_ctx_t *ctx) {
    thread_detach_hook_t h;
    h.fn = ctx->thread_detach;
    h.user_data = ctx->thread_hook_user_data;
    return h;
}

static void thread_hook_detach(thread_detach_hook_t hook, int attached) {
    if (attached && hook.fn != NULL) {
        hook.fn(hook.user_data);
    }
}

static void check_module_timers(transport_ctx_t *ctx) {
    if (ctx->command_user_data != NULL) {
        jvmmon_agent_t *ag = (jvmmon_agent_t *)ctx->command_user_data;
        if (ag->module_registry) {
            module_registry_check_timers(ag->module_registry);
        }
    }
}

/* ── Accept thread: listens for client connections ──── */

static void *accept_thread_fn(void *arg) {
    transport_ctx_t *ctx = (transport_ctx_t *)arg;

    while (jvmmon_atomic_load(&ctx->running)) {
        /* Bounded wait so that transport_stop() is noticed even if close()
         * of the listening socket does not wake a blocked accept(). */
        int ready = jvmmon_socket_wait_readable(ctx->server_sock, SOCKET_POLL_MS);
        if (ready == 0) continue;
        if (ready < 0) {
            if (jvmmon_atomic_load(&ctx->running)) jvmmon_sleep_ms(100);
            continue;
        }

        jvmmon_socket_t client = jvmmon_socket_accept(ctx->server_sock);
        if (client == JVMMON_INVALID_SOCKET) {
            if (jvmmon_atomic_load(&ctx->running)) {
                jvmmon_sleep_ms(100);
            }
            continue;
        }

        /* Drop the previous client (if any) and wait until the send/recv
         * threads have released it, so its descriptor is closed exactly once. */
        disconnect_client(ctx);
        while (jvmmon_atomic_load(&ctx->running) && !client_slot_free(ctx)) {
            jvmmon_sleep_ms(10);
        }
        if (!jvmmon_atomic_load(&ctx->running)) {
            jvmmon_socket_close(client);
            break;
        }

        jvmmon_socket_set_nodelay(client, 1);

        /* Send handshake with agent info before publishing the socket */
        if (send_handshake(ctx, client) < 0) {
            jvmmon_socket_close(client);
            continue;
        }

        jvmmon_mutex_lock(&ctx->sock_lock);
        ctx->client_sock = client;
        ctx->client_refs = 0;
        ctx->client_dead = 0;
        jvmmon_atomic_add(&ctx->conn_gen, 1);
        jvmmon_atomic_store(&ctx->connected, 1);
        jvmmon_mutex_unlock(&ctx->sock_lock);
    }

    return NULL;
}

/* ── Send thread: ring buffer → TCP ────────────────── */

static void *send_thread_fn(void *arg) {
    transport_ctx_t *ctx = (transport_ctx_t *)arg;
    uint8_t pop_buf[RING_BUFFER_SLOT_SIZE];
    uint64_t last_send_time = 0;
    int32_t last_gen = 0;
    /* Attached so that module deactivation (auto-disable timers) can call JVMTI */
    int attached = thread_hook_attach(ctx, "JVMMonitor-Send");
    thread_detach_hook_t detach_hook = thread_hook_capture(ctx);

    while (jvmmon_atomic_load(&ctx->running)) {
        if (!jvmmon_atomic_load(&ctx->connected)) {
            /* No client connected — drain ring buffer to avoid filling up */
            while (ring_buffer_pop(ctx->ring, pop_buf) > 0) {
                /* discard when no client */
            }
            /* Auto-disable timers must also expire while no collector is connected */
            check_module_timers(ctx);
            jvmmon_sleep_ms(50);
            continue;
        }

        jvmmon_socket_t sock = acquire_client(ctx);
        if (sock == JVMMON_INVALID_SOCKET) {
            jvmmon_sleep_ms(10);
            continue;
        }

        int len = ring_buffer_pop(ctx->ring, pop_buf);
        if (len > 0) {
            int rc = 0;
            if (ctx->presend != NULL) {
                int32_t gen = jvmmon_atomic_load(&ctx->conn_gen);
                int new_conn = (gen != last_gen);
                last_gen = gen;
                rc = ctx->presend(sock, pop_buf, len, new_conn, ctx->presend_user_data);
            }
            if (rc < 0 || jvmmon_socket_send(sock, pop_buf, len) < 0) {
                disconnect_client(ctx);
            } else {
                last_send_time = jvmmon_time_millis();
            }
            release_client(ctx, sock);
            continue;
        }

        /* Send heartbeat if idle */
        uint64_t now = jvmmon_time_millis();
        if (now - last_send_time >= HEARTBEAT_INTERVAL_MS) {
            uint8_t hb_buf[JVMMON_HEADER_SIZE + 8];
            uint8_t *hb_payload = hb_buf + JVMMON_HEADER_SIZE;
            int hoff = 0;
            hoff += protocol_encode_u64(hb_payload + hoff, now);
            protocol_encode_header(hb_buf, JVMMON_MSG_HEARTBEAT, (uint32_t)hoff);

            if (jvmmon_socket_send(sock, hb_buf, JVMMON_HEADER_SIZE + hoff) < 0) {
                disconnect_client(ctx);
                release_client(ctx, sock);
                continue;
            }
            last_send_time = now;
        }
        release_client(ctx, sock);

        /* Check module auto-disable timers during idle periods */
        check_module_timers(ctx);
        jvmmon_sleep_ms(10);  /* 100 Hz polling when idle — balances latency vs CPU */
    }

    thread_hook_detach(detach_hook, attached);
    return NULL;
}

/* ── Recv thread: reads commands from client ────────── */

static void *recv_thread_fn(void *arg) {
    transport_ctx_t *ctx = (transport_ctx_t *)arg;
    uint8_t header_buf[JVMMON_HEADER_SIZE];
    uint8_t payload_buf[JVMMON_MAX_PAYLOAD];
    /* Commands (class listing, module activation, JMX) need JNI/JVMTI */
    int attached = thread_hook_attach(ctx, "JVMMonitor-Recv");
    thread_detach_hook_t detach_hook = thread_hook_capture(ctx);

    while (jvmmon_atomic_load(&ctx->running)) {
        if (!jvmmon_atomic_load(&ctx->connected)) {
            jvmmon_sleep_ms(100);
            continue;
        }

        jvmmon_socket_t sock = acquire_client(ctx);
        if (sock == JVMMON_INVALID_SOCKET) {
            jvmmon_sleep_ms(10);
            continue;
        }

        int ready = jvmmon_socket_wait_readable(sock, SOCKET_POLL_MS);
        if (ready == 0) {
            release_client(ctx, sock);
            continue;
        }

        if (ready < 0 || jvmmon_socket_recv(sock, header_buf, JVMMON_HEADER_SIZE) < 0) {
            disconnect_client(ctx);
            release_client(ctx, sock);
            continue;
        }

        uint32_t payload_len = 0;
        int msg_type = protocol_validate_header(header_buf, &payload_len);
        if (msg_type < 0) {
            disconnect_client(ctx);
            release_client(ctx, sock);
            continue;
        }

        if (payload_len > 0) {
            if (jvmmon_socket_recv(sock, payload_buf, (int)payload_len) < 0) {
                disconnect_client(ctx);
                release_client(ctx, sock);
                continue;
            }
        }
        release_client(ctx, sock);

        if (msg_type == JVMMON_MSG_COMMAND && ctx->on_command != NULL) {
            if (payload_len >= 1) {
                uint8_t cmd_type = protocol_decode_u8(payload_buf);
                ctx->on_command(cmd_type, payload_buf + 1,
                                payload_len - 1, ctx->command_user_data);
            }
        }
    }

    thread_hook_detach(detach_hook, attached);
    return NULL;
}

/* ── Public API ─────────────────────────────────────── */

int transport_init(transport_ctx_t *ctx, ring_buffer_t *ring, int port) {
    memset(ctx, 0, sizeof(transport_ctx_t));
    ctx->ring = ring;
    ctx->port = port;
    ctx->server_sock = JVMMON_INVALID_SOCKET;
    ctx->client_sock = JVMMON_INVALID_SOCKET;
    ctx->connected = 0;
    ctx->running = 0;
    ctx->stop_state = 0;
    ctx->on_command = NULL;
    ctx->command_user_data = NULL;
    ctx->agent_version = 1;
    ctx->pid = 0;
    jvmmon_mutex_init(&ctx->sock_lock);
    ctx->sock_lock_init = 1;
    return 0;
}

static void close_server_sock(transport_ctx_t *ctx) {
    if (ctx->server_sock != JVMMON_INVALID_SOCKET) {
        jvmmon_socket_close(ctx->server_sock);
        ctx->server_sock = JVMMON_INVALID_SOCKET;
    }
}

int transport_start(transport_ctx_t *ctx) {
    /* Create listening socket */
    ctx->server_sock = jvmmon_socket_listen(ctx->bind_addr[0] ? ctx->bind_addr : "0.0.0.0", ctx->port, 2);
    if (ctx->server_sock == JVMMON_INVALID_SOCKET) {
        return -1;
    }

    jvmmon_atomic_store(&ctx->running, 1);

    if (jvmmon_thread_create(&ctx->accept_thread, accept_thread_fn, ctx) != 0) {
        jvmmon_atomic_store(&ctx->running, 0);
        close_server_sock(ctx);
        return -1;
    }

    if (jvmmon_thread_create(&ctx->send_thread, send_thread_fn, ctx) != 0) {
        jvmmon_atomic_store(&ctx->running, 0);
        jvmmon_socket_shutdown(ctx->server_sock);
        jvmmon_thread_join(&ctx->accept_thread);
        close_server_sock(ctx);
        return -1;
    }

    if (jvmmon_thread_create(&ctx->recv_thread, recv_thread_fn, ctx) != 0) {
        jvmmon_atomic_store(&ctx->running, 0);
        jvmmon_socket_shutdown(ctx->server_sock);
        jvmmon_thread_join(&ctx->accept_thread);
        jvmmon_thread_join(&ctx->send_thread);
        close_server_sock(ctx);
        return -1;
    }

    return 0;
}

static int is_transport_thread(transport_ctx_t *ctx) {
    return jvmmon_thread_is_current(&ctx->accept_thread) ||
           jvmmon_thread_is_current(&ctx->send_thread) ||
           jvmmon_thread_is_current(&ctx->recv_thread);
}

void transport_stop(transport_ctx_t *ctx) {
    /* Idempotent: only the first caller stops; later callers wait for it
     * (unless they are a transport thread, which would deadlock). */
    if (jvmmon_atomic_cas(&ctx->stop_state, 0, 1) != 0) {
        if (!is_transport_thread(ctx)) {
            while (jvmmon_atomic_load(&ctx->stop_state) != 2) {
                jvmmon_sleep_ms(10);
            }
        }
        return;
    }

    jvmmon_atomic_store(&ctx->running, 0);
    disconnect_client(ctx);

    /* shutdown() wakes a blocked accept() on Linux; the accept loop also
     * polls with a timeout, so it exits on every platform. The descriptor is
     * closed only after the thread is joined, so it cannot be reused under it. */
    if (ctx->server_sock != JVMMON_INVALID_SOCKET) {
        jvmmon_socket_shutdown(ctx->server_sock);
    }

    /* Joins are no-ops for threads never started and skip the calling thread */
    jvmmon_thread_join(&ctx->accept_thread);
    jvmmon_thread_join(&ctx->send_thread);
    jvmmon_thread_join(&ctx->recv_thread);

    close_server_sock(ctx);

    /* All socket users are gone: close the client descriptor if still open */
    jvmmon_mutex_lock(&ctx->sock_lock);
    if (ctx->client_sock != JVMMON_INVALID_SOCKET) {
        close_client_locked(ctx);
    }
    ctx->client_refs = 0;
    jvmmon_mutex_unlock(&ctx->sock_lock);

    jvmmon_atomic_store(&ctx->stop_state, 2);
}

void transport_destroy(transport_ctx_t *ctx) {
    close_server_sock(ctx);
    if (ctx->client_sock != JVMMON_INVALID_SOCKET) {
        jvmmon_socket_close(ctx->client_sock);
        ctx->client_sock = JVMMON_INVALID_SOCKET;
    }
    if (ctx->sock_lock_init) {
        jvmmon_mutex_destroy(&ctx->sock_lock);
        ctx->sock_lock_init = 0;
    }
}

void transport_set_presend_hook(transport_ctx_t *ctx, transport_presend_fn fn,
                                void *user_data) {
    ctx->presend = fn;
    ctx->presend_user_data = user_data;
}

int transport_is_connected(transport_ctx_t *ctx) {
    return jvmmon_atomic_load(&ctx->connected);
}

int transport_get_port(transport_ctx_t *ctx) {
    return ctx->port;
}

void transport_set_command_callback(transport_ctx_t *ctx,
                                    transport_command_cb cb, void *user_data) {
    ctx->on_command = cb;
    ctx->command_user_data = user_data;
}

void transport_set_thread_hooks(transport_ctx_t *ctx,
                                transport_thread_attach_fn attach,
                                transport_thread_detach_fn detach, void *user_data) {
    ctx->thread_attach = attach;
    ctx->thread_detach = detach;
    ctx->thread_hook_user_data = user_data;
}
