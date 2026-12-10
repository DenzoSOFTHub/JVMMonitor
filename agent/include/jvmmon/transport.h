/*
 * JVMMonitor - TCP Transport Layer
 * Agent is the SERVER: listens on a port, accepts client connections.
 * Background threads for accept, send (ring buffer → TCP) and recv (TCP → command callback).
 */
#ifndef JVMMON_TRANSPORT_H
#define JVMMON_TRANSPORT_H

#include "platform.h"
#include "ring_buffer.h"

typedef void (*transport_command_cb)(uint8_t cmd_type, const uint8_t *payload,
                                     uint32_t payload_len, void *user_data);

/* Optional hooks run at the start/end of the send and recv threads
 * (used by the agent to attach those threads to the JVM).
 * attach returns 0 on success; detach is only called after a successful attach. */
typedef int  (*transport_thread_attach_fn)(const char *thread_name, void *user_data);
typedef void (*transport_thread_detach_fn)(void *user_data);

/* Optional hook run by the send thread for every message popped from the ring
 * buffer, just before it is written to the socket. 'msg' is the whole message
 * (header + payload) and may be modified in place (same length). The hook may
 * write extra messages to 'sock' first (e.g. METHOD_INFO before a CPU sample).
 * 'new_conn' is 1 for the first message sent to a newly connected collector.
 * Returns 0 to send 'msg', or -1 on a socket error (client is disconnected). */
typedef int (*transport_presend_fn)(jvmmon_socket_t sock, uint8_t *msg, int len,
                                    int new_conn, void *user_data);

typedef struct {
    ring_buffer_t      *ring;
    int                 port;
    char                bind_addr[64];   /* listen address; empty = all interfaces */
    jvmmon_socket_t     server_sock;   /* listening socket */
    jvmmon_socket_t     client_sock;   /* currently connected client */
    jvmmon_thread_t     accept_thread;
    jvmmon_thread_t     send_thread;
    jvmmon_thread_t     recv_thread;
    volatile int32_t    connected;
    volatile int32_t    running;
    volatile int32_t    stop_state;    /* 0 = not stopped, 1 = stopping, 2 = stopped */
    /* Client socket ownership (guarded by sock_lock): threads using client_sock
     * hold a reference; a disconnected socket is only shut down, and the
     * descriptor is closed when the last reference is released. */
    jvmmon_mutex_t      sock_lock;
    int                 sock_lock_init;
    int                 client_refs;
    int                 client_dead;
    transport_command_cb on_command;
    void               *command_user_data;
    transport_thread_attach_fn thread_attach;
    transport_thread_detach_fn thread_detach;
    void               *thread_hook_user_data;
    transport_presend_fn presend;
    void               *presend_user_data;
    volatile int32_t    conn_gen;      /* incremented for every accepted collector */
    /* Agent info (sent in handshake to connecting client) */
    uint32_t            agent_version;
    uint32_t            pid;
    char                hostname[256];
    char                jvm_info[512];
} transport_ctx_t;

int  transport_init(transport_ctx_t *ctx, ring_buffer_t *ring, int port);
int  transport_start(transport_ctx_t *ctx);
void transport_stop(transport_ctx_t *ctx);
void transport_destroy(transport_ctx_t *ctx);
int  transport_is_connected(transport_ctx_t *ctx);
int  transport_get_port(transport_ctx_t *ctx);
void transport_set_command_callback(transport_ctx_t *ctx,
                                    transport_command_cb cb, void *user_data);
void transport_set_thread_hooks(transport_ctx_t *ctx,
                                transport_thread_attach_fn attach,
                                transport_thread_detach_fn detach, void *user_data);

void transport_set_presend_hook(transport_ctx_t *ctx, transport_presend_fn fn,
                                void *user_data);

#endif /* JVMMON_TRANSPORT_H */
