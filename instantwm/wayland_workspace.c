/*
 * wayland_workspace.c - ext-workspace-v1 server.
 *
 * Mapping (documented in PROTOCOLS.md): the nested host has one logical
 * output, so there is a single ext_workspace_group_v1 per client, assigned to
 * the output when the client binds wl_output. The group contains one
 * workspace per instantWM tag: by default tags 1..20 (TagsCfg.default),
 * named "1".."20" and with stable ids "tag-1".."tag-20". The workspace's
 * `desktop` is the zero-based tag index; active/urgent state comes from the
 * same bitmask layout instantWM uses for TagMask, synced through
 * wmwl_workspaces_sync.
 *
 * Request queueing, commit ordering, active/urgent state and create/remove
 * decisions live in backend/workspace_protocol.blood. This host owns the
 * wl_resource/wl_list/wl_array lifetimes, string buffers, wire event sends and
 * WM_EVENT_CLIENT_MESSAGE emission for the transition's effect list.
 *
 * Requests:
 *   activate      -> commit sets the single active tag and pushes a
 *                    WM_EVENT_CLIENT_MESSAGE (WM_CLIENT_MSG_WORKSPACE_ACTIVATE)
 *                    that the Wayland backend translates into
 *                    ClientMsgKind.NetCurrentDesktop, switching the WM tag.
 *   deactivate    -> commit clears the active bit when another workspace
 *                    stays active (instantWM always views at least one tag).
 *   create_workspace -> commit appends a dynamic workspace with the given
 *                    name (assigned to the same group, desktop = next free
 *                    tag index).
 *   remove        -> commit removes the workspace (never the last one), sends
 *                    workspace_leave + removed, and activates the first
 *                    remaining workspace when the active one was removed.
 *   commit        -> applies the queued requests atomically and emits done.
 *   stop          -> emits finished and destroys the manager object.
 *
 * Initial state is sent on bind: workspace_group, group capabilities/output,
 * workspace + id/name/coordinates/state/capabilities for every workspace,
 * workspace_enter, then done.
 */

#define _GNU_SOURCE
#include "wayland_protocols_extra.h"

#include "ext-workspace-v1-server-protocol.h"
#include "ext-workspace-v1-client-protocol.h"

#define WORKSPACE_MAX 32
#define WORKSPACE_NAME_MAX 64
#define WORKSPACE_ID_MAX 32
#define WORKSPACE_ACTION_MAX 32
#define WORKSPACE_EFFECT_MAX 64
#define WORKSPACE_PROTO 1u /* EXT_PROTO_WORKSPACE in backend/extension_host_policy.blood */

/* Request kinds, effect kinds and name kinds shared with workspace_protocol.blood. */
#define WORKSPACE_REQ_ACTIVATE 1u
#define WORKSPACE_REQ_DEACTIVATE 2u
#define WORKSPACE_REQ_CREATE 3u
#define WORKSPACE_REQ_REMOVE 4u
#define WORKSPACE_NAME_NUMBER 0u
#define WORKSPACE_NAME_CUSTOM 1u
#define WORKSPACE_EFFECT_REMOVE 1u
#define WORKSPACE_EFFECT_CREATE 2u
#define WORKSPACE_EFFECT_ACTIVATE 3u

/* Keep in sync with backend/workspace_protocol.blood (@repr(C) mirrors). */
typedef struct WorkspaceProtocolItem {
    uint32_t seq;
    uint32_t desktop;
    uint32_t dynamic;
    uint32_t name_kind;
    uint32_t name_number;
    uint32_t pad;
} WorkspaceProtocolItem;

typedef struct WorkspaceProtocolAction {
    uint32_t kind;
    uint32_t seq;
    uint32_t has_name;
    uint32_t pad;
} WorkspaceProtocolAction;

typedef struct WorkspaceProtocolState {
    uint32_t next_seq;
    uint32_t next_desktop;
    uint32_t active_mask;
    uint32_t urgent_mask;
    uint32_t count;
    uint32_t action_count;
    WorkspaceProtocolItem items[WORKSPACE_MAX];
    WorkspaceProtocolAction actions[WORKSPACE_ACTION_MAX];
} WorkspaceProtocolState;

