/*
 * dbus_host_tests.c - native regression hook for the D-Bus host policy in
 * backend/common/dbus_policy.blood. Kept out of the production dbus_host.c source.
 */

#define _GNU_SOURCE
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <dbus/dbus.h>

/* Flat wmdbus_* ABI owned by dbus_host.c. */
extern uint64_t wmdbus_new_method_call(
    const char *dest, size_t dest_len, const char *path, size_t path_len,
    const char *iface, size_t iface_len, const char *method, size_t method_len);
extern uint64_t wmdbus_new_signal(
    const char *path, size_t path_len, const char *iface, size_t iface_len,
    const char *name, size_t name_len);
extern void wmdbus_message_unref(uint64_t msg);
extern uint32_t wmdbus_message_type(uint64_t msg);
extern uint32_t wmdbus_message_field(uint64_t msg, uint32_t field, char *out, size_t out_len);
extern uint32_t wmdbus_message_error_text(uint64_t msg, char *out, size_t out_len);
extern uint64_t wmdbus_send(uint64_t handle, uint64_t msg);
extern int32_t wmdbus_send_no_reply(uint64_t handle, uint64_t msg);
extern uint64_t wmdbus_pending_pop(uint64_t pending);
extern void wmdbus_pending_unref(uint64_t pending);
extern int32_t wmdbus_dispatch(uint64_t handle, int32_t timeout_ms);
extern int32_t wmdbus_request_name(uint64_t handle, const char *name, size_t name_len, uint32_t flags);
extern int32_t wmdbus_release_name(uint64_t handle, const char *name, size_t name_len);
extern uint32_t wmdbus_unique_name(uint64_t handle, char *out, size_t out_len);
extern int32_t wmdbus_add_match(uint64_t handle, const char *rule, size_t rule_len);
extern int32_t wmdbus_remove_match(uint64_t handle, const char *rule, size_t rule_len);
extern int32_t wmdbus_register_object(
    uint64_t handle, const char *path, size_t path_len, uint64_t ctx,
    int (*cb)(uint64_t, uint64_t));
extern int32_t wmdbus_unregister_object(uint64_t handle, const char *path, size_t path_len);
extern uint64_t wmdbus_next_call(uint64_t handle);
extern uint32_t wmdbus_queue_len(uint64_t handle);
extern uint64_t wmdbus_iter_new(uint64_t msg);
extern int32_t wmdbus_iter_type(uint64_t it);
extern int32_t wmdbus_iter_next(uint64_t it);
extern uint32_t wmdbus_iter_get_basic(
    uint64_t it, uint32_t kind, char *out, size_t out_len, int64_t *num_out);
extern void wmdbus_iter_free(uint64_t it);
extern uint64_t wmdbus_append_new(uint64_t msg);
extern int32_t wmdbus_append_basic(
    uint64_t it, uint32_t kind, const char *data, size_t data_len, int64_t num);

#define POLICY_CHECK(cond) do { \
    if (!(cond)) { \
        fprintf(stderr, "wmdbus_test_policy: failed line %d: %s\n", __LINE__, #cond); \
        return 0; \
    } \
} while (0)

static int hold_callback(uint64_t ctx, uint64_t msg) {
    (void)ctx;
    (void)msg;
    return 0;
}

static void drain_queue(uint64_t conn) {
    for (;;) {
        uint64_t msg = wmdbus_next_call(conn);
        if (msg == 0ULL) { break; }
        wmdbus_message_unref(msg);
    }
}

static void pump_once(uint64_t server, uint64_t client) {
    (void)wmdbus_dispatch(server, 1);
    (void)wmdbus_dispatch(client, 0);
    (void)wmdbus_dispatch(client, 1);
    (void)wmdbus_dispatch(server, 0);
}

static int pump_until_queue(uint64_t server, uint64_t client, uint32_t target) {
    for (int i = 0; i < 1000; i++) {
        pump_once(server, client);
        if (wmdbus_queue_len(server) >= target) { return 1; }
    }
    return wmdbus_queue_len(server) >= target;
}

static uint64_t wait_reply(uint64_t server, uint64_t client, uint64_t pending) {
    for (int i = 0; i < 1000; i++) {
        pump_once(server, client);
        uint64_t reply = wmdbus_pending_pop(pending);
        if (reply != 0ULL) { return reply; }
    }
    return 0ULL;
}

