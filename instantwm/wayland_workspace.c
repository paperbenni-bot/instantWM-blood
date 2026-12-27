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

typedef struct WorkspaceCustomName {
    uint32_t seq;          /* 0 means the slot is free */
    char name[WORKSPACE_NAME_MAX];
} WorkspaceCustomName;

typedef struct WorkspaceState {
    WmwlHost *host;
    int ready;
    WorkspaceProtocolState core;
    /* Custom names are keyed by stable item seq; C owns the string bytes. */
    WorkspaceCustomName custom_names[WORKSPACE_MAX];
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

static WorkspaceCustomName *workspace_custom_find(uint32_t seq) {
    if (seq == 0u) return NULL;
    for (int i = 0; i < WORKSPACE_MAX; i++) {
        if (g_workspace.custom_names[i].seq == seq) return &g_workspace.custom_names[i];
    }
    return NULL;
}

static void workspace_custom_set(uint32_t seq, const char *name) {
    if (seq == 0u) return;
    WorkspaceCustomName *slot = workspace_custom_find(seq);
    if (slot == NULL) {
        for (int i = 0; i < WORKSPACE_MAX; i++) {
            if (g_workspace.custom_names[i].seq == 0u) {
                slot = &g_workspace.custom_names[i];
                break;
            }
        }
    }
    if (slot == NULL) slot = &g_workspace.custom_names[0];
    slot->seq = seq;
    snprintf(slot->name, sizeof slot->name, "%s", name != NULL ? name : "");
}

static void workspace_custom_clear(uint32_t seq) {
    WorkspaceCustomName *slot = workspace_custom_find(seq);
    if (slot == NULL) return;
    slot->seq = 0u;
    slot->name[0] = '\0';
}

static const char *workspace_item_id_text(uint32_t seq, uint32_t desktop,
                                          uint32_t dynamic, char *buf, size_t cap) {
    if (dynamic != 0u) snprintf(buf, cap, "ws-%u", (unsigned)seq);
    else snprintf(buf, cap, "tag-%u", (unsigned)(desktop + 1u));
    return buf;
}

static const char *workspace_item_name_text(uint32_t seq, uint32_t name_kind,
                                            uint32_t name_number, char *buf, size_t cap) {
    if (name_kind == WORKSPACE_NAME_CUSTOM) {
        WorkspaceCustomName *slot = workspace_custom_find(seq);
        return slot != NULL ? slot->name : "";
    }
    snprintf(buf, cap, "%u", (unsigned)name_number);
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
    struct wl_resource *res = wl_resource_create(client, &ext_workspace_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    WorkspaceManager *m = calloc(1, sizeof *m);
    if (m == NULL) { wl_resource_destroy(res); wl_client_post_no_memory(client); return; }
    m->resource = res;
    wl_list_init(&m->groups);
    wl_list_init(&m->handles);
    wl_list_insert(g_workspace.managers.prev, &m->link);
    wl_resource_set_implementation(res, &workspace_manager_impl, m, workspace_manager_resource_destroy);

    struct wl_resource *gres = wl_resource_create(client, &ext_workspace_group_handle_v1_interface, version, 0);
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
    wl_global_create(h->display, &ext_workspace_manager_v1_interface, 1, h, workspace_manager_bind);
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
    size_t n = name_len < sizeof buf - 1u ? name_len : sizeof buf - 1u;
    if (n > 0) memcpy(buf, name, n);
    buf[n] = 0;
    /* Reject an embedded NUL early (text argument is NUL-terminated). */
    for (size_t i = 0; i < n; i++) if (buf[i] == 0) { n = i; break; }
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


/* --- native protocol regression test hooks --- */

#define WPT_MAX_WS 64

typedef struct Wpt Wpt;

typedef struct WptWs {
    Wpt *owner;
    struct ext_workspace_handle_v1 *proxy;
    char id[64];
    char name[64];
    uint32_t state;
    uint32_t caps;
    uint32_t coord;
    int have_coord;
    int entered;
    int leaves;
    int removed;
    int state_events;
} WptWs;

struct Wpt {
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    uint32_t manager_name;
    struct ext_workspace_manager_v1 *manager;
    struct ext_workspace_group_handle_v1 *group;
    uint32_t group_caps;
    int groups;
    int workspaces;
    int done;
    int finished;
    int ws_count;
    WptWs ws[WPT_MAX_WS];
};

static WptWs *wpt_find_proxy(Wpt *w, struct ext_workspace_handle_v1 *proxy) {
    for (int i = 0; i < w->ws_count; i++) {
        if (w->ws[i].proxy == proxy) return &w->ws[i];
    }
    return NULL;
}

static WptWs *wpt_find_id(Wpt *w, const char *id) {
    for (int i = 0; i < w->ws_count; i++) {
        if (!w->ws[i].removed && strcmp(w->ws[i].id, id) == 0) return &w->ws[i];
    }
    return NULL;
}

static void wpt_ws_id(void *data, struct ext_workspace_handle_v1 *w, const char *id) {
    (void)w;
    WptWs *ws = data;
    if (id != NULL) snprintf(ws->id, sizeof ws->id, "%s", id);
}
static void wpt_ws_name(void *data, struct ext_workspace_handle_v1 *w, const char *name) {
    (void)w;
    WptWs *ws = data;
    if (name != NULL) snprintf(ws->name, sizeof ws->name, "%s", name);
}
static void wpt_ws_coordinates(void *data, struct ext_workspace_handle_v1 *w,
                               struct wl_array *coords) {
    (void)w;
    WptWs *ws = data;
    if (coords != NULL && coords->size >= sizeof(uint32_t)) {
        uint32_t *v = coords->data;
        ws->coord = v[0];
        ws->have_coord = 1;
    }
}
static void wpt_ws_state(void *data, struct ext_workspace_handle_v1 *w, uint32_t state) {
    (void)w;
    WptWs *ws = data;
    ws->state = state;
    ws->state_events++;
}
static void wpt_ws_caps(void *data, struct ext_workspace_handle_v1 *w, uint32_t caps) {
    (void)w;
    ((WptWs *)data)->caps = caps;
}
static void wpt_ws_removed(void *data, struct ext_workspace_handle_v1 *w) {
    (void)w;
    ((WptWs *)data)->removed = 1;
}

static const struct ext_workspace_handle_v1_listener wpt_ws_listener = {
    .id = wpt_ws_id,
    .name = wpt_ws_name,
    .coordinates = wpt_ws_coordinates,
    .state = wpt_ws_state,
    .capabilities = wpt_ws_caps,
    .removed = wpt_ws_removed,
};

static void wpt_group_caps(void *data, struct ext_workspace_group_handle_v1 *g, uint32_t caps) {
    (void)g;
    ((Wpt *)data)->group_caps = caps;
}
static void wpt_group_output_enter(void *data, struct ext_workspace_group_handle_v1 *g,
                                   struct wl_output *out) {
    (void)data; (void)g; (void)out;
}
static void wpt_group_output_leave(void *data, struct ext_workspace_group_handle_v1 *g,
                                   struct wl_output *out) {
    (void)data; (void)g; (void)out;
}
static void wpt_group_workspace_enter(void *data, struct ext_workspace_group_handle_v1 *g,
                                      struct ext_workspace_handle_v1 *w) {
    (void)g;
    Wpt *t = data;
    WptWs *ws = wpt_find_proxy(t, w);
    if (ws != NULL) ws->entered = 1;
}
static void wpt_group_workspace_leave(void *data, struct ext_workspace_group_handle_v1 *g,
                                      struct ext_workspace_handle_v1 *w) {
    (void)g;
    Wpt *t = data;
    WptWs *ws = wpt_find_proxy(t, w);
    if (ws != NULL) ws->leaves++;
}
static void wpt_group_removed(void *data, struct ext_workspace_group_handle_v1 *g) {
    (void)data; (void)g;
}

static const struct ext_workspace_group_handle_v1_listener wpt_group_listener = {
    .capabilities = wpt_group_caps,
    .output_enter = wpt_group_output_enter,
    .output_leave = wpt_group_output_leave,
    .workspace_enter = wpt_group_workspace_enter,
    .workspace_leave = wpt_group_workspace_leave,
    .removed = wpt_group_removed,
};

static void wpt_manager_group(void *data, struct ext_workspace_manager_v1 *m,
                              struct ext_workspace_group_handle_v1 *g) {
    (void)m;
    Wpt *t = data;
    t->groups++;
    t->group = g;
    ext_workspace_group_handle_v1_add_listener(g, &wpt_group_listener, t);
}
static void wpt_manager_workspace(void *data, struct ext_workspace_manager_v1 *m,
                                  struct ext_workspace_handle_v1 *w) {
    (void)m;
    Wpt *t = data;
    t->workspaces++;
    if (t->ws_count >= WPT_MAX_WS) return;
    WptWs *ws = &t->ws[t->ws_count++];
    memset(ws, 0, sizeof *ws);
    ws->owner = t;
    ws->proxy = w;
    ext_workspace_handle_v1_add_listener(w, &wpt_ws_listener, ws);
}
static void wpt_manager_done(void *data, struct ext_workspace_manager_v1 *m) {
    (void)m;
    ((Wpt *)data)->done++;
}
static void wpt_manager_finished(void *data, struct ext_workspace_manager_v1 *m) {
    (void)m;
    ((Wpt *)data)->finished++;
}

static const struct ext_workspace_manager_v1_listener wpt_manager_listener = {
    .workspace_group = wpt_manager_group,
    .workspace = wpt_manager_workspace,
    .done = wpt_manager_done,
    .finished = wpt_manager_finished,
};

static int wpt_pump(Wpt *w, int rounds) {
    WmwlHost *h = w->host;
    for (int i = 0; i < rounds; i++) {
        if (wl_display_flush(w->display) < 0) return 0;
        wl_event_loop_dispatch(h->loop, 0);
        wl_display_flush_clients(h->display);
        if (wl_display_dispatch_pending(w->display) < 0) return 0;
        if (wl_display_prepare_read(w->display) == 0) {
            struct pollfd p = { wl_display_get_fd(w->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                if (wl_display_read_events(w->display) < 0) return 0;
                if (wl_display_dispatch_pending(w->display) < 0) return 0;
            } else {
                wl_display_cancel_read(w->display);
            }
        }
    }
    return 1;
}

static void wpt_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                                const char *iface, uint32_t version) {
    (void)reg; (void)version;
    Wpt *w = data;
    if (iface != NULL && strcmp(iface, "ext_workspace_manager_v1") == 0) {
        w->manager_name = name;
    }
}

static void wpt_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data; (void)reg; (void)name;
}

static const struct wl_registry_listener wpt_registry_listener = {
    .global = wpt_registry_global,
    .global_remove = wpt_registry_remove,
};

static Wpt *wpt_open(WmwlHost *h) {
    if (h == NULL || h->socket[0] == 0) return NULL;
    Wpt *w = calloc(1, sizeof *w);
    if (w == NULL) return NULL;
    w->host = h;
    w->display = wl_display_connect(h->socket);
    if (w->display == NULL) { free(w); return NULL; }
    w->registry = wl_display_get_registry(w->display);
    if (w->registry == NULL) {
        wl_display_disconnect(w->display);
        free(w);
        return NULL;
    }
    wl_registry_add_listener(w->registry, &wpt_registry_listener, w);
    if (!wpt_pump(w, 8)) {
        wl_display_disconnect(w->display);
        free(w);
        return NULL;
    }
    return w;
}

static int wpt_bind_manager(Wpt *w) {
    if (w->manager_name == 0u) return 0;
    w->manager = wl_registry_bind(w->registry, w->manager_name,
                                  &ext_workspace_manager_v1_interface, 1);
    if (w->manager == NULL) return 0;
    ext_workspace_manager_v1_add_listener(w->manager, &wpt_manager_listener, w);
    return wpt_pump(w, 16);
}

static void wpt_close(Wpt *w) {
    if (w == NULL) return;
    if (w->display != NULL) {
        wl_display_flush(w->display);
        wl_display_disconnect(w->display);
    }
    free(w);
}

static int wpt_drain_activates(WmwlHost *h, uint32_t *out, int cap) {
    int n = 0;
    WmwlEvent ev;
    while (pop_event(h, &ev)) {
        if (ev.kind == WM_EVENT_CLIENT_MESSAGE
            && ev.data[0] == (int64_t)WM_CLIENT_MSG_WORKSPACE_ACTIVATE) {
            if (out != NULL && n < cap) out[n] = (uint32_t)ev.data[1];
            n++;
        }
    }
    return n;
}

static int wpt_commit_pump(Wpt *w, int rounds) {
    ext_workspace_manager_v1_commit(w->manager);
    return wpt_pump(w, rounds);
}

int32_t wmwl_test_workspace_protocol_batch(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_workspace.ready || h->socket[0] == 0) return 0;
    Wpt *w = wpt_open(h);
    if (w == NULL) return 0;
    int32_t rc = 0;
    if (!wpt_bind_manager(w)) goto out;
    if (w->ws_count != 20 || w->workspaces != 20 || w->done < 1 || w->group == NULL) goto out;
    if ((w->group_caps & EXT_WORKSPACE_GROUP_HANDLE_V1_GROUP_CAPABILITIES_CREATE_WORKSPACE) == 0u) goto out;
    WptWs *tag1 = wpt_find_id(w, "tag-1");
    WptWs *tag2 = wpt_find_id(w, "tag-2");
    WptWs *tag3 = wpt_find_id(w, "tag-3");
    if (tag1 == NULL || tag2 == NULL || tag3 == NULL) goto out;
    (void)wpt_drain_activates(h, NULL, 0);

    /* Batch ordering: two queued activates commit in request order. */
    ext_workspace_handle_v1_activate(tag2->proxy);
    ext_workspace_handle_v1_activate(tag3->proxy);
    if (!wpt_commit_pump(w, 16)) goto out;
    if (wmwl_workspaces_state(handle) != (1u << 2)) goto out;
    uint32_t events[64];
    int nevents = wpt_drain_activates(h, events, 64);
    if (nevents != 2 || events[0] != 1u || events[1] != 2u) goto out;
    if ((tag3->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) == 0u) goto out;
    if ((tag2->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) != 0u) goto out;

    /* Deactivating the only active workspace is ignored. */
    ext_workspace_handle_v1_deactivate(tag3->proxy);
    if (!wpt_commit_pump(w, 12)) goto out;
    if (wmwl_workspaces_state(handle) != (1u << 2)) goto out;
    if ((tag3->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) == 0u) goto out;
    if (wpt_drain_activates(h, NULL, 0) != 0) goto out;

    /* Queue capacity: 32 activates fill the batch, the 33rd is dropped. */
    for (int i = 0; i < WORKSPACE_ACTION_MAX; i++) {
        ext_workspace_handle_v1_activate(tag2->proxy);
    }
    ext_workspace_handle_v1_activate(tag3->proxy);
    if (!wpt_commit_pump(w, 16)) goto out;
    if (wmwl_workspaces_state(handle) != (1u << 1)) goto out;
    nevents = wpt_drain_activates(h, events, 64);
    if (nevents != WORKSPACE_ACTION_MAX) goto out;
    for (int i = 0; i < nevents; i++) {
        if (events[i] != 1u) goto out;
    }

    /* Create a dynamic workspace and remove another workspace in one commit. */
    int done_before = w->done;
    ext_workspace_group_handle_v1_create_workspace(w->group, "batch");
    ext_workspace_handle_v1_remove(tag1->proxy);
    if (!wpt_commit_pump(w, 16)) goto out;
    if (w->done <= done_before) goto out;
    if (wmwl_workspaces_count(handle) != 20u) goto out;
    if (!tag1->removed || tag1->leaves < 1) goto out;
    WptWs *batch = wpt_find_id(w, "ws-21");
    if (batch == NULL) goto out;
    if (strcmp(batch->name, "batch") != 0) goto out;
    if (!batch->have_coord || batch->coord != 19u) goto out;
    if (!batch->entered) goto out;
    if ((batch->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) != 0u) goto out;
    tag2 = wpt_find_id(w, "tag-2");
    if (tag2 == NULL || (tag2->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) == 0u) goto out;

    /* Empty create name uses the pre-create workspace count + 1. */
    ext_workspace_group_handle_v1_create_workspace(w->group, "");
    if (!wpt_commit_pump(w, 16)) goto out;
    if (wmwl_workspaces_count(handle) != 21u) goto out;
    WptWs *unnamed = wpt_find_id(w, "ws-22");
    if (unnamed == NULL || strcmp(unnamed->name, "21") != 0) goto out;
    if (!unnamed->have_coord || unnamed->coord != 20u) goto out;
    if (!unnamed->entered) goto out;

    /* Host rename reaches the client and emits done. */
    done_before = w->done;
    if (wmwl_workspace_set_name(handle, 0u, (const uint8_t *)"dev", 3u) != 1) goto out;
    if (!wpt_pump(w, 12)) goto out;
    tag2 = wpt_find_id(w, "tag-2");
    if (tag2 == NULL || strcmp(tag2->name, "dev") != 0) goto out;
    if (w->done <= done_before) goto out;

    /* Removing the last remaining workspace is rejected. */
    if (wmwl_workspaces_sync(handle, 1u, 1u, 0u) != 1) goto out;
    if (!wpt_pump(w, 20)) goto out;
    if (wmwl_workspaces_count(handle) != 1u || wmwl_workspaces_state(handle) != 1u) goto out;
    WptWs *only = wpt_find_id(w, "tag-1");
    if (only == NULL) goto out;
    int leaves_before = only->leaves;
    ext_workspace_handle_v1_remove(only->proxy);
    if (!wpt_commit_pump(w, 12)) goto out;
    if (only->removed || only->leaves != leaves_before) goto out;
    if (wmwl_workspaces_count(handle) != 1u) goto out;
    rc = 1;
out:
    wpt_close(w);
    return rc;
}

int32_t wmwl_test_workspace_protocol_remove_sync(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_workspace.ready || h->socket[0] == 0) return 0;
    Wpt *w = wpt_open(h);
    if (w == NULL) return 0;
    int32_t rc = 0;
    if (!wpt_bind_manager(w)) goto out;
    WptWs *tag1 = wpt_find_id(w, "tag-1");
    WptWs *tag2 = wpt_find_id(w, "tag-2");
    WptWs *tag3 = wpt_find_id(w, "tag-3");
    if (tag1 == NULL || tag2 == NULL || tag3 == NULL) goto out;
    (void)wpt_drain_activates(h, NULL, 0);

    /* Removing the active workspace selects the first remaining workspace. */
    ext_workspace_handle_v1_remove(tag1->proxy);
    if (!wpt_commit_pump(w, 16)) goto out;
    if (wmwl_workspaces_count(handle) != 19u) goto out;
    if (wmwl_workspaces_state(handle) != (1u << 1)) goto out;
    if (!tag1->removed || tag1->leaves < 1) goto out;
    uint32_t events[4];
    if (wpt_drain_activates(h, events, 4) != 1 || events[0] != 1u) goto out;
    tag2 = wpt_find_id(w, "tag-2");
    if (tag2 == NULL || (tag2->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) == 0u) goto out;

    /* A queued action whose target is removed by sync before commit is stale. */
    tag3 = wpt_find_id(w, "tag-3");
    if (tag3 == NULL) goto out;
    ext_workspace_handle_v1_activate(tag3->proxy);
    if (!wpt_pump(w, 6)) goto out;
    if (wmwl_workspaces_sync(handle, 2u, 1u << 1, 0u) != 1) goto out;
    if (!wpt_pump(w, 16)) goto out;
    if (wmwl_workspaces_count(handle) != 2u || wmwl_workspaces_state(handle) != (1u << 1)) goto out;
    if (!wpt_commit_pump(w, 12)) goto out;
    if (wmwl_workspaces_state(handle) != (1u << 1)) goto out;
    if (wpt_drain_activates(h, NULL, 0) != 0) goto out;

    /* Sync grow clamps urgent masks, falls back active to tag 1, and names
     * the new base workspace with its 1-based tag number. */
    if (wmwl_workspaces_sync(handle, 3u, 0u, 0xFFFFFFFFu) != 1) goto out;
    if (!wpt_pump(w, 16)) goto out;
    if (wmwl_workspaces_count(handle) != 3u || wmwl_workspaces_state(handle) != 1u) goto out;
    WptWs *new1 = wpt_find_id(w, "tag-1");
    WptWs *new2 = wpt_find_id(w, "tag-2");
    WptWs *new3 = wpt_find_id(w, "tag-3");
    if (new1 == NULL || new2 == NULL || new3 == NULL) goto out;
    if (new1->state != (EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE | EXT_WORKSPACE_HANDLE_V1_STATE_URGENT)) goto out;
    if (new2->state != EXT_WORKSPACE_HANDLE_V1_STATE_URGENT) goto out;
    if (new3->state != EXT_WORKSPACE_HANDLE_V1_STATE_URGENT) goto out;
    if (strcmp(new3->name, "3") != 0) goto out;

    /* Renames survive sync; removing active tag 1 leaves tag 2 active. */
    if (wmwl_workspace_set_name(handle, 1u, (const uint8_t *)"work", 4u) != 1) goto out;
    if (!wpt_pump(w, 12)) goto out;
    new2 = wpt_find_id(w, "tag-2");
    if (new2 == NULL || strcmp(new2->name, "work") != 0) goto out;
    if (wmwl_workspaces_sync(handle, 3u, 0u, 0xFFFFFFFFu) != 1) goto out;
    if (!wpt_pump(w, 12)) goto out;
    new2 = wpt_find_id(w, "tag-2");
    if (new2 == NULL || strcmp(new2->name, "work") != 0) goto out;
    new1 = wpt_find_id(w, "tag-1");
    if (new1 == NULL) goto out;
    ext_workspace_handle_v1_remove(new1->proxy);
    if (!wpt_commit_pump(w, 12)) goto out;
    if (wmwl_workspaces_count(handle) != 2u || wmwl_workspaces_state(handle) != (1u << 1)) goto out;

    /* Shrink past a lone out-of-range workspace: replace it with base tag 1
     * instead of keeping both (regression for the last-item sync skip). */
    if (wmwl_workspaces_sync(handle, 1u, 1u, 0u) != 1) goto out;
    if (!wpt_pump(w, 16)) goto out;
    if (wmwl_workspaces_count(handle) != 1u || wmwl_workspaces_state(handle) != 1u) goto out;
    WptWs *final1 = wpt_find_id(w, "tag-1");
    if (final1 == NULL) goto out;
    if ((final1->state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) == 0u) goto out;
    int leaves_before = final1->leaves;
    ext_workspace_handle_v1_remove(final1->proxy);
    if (!wpt_commit_pump(w, 12)) goto out;
    if (final1->removed || final1->leaves != leaves_before) goto out;
    if (wmwl_workspaces_count(handle) != 1u) goto out;
    rc = 1;
out:
    wpt_close(w);
    return rc;
}

void protocols_extra_teardown(WmwlHost *h) {
    workspace_teardown(h);
    toplevel_icon_teardown(h);
}

int32_t wmwl_test_workspace_state_bits(uint32_t active_mask,
                                       uint32_t urgent_mask, uint32_t index) {
    uint32_t st = 0;
    if (index < 32u) {
        if (active_mask & (1u << index)) st |= EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE;
        if (urgent_mask & (1u << index)) st |= EXT_WORKSPACE_HANDLE_V1_STATE_URGENT;
    }
    return (int32_t)st;
}