typedef struct WorkspaceProtocolEffect {
    uint32_t kind;
    uint32_t seq;
    uint32_t desktop;
    uint32_t dynamic;
    uint32_t name_kind;
    uint32_t name_number;
    uint32_t index;
    uint32_t state_bits;
    uint32_t name_slot;
} WorkspaceProtocolEffect;

typedef struct WorkspaceProtocolEffects {
    uint32_t count;
    uint32_t refresh;
    uint32_t done;
    uint32_t ok;
    uint32_t slot;
    uint32_t seq;
    WorkspaceProtocolEffect items[WORKSPACE_EFFECT_MAX];
} WorkspaceProtocolEffects;

_Static_assert(sizeof(WorkspaceProtocolItem) == 24, "WorkspaceProtocolItem layout");
_Static_assert(sizeof(WorkspaceProtocolAction) == 16, "WorkspaceProtocolAction layout");
_Static_assert(sizeof(WorkspaceProtocolState) == 1304, "WorkspaceProtocolState layout");
_Static_assert(sizeof(WorkspaceProtocolEffect) == 36, "WorkspaceProtocolEffect layout");
_Static_assert(sizeof(WorkspaceProtocolEffects) == 2328, "WorkspaceProtocolEffects layout");

/* Mirrors WorkspaceNameSlots in backend/extension_host_policy.blood. */
typedef struct WorkspaceNameSlots {
    uint32_t seqs[WORKSPACE_MAX];
} WorkspaceNameSlots;

_Static_assert(sizeof(WorkspaceNameSlots) == 128, "WorkspaceNameSlots layout");

extern uint32_t wmwl_protocol_supported_version(uint32_t protocol);
extern uint32_t wmwl_protocol_bind_version(uint32_t protocol, uint32_t requested);
extern int32_t wmwl_workspace_name_find(const WorkspaceNameSlots *state, uint32_t capacity,
                                        uint32_t seq);
extern int32_t wmwl_workspace_name_set(WorkspaceNameSlots *state, uint32_t capacity,
                                       uint32_t seq);
extern int32_t wmwl_workspace_name_clear(WorkspaceNameSlots *state, uint32_t capacity,
                                         uint32_t seq);
extern uint32_t wmwl_workspace_name_sanitize_len(const uint8_t *name, size_t name_len,
                                                 uint32_t cap);
extern int32_t wmwl_workspace_format_id(uint32_t dynamic, uint32_t seq, uint32_t desktop,
                                        uint8_t *out, size_t cap);
extern int32_t wmwl_workspace_format_number(uint32_t name_number, uint8_t *out, size_t cap);

extern void wmwl_workspace_protocol_init(WorkspaceProtocolState *state, uint32_t count);
extern void wmwl_workspace_protocol_request(WorkspaceProtocolState *state, uint32_t kind,
                                   uint32_t seq, uint32_t has_name,
                                   WorkspaceProtocolEffects *out);
extern void wmwl_workspace_protocol_commit(WorkspaceProtocolState *state,
                                  WorkspaceProtocolEffects *out);
extern void wmwl_workspace_protocol_sync(WorkspaceProtocolState *state, uint32_t count,
                                uint32_t active_mask, uint32_t urgent_mask,
                                WorkspaceProtocolEffects *out);
extern void wmwl_workspace_protocol_set_name(WorkspaceProtocolState *state, uint32_t index,
                                    WorkspaceProtocolEffects *out);
extern uint32_t wmwl_workspace_protocol_state_bits(uint32_t active_mask,
                                          uint32_t urgent_mask, uint32_t index);

typedef struct WorkspaceManager WorkspaceManager;

typedef struct WorkspaceGroup {
    struct wl_list link;   /* manager->groups */
    struct wl_resource *resource;
} WorkspaceGroup;

typedef struct WorkspaceHandle {
    struct wl_list link;   /* manager->handles */
    struct wl_resource *resource;
    uint32_t seq;
    int removed;
} WorkspaceHandle;

struct WorkspaceManager {
    struct wl_list link;   /* g_workspace.managers */
    struct wl_resource *resource;
    struct wl_list groups;
    struct wl_list handles;
};

