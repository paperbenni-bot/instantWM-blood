/*
 * dbus_host.c - flat C host layer over libdbus-1 for instantWM.
 *
 * Why this file exists
 * --------------------
 * Blood never touches libdbus structs. This shim owns the connection and
 * message/iterator objects and exposes flat entry points prefixed `wmdbus_`.
 * Every pointer crosses as an opaque uint64_t handle.
 *
 * Ownership / lifetime
 * --------------------
 * - A connection handle is a `BusConn *`. wmdbus_close releases every object
 *   registered on it, drops queued messages and unrefs the connection.
 * - Message handles handed to Blood are owned by Blood and must end in
 *   wmdbus_message_unref (or be consumed by wmdbus_send / wmdbus_send_no_reply
 *   / wmdbus_call_block). The message passed to a method callback is borrowed:
 *   it is only valid during the callback and must not be unref'd.
 * - Iterator handles (read and append) are heap wrappers; wmdbus_iter_free
 *   releases a read iterator and wmdbus_append_close releases an append
 *   container iterator. wmdbus_live_messages / wmdbus_live_iters expose the
 *   counters so tests can prove nothing leaked.
 * - Method calls that a callback does not answer are ref'd into a bounded
 *   per-connection queue (64 messages) and drained by wmdbus_next_call; the
 *   caller must unref each popped message. Overflow gets an error reply.
 *
 * Conventions
 * -----------
 * - `[u8]` arguments arrive as (pointer, length); the shim copies them into
 *   NUL-terminated buffers before handing them to libdbus.
 * - Out parameters arrive as pointers to caller storage.
 * - Functions returning int answer 1/0 (ok/failed) unless documented, and
 *   string getters return the full source length even when truncated.
 * - The WM is single-threaded, like the X11 host; the counters are plain
 *   globals for that reason.
 */

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <dbus/dbus.h>

/* Host-side policy is shared with backend/dbus_policy.blood. Keep the action
 * codes and queue/drain bounds in sync with its pub constants. */
#define WMDBUS_QUEUE_CAP 64u
#define WMDBUS_DISPATCH_MAX 1024u
#define WMDBUS_GATE_IGNORE 0u
#define WMDBUS_GATE_PING 1u
#define WMDBUS_GATE_CALLBACK 2u
#define WMDBUS_QUEUE_ITEM_CALL 0u
#define WMDBUS_QUEUE_ITEM_SIGNAL 1u
#define WMDBUS_QUEUE_ACT_PUSH 1u
#define WMDBUS_QUEUE_ACT_DROP 2u
#define WMDBUS_QUEUE_ACT_ERROR 3u

extern uint32_t wmdbus_message_gate(uint32_t kind, uint32_t ping);
extern uint64_t wmdbus_queue_step(uint32_t len, uint32_t cap, uint32_t item_kind);
extern uint64_t wmdbus_queue_pop(uint32_t len);
extern uint64_t wmdbus_dispatch_step(uint32_t dispatched, uint32_t cap);
extern uint64_t wmdbus_copy_len(uint64_t source_len, uint64_t out_cap);
extern uint32_t wmdbus_basic_kind(uint32_t kind);
extern uint32_t wmdbus_basic_match(uint32_t actual, uint32_t requested);
extern uint32_t wmdbus_object_path_valid(const char *path, size_t path_len);
extern uint32_t wmdbus_address_valid(uint64_t address_len);
extern int32_t wmdbus_reply_result(uint32_t has_error, int32_t reply);
extern int32_t wmdbus_bool_result(uint32_t has_error);

/* ------------------------------------------------------------------------- */
/* Bookkeeping                                                                */
/* ------------------------------------------------------------------------- */

typedef struct Iter {
    DBusMessageIter it;
} Iter;

typedef struct BusConn {
    DBusConnection *conn;
    int is_private;
    DBusMessage **queue;
    size_t qlen;
    size_t qcap;
    struct ObjEntry *objects;
    struct BusConn *next;
} BusConn;

typedef struct ObjEntry {
    BusConn *bc;
    char *path;
    uint64_t ctx;
    int (*cb)(uint64_t, uint64_t);
    struct ObjEntry *next;
} ObjEntry;

static BusConn *g_conns = NULL;
static uint32_t g_live_messages = 0;
static uint32_t g_live_iters = 0;
static int g_threads_ready = 0;

/* Owned-message counter. Only messages handed to Blood are counted; libdbus
 * internal references are invisible here, which is exactly what a leak test
 * wants to see. */
static void own_message(void) { g_live_messages++; }
static void disown_message(void) {
    if (g_live_messages > 0u) { g_live_messages--; }
}