int32_t wmdbus_test_policy(uint64_t server, uint64_t client) {
    POLICY_CHECK(server != 0ULL && client != 0ULL);
    POLICY_CHECK(wmdbus_queue_len(0ULL) == 0u);
    POLICY_CHECK(wmdbus_next_call(0ULL) == 0ULL);

    /* Object-path validation: bad paths are rejected before registration. */
    POLICY_CHECK(wmdbus_register_object(server, "", 0u, server, hold_callback) == 0);
    POLICY_CHECK(wmdbus_register_object(server, "relative", 8u, server, hold_callback) == 0);
    POLICY_CHECK(wmdbus_register_object(server, "/trailing/", 10u, server, hold_callback) == 0);
    POLICY_CHECK(wmdbus_register_object(server, "/a//b", 5u, server, hold_callback) == 0);
    POLICY_CHECK(wmdbus_register_object(server, "/a-b", 4u, server, hold_callback) == 0);
    POLICY_CHECK(wmdbus_unregister_object(server, "", 0u) == 0);
    POLICY_CHECK(wmdbus_unregister_object(server, "/a-b", 4u) == 0);
    const char *object_path = "/wmdbus/queue";
    POLICY_CHECK(wmdbus_register_object(
        server, object_path, strlen(object_path), server, hold_callback) == 1);

    /* Unique-name and field text copies report the full length while
     * truncating into small caller buffers. */
    char unique[256];
    memset(unique, 0, sizeof unique);
    uint32_t full_unique = wmdbus_unique_name(server, unique, sizeof unique);
    POLICY_CHECK(full_unique > 0u && full_unique < sizeof unique);
    char small[4];
    memset(small, 0x7f, sizeof small);
    POLICY_CHECK(wmdbus_unique_name(server, small, sizeof small) == full_unique);
    uint32_t keep = full_unique < 3u ? full_unique : 3u;
    POLICY_CHECK(strlen(small) == keep);
    POLICY_CHECK(strncmp(small, unique, keep) == 0);
    POLICY_CHECK(wmdbus_unique_name(server, NULL, 0u) == full_unique);

    const char *rule = "type='signal',interface='org.instantwm.Signal',member='Ping'";
    POLICY_CHECK(wmdbus_add_match(server, rule, strlen(rule)) == 1);
    for (int i = 0; i < 5; i++) { pump_once(server, client); }
    drain_queue(server);
    drain_queue(client);

    /* Peer.Ping is handled by the host gate without touching the queue. */
    uint64_t ping = wmdbus_new_method_call(
        unique, strlen(unique), object_path, strlen(object_path),
        "org.freedesktop.DBus.Peer", 25u, "Ping", 4u);
    POLICY_CHECK(ping != 0ULL);
    uint64_t ping_pending = wmdbus_send(client, ping);
    POLICY_CHECK(ping_pending != 0ULL);
    uint64_t ping_reply = wait_reply(server, client, ping_pending);
    POLICY_CHECK(ping_reply != 0ULL);
    POLICY_CHECK(wmdbus_message_type(ping_reply) == DBUS_MESSAGE_TYPE_METHOD_RETURN);
    POLICY_CHECK(wmdbus_queue_len(server) == 0u);
    wmdbus_message_unref(ping_reply);
    wmdbus_pending_unref(ping_pending);

    /* Field truncation, basic type matching and append classification. */
    uint64_t parsed = wmdbus_new_method_call(
        unique, strlen(unique), object_path, strlen(object_path),
        "org.instantwm.Test", 18u, "Hold", 4u);
    POLICY_CHECK(parsed != 0ULL);
    POLICY_CHECK(wmdbus_message_type(parsed) == DBUS_MESSAGE_TYPE_METHOD_CALL);
    char member_buf[2];
    POLICY_CHECK(wmdbus_message_field(parsed, 3u, member_buf, sizeof member_buf) == 4u);
    POLICY_CHECK(strcmp(member_buf, "H") == 0);
    memset(member_buf, 0x7f, sizeof member_buf);
    POLICY_CHECK(wmdbus_message_field(parsed, 99u, member_buf, sizeof member_buf) == 0u);
    POLICY_CHECK(member_buf[0] == '\0');

    uint64_t app = wmdbus_append_new(parsed);
    POLICY_CHECK(app != 0ULL);
    POLICY_CHECK(wmdbus_append_basic(app, DBUS_TYPE_DOUBLE, "", 0u, 0) == 0);
    POLICY_CHECK(wmdbus_append_basic(app, DBUS_TYPE_STRING, "hello world", 11u, 0) == 1);
    POLICY_CHECK(wmdbus_append_basic(app, DBUS_TYPE_UINT32, "", 0u, 7) == 1);
    wmdbus_iter_free(app);

    uint64_t it = wmdbus_iter_new(parsed);
    POLICY_CHECK(it != 0ULL);
    POLICY_CHECK(wmdbus_iter_type(it) == DBUS_TYPE_STRING);
    int64_t number = 0;
    char num_scratch[1] = { 0 };
    POLICY_CHECK(wmdbus_iter_get_basic(
        it, DBUS_TYPE_UINT32, num_scratch, sizeof num_scratch, &number) == 0u);
    char word[4];
    memset(word, 0x7f, sizeof word);
    POLICY_CHECK(wmdbus_iter_get_basic(
        it, DBUS_TYPE_STRING, word, sizeof word, &number) == 11u);
    POLICY_CHECK(strcmp(word, "hel") == 0);
    POLICY_CHECK(wmdbus_iter_get_basic(
        it, DBUS_TYPE_STRING, NULL, 0u, &number) == 11u);
    POLICY_CHECK(wmdbus_iter_next(it) == 1);
    POLICY_CHECK(wmdbus_iter_type(it) == DBUS_TYPE_UINT32);
    POLICY_CHECK(wmdbus_iter_get_basic(
        it, DBUS_TYPE_STRING, num_scratch, sizeof num_scratch, &number) == 0u);
    POLICY_CHECK(wmdbus_iter_get_basic(
        it, DBUS_TYPE_UINT32, num_scratch, sizeof num_scratch, &number) == 1u);
    POLICY_CHECK(number == 7);
    wmdbus_iter_free(it);
    wmdbus_message_unref(parsed);

    /* Fill the 64-message call queue. */
    uint64_t pending[65];
    memset(pending, 0, sizeof pending);
    for (int i = 0; i < 64; i++) {
        uint64_t call = wmdbus_new_method_call(
            unique, strlen(unique), object_path, strlen(object_path),
            "org.instantwm.Queue", 19u, "Hold", 4u);
        POLICY_CHECK(call != 0ULL);
        pending[i] = wmdbus_send(client, call);
        POLICY_CHECK(pending[i] != 0ULL);
    }
    POLICY_CHECK(pump_until_queue(server, client, 64u));
    POLICY_CHECK(wmdbus_queue_len(server) == 64u);

    /* A signal arriving at a full queue is dropped, not overflowed. */
    uint64_t dropped = wmdbus_new_signal(
        "/wmdbus/signal", 14u, "org.instantwm.Signal", 20u, "Ping", 4u);
    POLICY_CHECK(dropped != 0ULL);
    POLICY_CHECK(wmdbus_send_no_reply(client, dropped) == 1);
    for (int i = 0; i < 50; i++) { pump_once(server, client); }
    POLICY_CHECK(wmdbus_queue_len(server) == 64u);

    /* The 65th call overflows with a LimitsExceeded error reply. */
    uint64_t overflow = wmdbus_new_method_call(
        unique, strlen(unique), object_path, strlen(object_path),
        "org.instantwm.Queue", 19u, "Hold", 4u);
    POLICY_CHECK(overflow != 0ULL);
    pending[64] = wmdbus_send(client, overflow);
    POLICY_CHECK(pending[64] != 0ULL);
    uint64_t error_reply = wait_reply(server, client, pending[64]);
    POLICY_CHECK(error_reply != 0ULL);
    POLICY_CHECK(wmdbus_message_type(error_reply) == DBUS_MESSAGE_TYPE_ERROR);
    char error_name[128];
    memset(error_name, 0, sizeof error_name);
    POLICY_CHECK(wmdbus_message_field(
        error_reply, 5u, error_name, sizeof error_name) > 0u);
    POLICY_CHECK(strcmp(error_name, DBUS_ERROR_LIMITS_EXCEEDED) == 0);
    char error_text[128];
    memset(error_text, 0, sizeof error_text);
    POLICY_CHECK(wmdbus_message_error_text(
        error_reply, error_text, sizeof error_text) > 0u);
    POLICY_CHECK(strstr(error_text, "queue is full") != NULL);
    POLICY_CHECK(wmdbus_queue_len(server) == 64u);
    wmdbus_message_unref(error_reply);
    for (int i = 0; i < 65; i++) { wmdbus_pending_unref(pending[i]); }
    drain_queue(server);
    POLICY_CHECK(wmdbus_queue_len(server) == 0u);

    /* With room again, the same signal is queued and drained normally. */
    uint64_t queued = wmdbus_new_signal(
        "/wmdbus/signal", 14u, "org.instantwm.Signal", 20u, "Ping", 4u);
    POLICY_CHECK(queued != 0ULL);
    POLICY_CHECK(wmdbus_send_no_reply(client, queued) == 1);
    POLICY_CHECK(pump_until_queue(server, client, 1u));
    uint64_t got = wmdbus_next_call(server);
    POLICY_CHECK(got != 0ULL);
    POLICY_CHECK(wmdbus_message_type(got) == DBUS_MESSAGE_TYPE_SIGNAL);
    wmdbus_message_unref(got);
    drain_queue(server);
    drain_queue(client);

    /* Bus name request/release over the real bus. */
    const char *bus_name = "org.instantwm.DbusHostPolicyTest";
    POLICY_CHECK(wmdbus_request_name(
        server, bus_name, strlen(bus_name), DBUS_NAME_FLAG_DO_NOT_QUEUE) > 0);
    POLICY_CHECK(wmdbus_release_name(server, bus_name, strlen(bus_name)) > 0);
    pump_once(server, client);
    drain_queue(server);
    drain_queue(client);

    POLICY_CHECK(wmdbus_remove_match(server, rule, strlen(rule)) == 1);
    POLICY_CHECK(wmdbus_unregister_object(server, object_path, strlen(object_path)) == 1);
    POLICY_CHECK(wmdbus_unregister_object(server, object_path, strlen(object_path)) == 0);
    drain_queue(server);
    drain_queue(client);
    return 1;
}