typedef struct WorkspaceState {
    WmwlHost *host;
    int ready;
    WorkspaceProtocolState core;
    /* Custom name slot ownership is Blood's WorkspaceNameSlots mirror; C owns
     * the string bytes indexed by the returned slot. */
    WorkspaceNameSlots name_slots;
    char custom_names[WORKSPACE_MAX][WORKSPACE_NAME_MAX];
    /* Names of queued create requests, indexed by pending action slot. */
    char action_names[WORKSPACE_ACTION_MAX][WORKSPACE_NAME_MAX];
    struct wl_list managers;
} WorkspaceState;

static WorkspaceState g_workspace;

static const struct ext_workspace_handle_v1_interface workspace_handle_impl;

static int workspace_item_index(uint32_t seq) {
    uint32_t limit = g_workspace.core.count;
    if (limit > WORKSPACE_MAX) limit = WORKSPACE_MAX;
    for (uint32_t i = 0; i < limit; i++) {
        if (g_workspace.core.items[i].seq == seq) return (int)i;
    }
    return -1;
}

static WorkspaceGroup *workspace_first_group(WorkspaceManager *m) {
    if (wl_list_empty(&m->groups)) return NULL;
    WorkspaceGroup *g = wl_container_of(m->groups.next, g, link);
    return g;
}

static uint32_t workspace_state_bits(const WorkspaceProtocolItem *it) {
    return wmwl_workspace_protocol_state_bits(g_workspace.core.active_mask,
                                     g_workspace.core.urgent_mask, it->desktop);
}

static const char *workspace_custom_name(uint32_t seq) {
    int32_t slot = wmwl_workspace_name_find(&g_workspace.name_slots, WORKSPACE_MAX, seq);
    if (slot < 0 || slot >= WORKSPACE_MAX) return NULL;
    return g_workspace.custom_names[slot];
}

static void workspace_custom_set(uint32_t seq, const char *name) {
    int32_t slot = wmwl_workspace_name_set(&g_workspace.name_slots, WORKSPACE_MAX, seq);
    if (slot < 0 || slot >= WORKSPACE_MAX) return;
    snprintf(g_workspace.custom_names[slot], WORKSPACE_NAME_MAX, "%s",
             name != NULL ? name : "");
}

static void workspace_custom_clear(uint32_t seq) {
    int32_t slot = wmwl_workspace_name_clear(&g_workspace.name_slots, WORKSPACE_MAX, seq);
    if (slot < 0 || slot >= WORKSPACE_MAX) return;
    g_workspace.custom_names[slot][0] = '\0';
}

static const char *workspace_item_id_text(uint32_t seq, uint32_t desktop,
                                          uint32_t dynamic, char *buf, size_t cap) {
    int32_t n = wmwl_workspace_format_id(
        dynamic, seq, desktop, (uint8_t *)buf, cap);
    if (n < 0 || (size_t)n >= cap) {
        if (cap > 0) buf[0] = '\0';
        return buf;
    }
    buf[n] = '\0';
    return buf;
}

static const char *workspace_item_name_text(uint32_t seq, uint32_t name_kind,
                                            uint32_t name_number, char *buf, size_t cap) {
    if (name_kind == WORKSPACE_NAME_CUSTOM) {
        const char *custom = workspace_custom_name(seq);
        return custom != NULL ? custom : "";
    }
    int32_t n = wmwl_workspace_format_number(name_number, (uint8_t *)buf, cap);
    if (n < 0 || (size_t)n >= cap) {
        if (cap > 0) buf[0] = '\0';
        return buf;
    }
    buf[n] = '\0';
    return buf;
}