static char *dup_n(const char *data, size_t len) {
    char *out = malloc(len + 1u);
    if (!out) { return NULL; }
    if (len > 0u && data) { memcpy(out, data, len); }
    out[len] = '\0';
    return out;
}

static BusConn *bus_of(uint64_t handle) { return (BusConn *)handle; }

/* Bounded NUL-terminated copy policy (backend/dbus_policy.blood). Returns
 * the full source length so callers can detect truncation. */
static uint32_t copy_text(char *out, size_t out_len, const char *value, size_t n) {
    if (out != NULL && out_len > 0u) {
        size_t copy = (size_t)wmdbus_copy_len((uint64_t)n, (uint64_t)out_len);
        if (copy > 0u && value != NULL) { memcpy(out, value, copy); }
        out[copy] = '\0';
    }
    return (uint32_t)n;
}

static void ensure_threads(void) {
    if (!g_threads_ready) {
        dbus_threads_init_default();
        g_threads_ready = 1;
    }
}

static BusConn *bus_new(DBusConnection *conn, int is_private) {
    BusConn *bc = calloc(1u, sizeof *bc);
    if (!bc) {
        if (is_private) { dbus_connection_close(conn); }
        dbus_connection_unref(conn);
        return NULL;
    }
    bc->conn = conn;
    bc->is_private = is_private;
    bc->next = g_conns;
    g_conns = bc;
    return bc;
}

static void bus_remove(BusConn *bc) {
    BusConn **slot = &g_conns;
    while (*slot && *slot != bc) { slot = &(*slot)->next; }
    if (*slot) { *slot = bc->next; }
}

/* ------------------------------------------------------------------------- */
/* Message queue                                                              */
/* ------------------------------------------------------------------------- */