static void workspace_handle_send_props_values(
    WorkspaceHandle *hd, uint32_t seq, uint32_t desktop, uint32_t dynamic,
    uint32_t name_kind, uint32_t name_number, uint32_t idx, uint32_t bits,
    int initial) {
    if (hd == NULL || hd->resource == NULL || hd->removed) return;
    if (hd->seq != seq) return;
    char id_buf[WORKSPACE_ID_MAX];
    char name_buf[WORKSPACE_NAME_MAX];
    if (initial) {
        const char *id = workspace_item_id_text(seq, desktop, dynamic,
                                                id_buf, sizeof id_buf);
        ext_workspace_handle_v1_send_id(hd->resource, id);
    }
    const char *name = workspace_item_name_text(seq, name_kind, name_number,
                                                name_buf, sizeof name_buf);
    ext_workspace_handle_v1_send_name(hd->resource, name);
    struct wl_array coords;
    wl_array_init(&coords);
    uint32_t *p = wl_array_add(&coords, sizeof *p);
    if (p != NULL) *p = idx;
    ext_workspace_handle_v1_send_coordinates(hd->resource, &coords);
    wl_array_release(&coords);
    ext_workspace_handle_v1_send_state(hd->resource, bits);
    if (initial) {
        ext_workspace_handle_v1_send_capabilities(hd->resource,
            EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ACTIVATE
            | EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_DEACTIVATE
            | EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_REMOVE);
    }
}

static void workspace_handle_send_props(WorkspaceHandle *hd, int idx, int initial) {
    if (hd == NULL || hd->resource == NULL || hd->removed) return;
    if (idx < 0 || idx >= (int)g_workspace.core.count) return;
    const WorkspaceProtocolItem *it = &g_workspace.core.items[idx];
    if (hd->seq != it->seq) return;
    workspace_handle_send_props_values(
        hd, it->seq, it->desktop, it->dynamic, it->name_kind, it->name_number,
        (uint32_t)idx, workspace_state_bits(it), initial);
}

static WorkspaceHandle *workspace_manager_find_handle(WorkspaceManager *m, uint32_t seq) {
    WorkspaceHandle *hd;
    wl_list_for_each(hd, &m->handles, link) {
        if (hd->seq == seq) return hd;
    }
    return NULL;
}

static void workspace_handle_resource_destroy(struct wl_resource *res) {
    WorkspaceHandle *hd = wl_resource_get_user_data(res);
    if (hd == NULL) return;
    wl_list_remove(&hd->link);
    free(hd);
}

static void workspace_group_resource_destroy(struct wl_resource *res) {
    WorkspaceGroup *g = wl_resource_get_user_data(res);
    if (g == NULL) return;
    wl_list_remove(&g->link);
    free(g);
}

static void workspace_handle_create_values(
    WorkspaceManager *m, uint32_t seq, uint32_t desktop, uint32_t dynamic,
    uint32_t name_kind, uint32_t name_number, uint32_t idx, uint32_t bits,
    int announce) {
    struct wl_client *cl = wl_resource_get_client(m->resource);
    struct wl_resource *r = wl_resource_create(cl, &ext_workspace_handle_v1_interface,
                                               wl_resource_get_version(m->resource), 0);
    if (r == NULL) { wl_client_post_no_memory(cl); return; }
    WorkspaceHandle *hd = calloc(1, sizeof *hd);
    if (hd == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(cl); return; }
    hd->resource = r;
    hd->seq = seq;
    wl_list_insert(m->handles.prev, &hd->link);
    wl_resource_set_implementation(r, &workspace_handle_impl, hd, workspace_handle_resource_destroy);
    if (announce) {
        ext_workspace_manager_v1_send_workspace(m->resource, r);
        workspace_handle_send_props_values(
            hd, seq, desktop, dynamic, name_kind, name_number, idx, bits, 1);
        WorkspaceGroup *g = workspace_first_group(m);
        if (g != NULL && g->resource != NULL) {
            ext_workspace_group_handle_v1_send_workspace_enter(g->resource, r);
        }
    }
}

static void workspace_notify_removed(uint32_t seq) {
    WorkspaceManager *m;
    wl_list_for_each(m, &g_workspace.managers, link) {
        WorkspaceHandle *hd;
        wl_list_for_each(hd, &m->handles, link) {
            if (hd->seq != seq || hd->removed || hd->resource == NULL) continue;
            WorkspaceGroup *g = workspace_first_group(m);
            if (g != NULL && g->resource != NULL) {
                ext_workspace_group_handle_v1_send_workspace_leave(g->resource, hd->resource);
            }
            ext_workspace_handle_v1_send_removed(hd->resource);
            hd->removed = 1;
        }
    }
}

static void workspace_broadcast_done(void) {
    WorkspaceManager *m;
    wl_list_for_each(m, &g_workspace.managers, link) {
        if (m->resource != NULL) ext_workspace_manager_v1_send_done(m->resource);
    }
}

static void workspace_emit_activate(uint32_t desktop) {
    if (g_workspace.host == NULL) return;
    WmwlEvent ev = event_new(WM_EVENT_CLIENT_MESSAGE, 0);
    ev.data[0] = WM_CLIENT_MSG_WORKSPACE_ACTIVATE;
    ev.data[1] = (int64_t)desktop;
    push_event(g_workspace.host, ev);
}

/* --- requests queued until commit --- */

static void workspace_queue_request(uint32_t kind, uint32_t seq, const char *name) {
    WorkspaceProtocolEffects out;
    memset(&out, 0, sizeof out);
    uint32_t has_name = kind == WORKSPACE_REQ_CREATE && name != NULL && name[0] != 0;
    wmwl_workspace_protocol_request(&g_workspace.core, kind, seq, has_name, &out);
    if (out.ok == 0u) return;
    if (kind == WORKSPACE_REQ_CREATE && out.slot < WORKSPACE_ACTION_MAX) {
        snprintf(g_workspace.action_names[out.slot], WORKSPACE_NAME_MAX, "%s",
                 name != NULL ? name : "");
    }
}

static void workspace_handle_activate(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WorkspaceHandle *hd = wl_resource_get_user_data(res);
    if (hd == NULL || hd->removed) return;
    workspace_queue_request(WORKSPACE_REQ_ACTIVATE, hd->seq, NULL);
}

static void workspace_handle_deactivate(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WorkspaceHandle *hd = wl_resource_get_user_data(res);
    if (hd == NULL || hd->removed) return;
    workspace_queue_request(WORKSPACE_REQ_DEACTIVATE, hd->seq, NULL);
}

static void workspace_handle_assign(struct wl_client *client, struct wl_resource *res,
                             struct wl_resource *group) {
    (void)client; (void)res; (void)group;
    /* Single group already owns every workspace; assign is not advertised. */
}

static void workspace_handle_remove_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WorkspaceHandle *hd = wl_resource_get_user_data(res);
    if (hd == NULL || hd->removed) return;
    workspace_queue_request(WORKSPACE_REQ_REMOVE, hd->seq, NULL);
}

static const struct ext_workspace_handle_v1_interface workspace_handle_impl = {
    .destroy = wmwl_resource_release,
    .activate = workspace_handle_activate,
    .deactivate = workspace_handle_deactivate,
    .assign = workspace_handle_assign,
    .remove = workspace_handle_remove_req,
};

static void workspace_group_create(struct wl_client *client, struct wl_resource *res,
                            const char *workspace) {
    (void)client; (void)res;
    workspace_queue_request(WORKSPACE_REQ_CREATE, 0u, workspace != NULL ? workspace : "");
}

static const struct ext_workspace_group_handle_v1_interface workspace_group_impl = {
    .create_workspace = workspace_group_create,
    .destroy = wmwl_resource_release,
};

/* --- commit processing --- */

static void workspace_action_apply(const WorkspaceProtocolEffect *e) {
    if (e->kind == WORKSPACE_EFFECT_REMOVE) {
        workspace_notify_removed(e->seq);
        workspace_custom_clear(e->seq);
    } else if (e->kind == WORKSPACE_EFFECT_CREATE) {
        if (e->name_kind == WORKSPACE_NAME_CUSTOM) {
            if (e->name_slot < WORKSPACE_ACTION_MAX) {
                workspace_custom_set(e->seq, g_workspace.action_names[e->name_slot]);
            } else {
                workspace_custom_set(e->seq, "");
            }
        }
        WorkspaceManager *m;
        wl_list_for_each(m, &g_workspace.managers, link) {
            if (workspace_manager_find_handle(m, e->seq) == NULL) {
                workspace_handle_create_values(
                    m, e->seq, e->desktop, e->dynamic, e->name_kind,
                    e->name_number, e->index, e->state_bits, 1);
            }
        }
    } else if (e->kind == WORKSPACE_EFFECT_ACTIVATE) {
        workspace_emit_activate(e->desktop);
    }
}