/* Store an admitted message. `next_len` comes from wmdbus_queue_step. */
static int queue_push(BusConn *bc, DBusMessage *msg, size_t next_len) {
    if (next_len != bc->qlen + 1u) { return 0; }
    if (next_len > bc->qcap) {
        size_t cap = bc->qcap ? bc->qcap * 2u : 8u;
        while (cap < next_len) { cap *= 2u; }
        DBusMessage **grown = realloc(bc->queue, cap * sizeof *grown);
        if (!grown) { return 0; }
        bc->queue = grown;
        bc->qcap = cap;
    }
    dbus_message_ref(msg);
    own_message();
    bc->queue[bc->qlen] = msg;
    bc->qlen = next_len;
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Object path dispatch                                                       */
/* ------------------------------------------------------------------------- */

static DBusHandlerResult obj_message(DBusConnection *conn, DBusMessage *msg, void *data) {
    ObjEntry *e = data;
    uint32_t kind = (uint32_t)dbus_message_get_type(msg);
    uint32_t ping = 0u;
    if (kind == DBUS_MESSAGE_TYPE_METHOD_CALL
        && dbus_message_is_method_call(msg, "org.freedesktop.DBus.Peer", "Ping")) {
        ping = 1u;
    }
    uint32_t gate = wmdbus_message_gate(kind, ping);
    if (gate == WMDBUS_GATE_IGNORE) {
        return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
    }
    if (gate == WMDBUS_GATE_PING) {
        DBusMessage *reply = dbus_message_new_method_return(msg);
        if (reply) {
            dbus_connection_send(conn, reply, NULL);
            dbus_message_unref(reply);
        }
        return DBUS_HANDLER_RESULT_HANDLED;
    }
    if (e->cb) {
        int handled = e->cb(e->ctx, (uint64_t)(uintptr_t)msg);
        if (handled) { return DBUS_HANDLER_RESULT_HANDLED; }
    }
    uint64_t step = wmdbus_queue_step(
        (uint32_t)e->bc->qlen, WMDBUS_QUEUE_CAP, WMDBUS_QUEUE_ITEM_CALL);
    uint32_t next_len = (uint32_t)step;
    uint32_t action = (uint32_t)(step >> 32u);
    if (action == WMDBUS_QUEUE_ACT_PUSH && queue_push(e->bc, msg, next_len)) {
        return DBUS_HANDLER_RESULT_HANDLED;
    }
    /* Overflow (or allocation failure): answer with an error instead of
     * dropping the call, so the caller does not hang waiting for a reply. */
    DBusMessage *reply = dbus_message_new_error(
        msg, DBUS_ERROR_LIMITS_EXCEEDED, "instantwm D-Bus call queue is full");
    if (reply) {
        dbus_connection_send(conn, reply, NULL);
        dbus_message_unref(reply);
    }
    return DBUS_HANDLER_RESULT_HANDLED;
}

static DBusObjectPathVTable g_vtable = {
    .unregister_function = NULL,
    .message_function = obj_message,
};

/* Global filter: signals are copied into the queue (and left untouched for
 * anything else listening). Method calls are routed by the object vtables. */
static DBusHandlerResult conn_filter(DBusConnection *conn, DBusMessage *msg, void *data) {
    (void)conn;
    BusConn *bc = data;
    if (dbus_message_get_type(msg) == DBUS_MESSAGE_TYPE_SIGNAL) {
        uint64_t step = wmdbus_queue_step(
            (uint32_t)bc->qlen, WMDBUS_QUEUE_CAP, WMDBUS_QUEUE_ITEM_SIGNAL);
        uint32_t next_len = (uint32_t)step;
        uint32_t action = (uint32_t)(step >> 32u);
        if (action == WMDBUS_QUEUE_ACT_PUSH) {
            (void)queue_push(bc, msg, next_len);
        }
    }
    return DBUS_HANDLER_RESULT_NOT_YET_HANDLED;
}

/* ------------------------------------------------------------------------- */
/* Connection lifecycle                                                       */
/* ------------------------------------------------------------------------- */

uint64_t wmdbus_open(void) {
    ensure_threads();
    DBusError err;
    dbus_error_init(&err);
    DBusConnection *conn = dbus_bus_get(DBUS_BUS_SESSION, &err);
    if (!conn) {
        dbus_error_free(&err);
        return 0u;
    }
    dbus_connection_set_exit_on_disconnect(conn, FALSE);
    BusConn *bc = bus_new(conn, 0);
    if (!bc) { return 0u; }
    dbus_connection_add_filter(conn, conn_filter, bc, NULL);
    return (uint64_t)(uintptr_t)bc;
}

uint64_t wmdbus_open_at(const char *address, size_t address_len) {
    if (!address || wmdbus_address_valid((uint64_t)address_len) == 0u) { return 0u; }
    ensure_threads();
    char *addr = dup_n(address, address_len);
    if (!addr) { return 0u; }
    DBusError err;
    dbus_error_init(&err);
    DBusConnection *conn = dbus_connection_open_private(addr, &err);
    free(addr);
    if (!conn) {
        dbus_error_free(&err);
        return 0u;
    }
    dbus_connection_set_exit_on_disconnect(conn, FALSE);
    if (!dbus_bus_register(conn, &err)) {
        dbus_error_free(&err);
        dbus_connection_close(conn);
        dbus_connection_unref(conn);
        return 0u;
    }
    BusConn *bc = bus_new(conn, 1);
    if (!bc) { return 0u; }
    dbus_connection_add_filter(conn, conn_filter, bc, NULL);
    return (uint64_t)(uintptr_t)bc;
}

void wmdbus_close(uint64_t handle) {
    BusConn *bc = bus_of(handle);
    if (!bc) { return; }
    ObjEntry *e = bc->objects;
    while (e) {
        ObjEntry *next = e->next;
        (void)dbus_connection_unregister_object_path(bc->conn, e->path);
        free(e->path);
        free(e);
        e = next;
    }
    bc->objects = NULL;
    for (size_t i = 0u; i < bc->qlen; i++) {
        dbus_message_unref(bc->queue[i]);
        disown_message();
    }
    free(bc->queue);
    dbus_connection_remove_filter(bc->conn, conn_filter, bc);
    (void)dbus_connection_flush(bc->conn);
    if (bc->is_private) {
        dbus_connection_close(bc->conn);
    }
    dbus_connection_unref(bc->conn);
    bus_remove(bc);
    free(bc);
}

int32_t wmdbus_fd(uint64_t handle) {
    BusConn *bc = bus_of(handle);
    if (!bc) { return -1; }
    int fd = -1;
    if (!dbus_connection_get_unix_fd(bc->conn, &fd)) { return -1; }
    return (int32_t)fd;
}

int32_t wmdbus_flush(uint64_t handle) {
    BusConn *bc = bus_of(handle);
    if (!bc) { return 0; }
    (void)dbus_connection_flush(bc->conn);
    return 1;
}

/* Bounded per-tick pump: read/write with a timeout, then dispatch everything
 * already buffered. Returns the number of dispatched messages. */
int32_t wmdbus_dispatch(uint64_t handle, int32_t timeout_ms) {
    BusConn *bc = bus_of(handle);
    if (!bc) { return 0; }
    if (!dbus_connection_read_write(bc->conn, timeout_ms)) { return 0; }
    uint32_t n = 0u;
    while (dbus_connection_dispatch(bc->conn) == DBUS_DISPATCH_DATA_REMAINS) {
        uint64_t step = wmdbus_dispatch_step(n, WMDBUS_DISPATCH_MAX);
        n = (uint32_t)step;
        if ((uint32_t)(step >> 32u) == 0u) { break; }
    }
    return (int32_t)n;
}

/* ------------------------------------------------------------------------- */
/* Bus names and match rules                                                  */
/* ------------------------------------------------------------------------- */

int32_t wmdbus_request_name(uint64_t handle, const char *name, size_t name_len, uint32_t flags) {
    BusConn *bc = bus_of(handle);
    char *n = dup_n(name, name_len);
    if (!bc || !n) { free(n); return -1; }
    DBusError err;
    dbus_error_init(&err);
    int reply = dbus_bus_request_name(bc->conn, n, flags, &err);
    free(n);
    int has_error = dbus_error_is_set(&err) ? 1 : 0;
    if (has_error) { dbus_error_free(&err); }
    return wmdbus_reply_result((uint32_t)has_error, (int32_t)reply);
}

int32_t wmdbus_release_name(uint64_t handle, const char *name, size_t name_len) {
    BusConn *bc = bus_of(handle);
    char *n = dup_n(name, name_len);
    if (!bc || !n) { free(n); return -1; }
    DBusError err;
    dbus_error_init(&err);
    int reply = dbus_bus_release_name(bc->conn, n, &err);
    free(n);
    int has_error = dbus_error_is_set(&err) ? 1 : 0;
    if (has_error) { dbus_error_free(&err); }
    return wmdbus_reply_result((uint32_t)has_error, (int32_t)reply);
}

uint32_t wmdbus_unique_name(uint64_t handle, char *out, size_t out_len) {
    BusConn *bc = bus_of(handle);
    if (!bc) { return 0u; }
    const char *name = dbus_bus_get_unique_name(bc->conn);
    if (!name) { return 0u; }
    size_t n = strlen(name);
    return copy_text(out, out_len, name, n);
}

int32_t wmdbus_add_match(uint64_t handle, const char *rule, size_t rule_len) {
    BusConn *bc = bus_of(handle);
    char *r = dup_n(rule, rule_len);
    if (!bc || !r) { free(r); return 0; }
    DBusError err;
    dbus_error_init(&err);
    dbus_bus_add_match(bc->conn, r, &err);
    free(r);
    int has_error = dbus_error_is_set(&err) ? 1 : 0;
    if (has_error) { dbus_error_free(&err); }
    return wmdbus_bool_result((uint32_t)has_error);
}

int32_t wmdbus_remove_match(uint64_t handle, const char *rule, size_t rule_len) {
    BusConn *bc = bus_of(handle);
    char *r = dup_n(rule, rule_len);
    if (!bc || !r) { free(r); return 0; }
    DBusError err;
    dbus_error_init(&err);
    dbus_bus_remove_match(bc->conn, r, &err);
    free(r);
    int has_error = dbus_error_is_set(&err) ? 1 : 0;
    if (has_error) { dbus_error_free(&err); }
    return wmdbus_bool_result((uint32_t)has_error);
}

/* ------------------------------------------------------------------------- */
/* Object registration                                                        */
/* ------------------------------------------------------------------------- */

int32_t wmdbus_register_object(
    uint64_t handle, const char *path, size_t path_len, uint64_t ctx,
    int (*cb)(uint64_t, uint64_t)) {
    BusConn *bc = bus_of(handle);
    if (!bc || !path || wmdbus_object_path_valid(path, path_len) == 0u) { return 0; }
    char *p = dup_n(path, path_len);
    if (!p) { return 0; }
    ObjEntry *e = calloc(1u, sizeof *e);
    if (!e) { free(p); return 0; }
    e->bc = bc;
    e->path = p;
    e->ctx = ctx;
    e->cb = cb;
    if (!dbus_connection_register_object_path(bc->conn, p, &g_vtable, e)) {
        free(p);
        free(e);
        return 0;
    }
    e->next = bc->objects;
    bc->objects = e;
    return 1;
}

int32_t wmdbus_unregister_object(uint64_t handle, const char *path, size_t path_len) {
    BusConn *bc = bus_of(handle);
    if (!bc || !path || wmdbus_object_path_valid(path, path_len) == 0u) { return 0; }
    char *p = dup_n(path, path_len);
    if (!p) { return 0; }
    ObjEntry **slot = &bc->objects;
    while (*slot && strcmp((*slot)->path, p) != 0) { slot = &(*slot)->next; }
    ObjEntry *e = *slot;
    if (!e) { free(p); return 0; }
    *slot = e->next;
    int ok = dbus_connection_unregister_object_path(bc->conn, e->path);
    free(e->path);
    free(e);
    free(p);
    return ok ? 1 : 0;
}

/* Pop one queued call/signal. Ownership moves to Blood (unref it later). */
uint64_t wmdbus_next_call(uint64_t handle) {
    BusConn *bc = bus_of(handle);
    if (!bc) { return 0u; }
    uint64_t step = wmdbus_queue_pop((uint32_t)bc->qlen);
    uint32_t next_len = (uint32_t)step;
    if ((uint32_t)(step >> 32u) == 0u) { return 0u; }
    DBusMessage *msg = bc->queue[0];
    for (size_t i = 1u; i < bc->qlen; i++) { bc->queue[i - 1u] = bc->queue[i]; }
    bc->qlen = next_len;
    return (uint64_t)(uintptr_t)msg;
}

uint32_t wmdbus_queue_len(uint64_t handle) {
    BusConn *bc = bus_of(handle);
    return bc ? (uint32_t)bc->qlen : 0u;
}

/* ------------------------------------------------------------------------- */
/* Messages                                                                   */
/* ------------------------------------------------------------------------- */

uint64_t wmdbus_new_method_call(
    const char *dest, size_t dest_len, const char *path, size_t path_len,
    const char *iface, size_t iface_len, const char *method, size_t method_len) {
    char *d = dup_n(dest, dest_len);
    char *p = dup_n(path, path_len);
    char *i = dup_n(iface, iface_len);
    char *m = dup_n(method, method_len);
    DBusMessage *msg = NULL;
    if (d && p && i && m) {
        msg = dbus_message_new_method_call(d, p, i, m);
    }
    free(d); free(p); free(i); free(m);
    if (!msg) { return 0u; }
    own_message();
    return (uint64_t)(uintptr_t)msg;
}

uint64_t wmdbus_new_signal(
    const char *path, size_t path_len, const char *iface, size_t iface_len,
    const char *name, size_t name_len) {
    char *p = dup_n(path, path_len);
    char *i = dup_n(iface, iface_len);
    char *n = dup_n(name, name_len);
    DBusMessage *msg = NULL;
    if (p && i && n) { msg = dbus_message_new_signal(p, i, n); }
    free(p); free(i); free(n);
    if (!msg) { return 0u; }
    own_message();
    return (uint64_t)(uintptr_t)msg;
}

uint64_t wmdbus_new_method_return(uint64_t call) {
    DBusMessage *msg = dbus_message_new_method_return((DBusMessage *)(uintptr_t)call);
    if (!msg) { return 0u; }
    own_message();
    return (uint64_t)(uintptr_t)msg;
}

uint64_t wmdbus_new_error(uint64_t call, const char *name, size_t name_len, const char *text, size_t text_len) {
    char *n = dup_n(name, name_len);
    char *t = dup_n(text, text_len);
    DBusMessage *msg = NULL;
    if (n && t) { msg = dbus_message_new_error((DBusMessage *)(uintptr_t)call, n, t); }
    free(n); free(t);
    if (!msg) { return 0u; }
    own_message();
    return (uint64_t)(uintptr_t)msg;
}

void wmdbus_message_unref(uint64_t msg) {
    if (!msg) { return; }
    dbus_message_unref((DBusMessage *)(uintptr_t)msg);
    disown_message();
}

uint32_t wmdbus_message_type(uint64_t msg) {
    if (!msg) { return 0u; }
    return (uint32_t)dbus_message_get_type((DBusMessage *)(uintptr_t)msg);
}

uint32_t wmdbus_message_serial(uint64_t msg) {
    if (!msg) { return 0u; }
    return (uint32_t)dbus_message_get_serial((DBusMessage *)(uintptr_t)msg);
}

/* field: 0 sender, 1 path, 2 interface, 3 member, 4 destination, 5 error name */
uint32_t wmdbus_message_field(uint64_t msg, uint32_t field, char *out, size_t out_len) {
    if (!msg) { return 0u; }
    DBusMessage *m = (DBusMessage *)(uintptr_t)msg;
    const char *value = NULL;
    switch (field) {
        case 0: value = dbus_message_get_sender(m); break;
        case 1: value = dbus_message_get_path(m); break;
        case 2: value = dbus_message_get_interface(m); break;
        case 3: value = dbus_message_get_member(m); break;
        case 4: value = dbus_message_get_destination(m); break;
        case 5: value = dbus_message_get_error_name(m); break;
        default: break;
    }
    if (!value) {
        if (out && out_len) { out[0] = '\0'; }
        return 0u;
    }
    return copy_text(out, out_len, value, strlen(value));
}

uint32_t wmdbus_message_error_text(uint64_t msg, char *out, size_t out_len) {
    if (!msg) { return 0u; }
    DBusMessage *m = (DBusMessage *)(uintptr_t)msg;
    DBusMessageIter it;
    if (!dbus_message_iter_init(m, &it)) { return 0u; }
    int type = dbus_message_iter_get_arg_type(&it);
    if (wmdbus_basic_match((uint32_t)type, DBUS_TYPE_STRING) == 0u) { return 0u; }
    const char *text = NULL;
    dbus_message_iter_get_basic(&it, &text);
    if (!text) { return 0u; }
    return copy_text(out, out_len, text, strlen(text));
}

/* Send with a pending reply handle. Consumes `msg`. Returns a DBusPendingCall
 * handle (unref with wmdbus_pending_unref) or 0 when the send failed. */
uint64_t wmdbus_send(uint64_t handle, uint64_t msg) {
    BusConn *bc = bus_of(handle);
    if (!bc || !msg) { return 0u; }
    DBusMessage *m = (DBusMessage *)(uintptr_t)msg;
    DBusPendingCall *pending = NULL;
    if (!dbus_connection_send_with_reply(bc->conn, m, &pending, -1)) {
        pending = NULL;
    }
    (void)dbus_connection_flush(bc->conn);
    dbus_message_unref(m);
    disown_message();
    return (uint64_t)(uintptr_t)pending;
}

int32_t wmdbus_send_no_reply(uint64_t handle, uint64_t msg) {
    BusConn *bc = bus_of(handle);
    if (!bc || !msg) { return 0; }
    DBusMessage *m = (DBusMessage *)(uintptr_t)msg;
    dbus_bool_t ok = dbus_connection_send(bc->conn, m, NULL);
    (void)dbus_connection_flush(bc->conn);
    dbus_message_unref(m);
    disown_message();
    return ok ? 1 : 0;
}

/* Blocking call with timeout. Consumes `msg`; returns an owned reply or 0. */
uint64_t wmdbus_call_block(uint64_t handle, uint64_t msg, int32_t timeout_ms) {
    BusConn *bc = bus_of(handle);
    if (!bc || !msg) { return 0u; }
    DBusMessage *m = (DBusMessage *)(uintptr_t)msg;
    DBusError err;
    dbus_error_init(&err);
    DBusMessage *reply = dbus_connection_send_with_reply_and_block(bc->conn, m, timeout_ms, &err);
    dbus_message_unref(m);
    disown_message();
    if (!reply) {
        dbus_error_free(&err);
        return 0u;
    }
    own_message();
    return (uint64_t)(uintptr_t)reply;
}

/* Non-blocking: complete reply of a pending call, or 0. */
uint64_t wmdbus_pending_pop(uint64_t pending) {
    if (!pending) { return 0u; }
    DBusPendingCall *pc = (DBusPendingCall *)(uintptr_t)pending;
    if (!dbus_pending_call_get_completed(pc)) { return 0u; }
    DBusMessage *reply = dbus_pending_call_steal_reply(pc);
    if (!reply) { return 0u; }
    own_message();
    return (uint64_t)(uintptr_t)reply;
}

void wmdbus_pending_unref(uint64_t pending) {
    if (!pending) { return; }
    dbus_pending_call_unref((DBusPendingCall *)(uintptr_t)pending);
}

/* ------------------------------------------------------------------------- */
/* Iterators: reading                                                         */
/* ------------------------------------------------------------------------- */

uint64_t wmdbus_iter_new(uint64_t msg) {
    if (!msg) { return 0u; }
    Iter *w = malloc(sizeof *w);
    if (!w) { return 0u; }
    if (!dbus_message_iter_init((DBusMessage *)(uintptr_t)msg, &w->it)) {
        free(w);
        return 0u;
    }
    g_live_iters++;
    return (uint64_t)(uintptr_t)w;
}

int32_t wmdbus_iter_type(uint64_t it) {
    Iter *w = (Iter *)(uintptr_t)it;
    if (!w) { return 0; }
    return (int32_t)dbus_message_iter_get_arg_type(&w->it);
}

int32_t wmdbus_iter_next(uint64_t it) {
    Iter *w = (Iter *)(uintptr_t)it;
    if (!w) { return 0; }
    return dbus_message_iter_next(&w->it) ? 1 : 0;
}

uint64_t wmdbus_iter_recurse(uint64_t it) {
    Iter *w = (Iter *)(uintptr_t)it;
    if (!w) { return 0u; }
    if (!dbus_type_is_container(dbus_message_iter_get_arg_type(&w->it))) { return 0u; }
    Iter *child = malloc(sizeof *child);
    if (!child) { return 0u; }
    dbus_message_iter_recurse(&w->it, &child->it);
    g_live_iters++;
    return (uint64_t)(uintptr_t)child;
}

uint32_t wmdbus_iter_array_len(uint64_t it) {
    Iter *w = (Iter *)(uintptr_t)it;
    if (!w) { return 0u; }
    if (dbus_message_iter_get_arg_type(&w->it) != DBUS_TYPE_ARRAY) { return 0u; }
    return (uint32_t)dbus_message_iter_get_array_len(&w->it);
}

/* Read the current basic value. For string-like types (s/o/g) the text goes
 * to `out` and the full length is returned; for numeric types `num_out`
 * receives the value and 1 is returned on success. 0 means type mismatch. */
uint32_t wmdbus_iter_get_basic(
    uint64_t it, uint32_t kind, char *out, size_t out_len, int64_t *num_out) {
    Iter *w = (Iter *)(uintptr_t)it;
    if (!w) { return 0u; }
    uint32_t type = (uint32_t)dbus_message_iter_get_arg_type(&w->it);
    if (wmdbus_basic_match(type, kind) == 0u) { return 0u; }
    switch (type) {
        case DBUS_TYPE_STRING:
        case DBUS_TYPE_OBJECT_PATH:
        case DBUS_TYPE_SIGNATURE: {
            const char *s = NULL;
            dbus_message_iter_get_basic(&w->it, &s);
            if (!s) { return 0u; }
            return copy_text(out, out_len, s, strlen(s));
        }
        case DBUS_TYPE_BYTE: {
            unsigned char v = 0;
            dbus_message_iter_get_basic(&w->it, &v);
            if (num_out) { *num_out = (int64_t)v; }
            return 1u;
        }
        case DBUS_TYPE_BOOLEAN: {
            dbus_bool_t v = FALSE;
            dbus_message_iter_get_basic(&w->it, &v);
            if (num_out) { *num_out = v ? 1 : 0; }
            return 1u;
        }
        case DBUS_TYPE_INT32: {
            dbus_int32_t v = 0;
            dbus_message_iter_get_basic(&w->it, &v);
            if (num_out) { *num_out = (int64_t)v; }
            return 1u;
        }
        case DBUS_TYPE_UINT32: {
            dbus_uint32_t v = 0;
            dbus_message_iter_get_basic(&w->it, &v);
            if (num_out) { *num_out = (int64_t)v; }
            return 1u;
        }
        case DBUS_TYPE_INT64: {
            dbus_int64_t v = 0;
            dbus_message_iter_get_basic(&w->it, &v);
            if (num_out) { *num_out = (int64_t)v; }
            return 1u;
        }
        case DBUS_TYPE_UINT64: {
            dbus_uint64_t v = 0;
            dbus_message_iter_get_basic(&w->it, &v);
            if (num_out) { *num_out = (int64_t)v; }
            return 1u;
        }
        default: return 0u;
    }
}

/* Byte array at the current position: writes at most out_len bytes, returns
 * the full array length (so a caller can size a second read). */
uint32_t wmdbus_iter_get_bytes(uint64_t it, uint8_t *out, size_t out_len) {
    Iter *w = (Iter *)(uintptr_t)it;
    if (!w) { return 0u; }
    if (dbus_message_iter_get_arg_type(&w->it) != DBUS_TYPE_ARRAY) { return 0u; }
    DBusMessageIter sub;
    dbus_message_iter_recurse(&w->it, &sub);
    uint32_t n = 0;
    while (dbus_message_iter_get_arg_type(&sub) == DBUS_TYPE_BYTE) {
        unsigned char b = 0;
        dbus_message_iter_get_basic(&sub, &b);
        if (out && n < out_len) { out[n] = b; }
        n++;
        dbus_message_iter_next(&sub);
    }
    return n;
}

void wmdbus_iter_free(uint64_t it) {
    Iter *w = (Iter *)(uintptr_t)it;
    if (!w) { return; }
    free(w);
    if (g_live_iters > 0u) { g_live_iters--; }
}

/* ------------------------------------------------------------------------- */
/* Iterators: appending                                                       */
/* ------------------------------------------------------------------------- */

uint64_t wmdbus_append_new(uint64_t msg) {
    if (!msg) { return 0u; }
    Iter *w = malloc(sizeof *w);
    if (!w) { return 0u; }
    dbus_message_iter_init_append((DBusMessage *)(uintptr_t)msg, &w->it);
    g_live_iters++;
    return (uint64_t)(uintptr_t)w;
}

int32_t wmdbus_append_basic(
    uint64_t it, uint32_t kind, const char *data, size_t data_len, int64_t num) {
    Iter *w = (Iter *)(uintptr_t)it;
    if (!w) { return 0; }
    if (wmdbus_basic_kind(kind) == 0u) { return 0; }
    switch (kind) {
        case DBUS_TYPE_STRING:
        case DBUS_TYPE_OBJECT_PATH:
        case DBUS_TYPE_SIGNATURE: {
            char *s = dup_n(data, data_len);
            if (!s) { return 0; }
            dbus_bool_t ok = dbus_message_iter_append_basic(&w->it, (int)kind, &s);
            free(s);
            return ok ? 1 : 0;
        }
        case DBUS_TYPE_BYTE: {
            unsigned char v = (unsigned char)num;
            return dbus_message_iter_append_basic(&w->it, DBUS_TYPE_BYTE, &v) ? 1 : 0;
        }
        case DBUS_TYPE_BOOLEAN: {
            dbus_bool_t v = num != 0 ? TRUE : FALSE;
            return dbus_message_iter_append_basic(&w->it, DBUS_TYPE_BOOLEAN, &v) ? 1 : 0;
        }
        case DBUS_TYPE_INT32: {
            dbus_int32_t v = (dbus_int32_t)num;
            return dbus_message_iter_append_basic(&w->it, DBUS_TYPE_INT32, &v) ? 1 : 0;
        }
        case DBUS_TYPE_UINT32: {
            dbus_uint32_t v = (dbus_uint32_t)num;
            return dbus_message_iter_append_basic(&w->it, DBUS_TYPE_UINT32, &v) ? 1 : 0;
        }
        case DBUS_TYPE_INT64: {
            dbus_int64_t v = (dbus_int64_t)num;
            return dbus_message_iter_append_basic(&w->it, DBUS_TYPE_INT64, &v) ? 1 : 0;
        }
        case DBUS_TYPE_UINT64: {
            dbus_uint64_t v = (dbus_uint64_t)num;
            return dbus_message_iter_append_basic(&w->it, DBUS_TYPE_UINT64, &v) ? 1 : 0;
        }
        default: return 0;
    }
}

int32_t wmdbus_append_bytes(uint64_t it, const uint8_t *data, size_t len) {
    Iter *w = (Iter *)(uintptr_t)it;
    if (!w) { return 0; }
    DBusMessageIter sub;
    if (!dbus_message_iter_open_container(&w->it, DBUS_TYPE_ARRAY, "y", &sub)) { return 0; }
    for (size_t i = 0u; i < len; i++) {
        unsigned char b = data[i];
        if (!dbus_message_iter_append_basic(&sub, DBUS_TYPE_BYTE, &b)) { return 0; }
    }
    return dbus_message_iter_close_container(&w->it, &sub) ? 1 : 0;
}

/* Open an array/struct/variant/dict-entry. `sig` is the contained signature
 * (element type for arrays, the payload type for variants, key+value for dict
 * entries, empty for structs). */
uint64_t wmdbus_append_container(
    uint64_t it, uint32_t kind, const char *sig, size_t sig_len) {
    Iter *parent = (Iter *)(uintptr_t)it;
    if (!parent) { return 0u; }
    char *sigz = NULL;
    if (sig_len > 0u) {
        sigz = dup_n(sig, sig_len);
        if (!sigz) { return 0u; }
    }
    Iter *child = malloc(sizeof *child);
    if (!child) { free(sigz); return 0u; }
    if (!dbus_message_iter_open_container(&parent->it, (int)kind, sigz, &child->it)) {
        free(sigz);
        free(child);
        return 0u;
    }
    free(sigz);
    g_live_iters++;
    return (uint64_t)(uintptr_t)child;
}

int32_t wmdbus_append_close(uint64_t parent_it, uint64_t child_it) {
    Iter *parent = (Iter *)(uintptr_t)parent_it;
    Iter *child = (Iter *)(uintptr_t)child_it;
    if (!parent || !child) { return 0; }
    int ok = dbus_message_iter_close_container(&parent->it, &child->it) ? 1 : 0;
    free(child);
    if (g_live_iters > 0u) { g_live_iters--; }
    return ok;
}

/* ------------------------------------------------------------------------- */
/* Leak counters (for tests)                                                  */
/* ------------------------------------------------------------------------- */

uint32_t wmdbus_live_messages(void) { return g_live_messages; }
uint32_t wmdbus_live_iters(void) { return g_live_iters; }