static void workspace_refresh_handles(void) {
    /* Refresh every live handle: indices (coordinates) and states may have
     * changed across create/remove/activate/deactivate in this commit. */
    WorkspaceManager *m;
    wl_list_for_each(m, &g_workspace.managers, link) {
        WorkspaceHandle *hd;
        wl_list_for_each(hd, &m->handles, link) {
            if (hd->removed) continue;
            int idx = workspace_item_index(hd->seq);
            if (idx >= 0) workspace_handle_send_props(hd, idx, 0);
        }
    }
}

static void workspace_apply_outcome(const WorkspaceProtocolEffects *out) {
    for (uint32_t i = 0; i < out->count && i < WORKSPACE_EFFECT_MAX; i++) {
        workspace_action_apply(&out->items[i]);
    }
    if (out->refresh != 0u) workspace_refresh_handles();
    if (out->done != 0u) workspace_broadcast_done();
}

static void workspace_manager_commit(struct wl_client *client, struct wl_resource *res) {
    (void)client; (void)res;
    WorkspaceProtocolEffects out;
    memset(&out, 0, sizeof out);
    wmwl_workspace_protocol_commit(&g_workspace.core, &out);
    workspace_apply_outcome(&out);
}

static void workspace_manager_stop(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    ext_workspace_manager_v1_send_finished(res);
    wl_resource_destroy(res);
}

static const struct ext_workspace_manager_v1_interface workspace_manager_impl = {
    .commit = workspace_manager_commit,
    .stop = workspace_manager_stop,
};

static void workspace_manager_resource_destroy(struct wl_resource *res) {
    WorkspaceManager *m = wl_resource_get_user_data(res);
    if (m == NULL) return;
    WorkspaceGroup *g, *gtmp;
    wl_list_for_each_safe(g, gtmp, &m->groups, link) {
        if (g->resource != NULL) wl_resource_destroy(g->resource);
    }
    WorkspaceHandle *hd, *htmp;
    wl_list_for_each_safe(hd, htmp, &m->handles, link) {
        if (hd->resource != NULL) wl_resource_destroy(hd->resource);
    }
    wl_list_remove(&m->link);
    free(m);
}

static void workspace_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    WmwlHost *h = data;
    if (h == NULL || !g_workspace.ready) return;
    uint32_t bind_version = wmwl_protocol_bind_version(WORKSPACE_PROTO, version);
    if (bind_version == 0u) return;
    struct wl_resource *res = wl_resource_create(client, &ext_workspace_manager_v1_interface, bind_version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    WorkspaceManager *m = calloc(1, sizeof *m);
    if (m == NULL) { wl_resource_destroy(res); wl_client_post_no_memory(client); return; }
    m->resource = res;
    wl_list_init(&m->groups);
    wl_list_init(&m->handles);
    wl_list_insert(g_workspace.managers.prev, &m->link);
    wl_resource_set_implementation(res, &workspace_manager_impl, m, workspace_manager_resource_destroy);

    struct wl_resource *gres = wl_resource_create(client, &ext_workspace_group_handle_v1_interface,
                                                  wl_resource_get_version(res), 0);
    if (gres != NULL) {
        WorkspaceGroup *g = calloc(1, sizeof *g);
        if (g != NULL) {
            g->resource = gres;
            wl_list_insert(m->groups.prev, &g->link);
            wl_resource_set_implementation(gres, &workspace_group_impl, g, workspace_group_resource_destroy);
            ext_workspace_manager_v1_send_workspace_group(res, gres);
            ext_workspace_group_handle_v1_send_capabilities(gres,
                EXT_WORKSPACE_GROUP_HANDLE_V1_GROUP_CAPABILITIES_CREATE_WORKSPACE);
            struct wl_resource *out = output_res_for_client(h, client);
            if (out != NULL) ext_workspace_group_handle_v1_send_output_enter(gres, out);
        } else {
            wl_resource_destroy(gres);
        }
    }
    uint32_t limit = g_workspace.core.count;
    if (limit > WORKSPACE_MAX) limit = WORKSPACE_MAX;
    for (uint32_t i = 0; i < limit; i++) {
        const WorkspaceProtocolItem *it = &g_workspace.core.items[i];
        workspace_handle_create_values(
            m, it->seq, it->desktop, it->dynamic, it->name_kind, it->name_number,
            i, workspace_state_bits(it), 1);
    }
    ext_workspace_manager_v1_send_done(res);
}

/* --- host API --- */

void workspace_register(WmwlHost *h) {
    memset(&g_workspace, 0, sizeof g_workspace);
    wl_list_init(&g_workspace.managers);
    g_workspace.host = h;
    g_workspace.ready = 1;
    wmwl_workspace_protocol_init(&g_workspace.core, WM_WORKSPACES_DEFAULT);
    uint32_t version = wmwl_protocol_supported_version(WORKSPACE_PROTO);
    if (version == 0u) version = 1u;
    wl_global_create(h->display, &ext_workspace_manager_v1_interface, (int)version,
                     h, workspace_manager_bind);
}

void workspace_teardown(WmwlHost *h) {
    (void)h;
    /* Resource destructors have already run during wl_display_destroy_clients
     * (or will never run again); drop any remaining manager records. */
    WorkspaceManager *m, *tmp;
    wl_list_for_each_safe(m, tmp, &g_workspace.managers, link) {
        wl_list_remove(&m->link);
        free(m);
    }
    wl_list_init(&g_workspace.managers);
    g_workspace.ready = 0;
    g_workspace.host = NULL;
    g_workspace.core.count = 0u;
    g_workspace.core.action_count = 0u;
}

void workspace_output_bound(WmwlHost *h, struct wl_client *client,
                            struct wl_resource *output_res) {
    if (h == NULL || client == NULL || output_res == NULL || !g_workspace.ready) return;
    WorkspaceManager *m;
    wl_list_for_each(m, &g_workspace.managers, link) {
        if (m->resource == NULL || wl_resource_get_client(m->resource) != client) continue;
        WorkspaceGroup *g = workspace_first_group(m);
        if (g != NULL && g->resource != NULL) {
            ext_workspace_group_handle_v1_send_output_enter(g->resource, output_res);
        }
    }
}

uint32_t wmwl_workspaces_count(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_workspace.ready) return 0u;
    return g_workspace.core.count;
}

uint32_t wmwl_workspaces_state(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_workspace.ready) return 0u;
    return g_workspace.core.active_mask;
}

int32_t wmwl_workspaces_sync(uint64_t handle, uint32_t count,
                             uint32_t active_mask, uint32_t urgent_mask) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_workspace.ready) return 0;
    WorkspaceProtocolEffects out;
    memset(&out, 0, sizeof out);
    wmwl_workspace_protocol_sync(&g_workspace.core, count, active_mask, urgent_mask, &out);
    if (out.ok == 0u) return 0;
    workspace_apply_outcome(&out);
    return 1;
}

int32_t wmwl_workspace_set_name(uint64_t handle, uint32_t index,
                                const uint8_t *name, size_t name_len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_workspace.ready || name == NULL) return 0;
    char buf[WORKSPACE_NAME_MAX];
    size_t n = (size_t)wmwl_workspace_name_sanitize_len(
        name, name_len, WORKSPACE_NAME_MAX);
    if (n >= sizeof buf) n = sizeof buf - 1u;
    if (n > 0) memcpy(buf, name, n);
    buf[n] = 0;
    WorkspaceProtocolEffects out;
    memset(&out, 0, sizeof out);
    wmwl_workspace_protocol_set_name(&g_workspace.core, index, &out);
    if (out.ok == 0u) return 0;
    workspace_custom_set(out.seq, buf);
    WorkspaceManager *m;
    wl_list_for_each(m, &g_workspace.managers, link) {
        WorkspaceHandle *hd = workspace_manager_find_handle(m, out.seq);
        if (hd != NULL && !hd->removed && hd->resource != NULL) {
            ext_workspace_handle_v1_send_name(hd->resource, buf);
        }
    }
    workspace_apply_outcome(&out);
    return 1;
}


void protocols_extra_teardown(WmwlHost *h) {
    workspace_teardown(h);
    toplevel_icon_teardown(h);
}
