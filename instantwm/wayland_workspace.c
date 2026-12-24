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
 * wmwl_workspaces_sync (the Blood-side policy lives in backend/wayland.blood).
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

#define WORKSPACE_MAX 32
#define WORKSPACE_NAME_MAX 64
#define WORKSPACE_ID_MAX 32
#define WORKSPACE_ACTION_MAX 32

typedef struct WorkspaceModelItem {
    uint32_t seq;          /* stable identity, never reused */
    uint32_t desktop;      /* zero-based instantWM tag index */
    int dynamic;           /* created by create_workspace */
    char id[WORKSPACE_ID_MAX];
    char name[WORKSPACE_NAME_MAX];
} WorkspaceModelItem;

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

enum {
    WORKSPACE_ACT_ACTIVATE = 1,
    WORKSPACE_ACT_DEACTIVATE,
    WORKSPACE_ACT_CREATE,
    WORKSPACE_ACT_REMOVE,
};

typedef struct WorkspaceAction {
    int kind;
    uint32_t seq;
    char name[WORKSPACE_NAME_MAX];
} WorkspaceAction;

typedef struct WorkspaceState {
    WmwlHost *host;
    int ready;
    uint32_t next_seq;
    uint32_t next_desktop;
    uint32_t active_mask;
    uint32_t urgent_mask;
    WorkspaceModelItem items[WORKSPACE_MAX];
    int count;
    struct wl_list managers;
    WorkspaceAction actions[WORKSPACE_ACTION_MAX];
    int action_count;
} WorkspaceState;

static WorkspaceState g_workspace;

static const struct ext_workspace_handle_v1_interface workspace_handle_impl;

static int workspace_item_index(uint32_t seq) {
    for (int i = 0; i < g_workspace.count; i++) {
        if (g_workspace.items[i].seq == seq) return i;
    }
    return -1;
}

static WorkspaceGroup *workspace_first_group(WorkspaceManager *m) {
    if (wl_list_empty(&m->groups)) return NULL;
    WorkspaceGroup *g = wl_container_of(m->groups.next, g, link);
    return g;
}

static uint32_t workspace_state_bits(const WorkspaceModelItem *it) {
    uint32_t st = 0;
    if (it->desktop < 32u) {
        if (g_workspace.active_mask & (1u << it->desktop)) st |= EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE;
        if (g_workspace.urgent_mask & (1u << it->desktop)) st |= EXT_WORKSPACE_HANDLE_V1_STATE_URGENT;
    }
    return st;
}

static void workspace_handle_send_props(WorkspaceHandle *hd, int idx, int initial) {
    if (hd == NULL || hd->resource == NULL || hd->removed) return;
    if (idx < 0 || idx >= g_workspace.count) return;
    WorkspaceModelItem *it = &g_workspace.items[idx];
    if (hd->seq != it->seq) return;
    if (initial) {
        ext_workspace_handle_v1_send_id(hd->resource, it->id);
    }
    ext_workspace_handle_v1_send_name(hd->resource, it->name);
    struct wl_array coords;
    wl_array_init(&coords);
    uint32_t *p = wl_array_add(&coords, sizeof *p);
    if (p != NULL) *p = (uint32_t)idx;
    ext_workspace_handle_v1_send_coordinates(hd->resource, &coords);
    wl_array_release(&coords);
    ext_workspace_handle_v1_send_state(hd->resource, workspace_state_bits(it));
    if (initial) {
        ext_workspace_handle_v1_send_capabilities(hd->resource,
            EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ACTIVATE
            | EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_DEACTIVATE
            | EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_REMOVE);
    }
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

static void workspace_handle_create(WorkspaceManager *m, uint32_t seq, int announce) {
    int idx = workspace_item_index(seq);
    if (idx < 0) return;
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
        workspace_handle_send_props(hd, idx, 1);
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

static void workspace_queue(int kind, uint32_t seq, const char *name) {
    if (g_workspace.action_count >= WORKSPACE_ACTION_MAX) return;
    WorkspaceAction *a = &g_workspace.actions[g_workspace.action_count++];
    memset(a, 0, sizeof *a);
    a->kind = kind;
    a->seq = seq;
    if (name != NULL) snprintf(a->name, sizeof a->name, "%s", name);
}

static void workspace_handle_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static void workspace_handle_activate(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WorkspaceHandle *hd = wl_resource_get_user_data(res);
    if (hd == NULL || hd->removed) return;
    workspace_queue(WORKSPACE_ACT_ACTIVATE, hd->seq, NULL);
}

static void workspace_handle_deactivate(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WorkspaceHandle *hd = wl_resource_get_user_data(res);
    if (hd == NULL || hd->removed) return;
    workspace_queue(WORKSPACE_ACT_DEACTIVATE, hd->seq, NULL);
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
    workspace_queue(WORKSPACE_ACT_REMOVE, hd->seq, NULL);
}

static const struct ext_workspace_handle_v1_interface workspace_handle_impl = {
    .destroy = workspace_handle_destroy_req,
    .activate = workspace_handle_activate,
    .deactivate = workspace_handle_deactivate,
    .assign = workspace_handle_assign,
    .remove = workspace_handle_remove_req,
};

static void workspace_group_create(struct wl_client *client, struct wl_resource *res,
                            const char *workspace) {
    (void)client; (void)res;
    workspace_queue(WORKSPACE_ACT_CREATE, 0, workspace != NULL ? workspace : "");
}

static void workspace_group_destroy_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    wl_resource_destroy(res);
}

static const struct ext_workspace_group_handle_v1_interface workspace_group_impl = {
    .create_workspace = workspace_group_create,
    .destroy = workspace_group_destroy_req,
};

/* --- commit processing --- */

static void workspace_remove_item_at(int idx) {
    if (idx < 0 || idx >= g_workspace.count || g_workspace.count <= 1) return;
    uint32_t seq = g_workspace.items[idx].seq;
    uint32_t desktop = g_workspace.items[idx].desktop;
    int was_active = (g_workspace.active_mask & (1u << desktop)) != 0;
    workspace_notify_removed(seq);
    for (int i = idx; i + 1 < g_workspace.count; i++) g_workspace.items[i] = g_workspace.items[i + 1];
    g_workspace.count--;
    g_workspace.active_mask &= ~(1u << desktop);
    g_workspace.urgent_mask &= ~(1u << desktop);
    if (was_active) {
        if (g_workspace.count > 0) {
            uint32_t nd = g_workspace.items[0].desktop;
            g_workspace.active_mask = 1u << nd;
            workspace_emit_activate(nd);
        }
    }
}

static void workspace_apply_create(const char *name) {
    if (g_workspace.count >= WORKSPACE_MAX) return;
    WorkspaceModelItem *it = &g_workspace.items[g_workspace.count];
    memset(it, 0, sizeof *it);
    it->seq = g_workspace.next_seq++;
    it->desktop = g_workspace.next_desktop++;
    if (g_workspace.next_desktop >= 32u) g_workspace.next_desktop = 32u;
    it->dynamic = 1;
    snprintf(it->id, sizeof it->id, "ws-%u", it->seq);
    if (name != NULL && name[0] != 0) snprintf(it->name, sizeof it->name, "%s", name);
    else snprintf(it->name, sizeof it->name, "%u", (unsigned)(g_workspace.count + 1));
    g_workspace.count++;
    WorkspaceManager *m;
    wl_list_for_each(m, &g_workspace.managers, link) {
        if (workspace_manager_find_handle(m, it->seq) == NULL) workspace_handle_create(m, it->seq, 1);
    }
}

static void workspace_apply_actions(void) {
    for (int i = 0; i < g_workspace.action_count; i++) {
        WorkspaceAction *a = &g_workspace.actions[i];
        int idx = workspace_item_index(a->seq);
        if (a->kind == WORKSPACE_ACT_ACTIVATE) {
            if (idx < 0) continue;
            uint32_t d = g_workspace.items[idx].desktop;
            if (d >= 32u) continue;
            g_workspace.active_mask = 1u << d;
            workspace_emit_activate(d);
        } else if (a->kind == WORKSPACE_ACT_DEACTIVATE) {
            if (idx < 0) continue;
            uint32_t d = g_workspace.items[idx].desktop;
            if (d >= 32u) continue;
            uint32_t bit = 1u << d;
            /* instantWM always views at least one tag. */
            if ((g_workspace.active_mask & bit) && (g_workspace.active_mask & ~bit) != 0) {
                g_workspace.active_mask &= ~bit;
            }
        } else if (a->kind == WORKSPACE_ACT_CREATE) {
            workspace_apply_create(a->name);
        } else if (a->kind == WORKSPACE_ACT_REMOVE) {
            if (idx >= 0) workspace_remove_item_at(idx);
        }
    }
    g_workspace.action_count = 0;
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
    workspace_broadcast_done();
}

static void workspace_manager_commit(struct wl_client *client, struct wl_resource *res) {
    (void)client; (void)res;
    workspace_apply_actions();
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
    for (int i = 0; i < g_workspace.count; i++) {
        workspace_handle_create(m, g_workspace.items[i].seq, 1);
    }
    ext_workspace_manager_v1_send_done(res);
}

/* --- host API --- */

void workspace_register(WmwlHost *h) {
    memset(&g_workspace, 0, sizeof g_workspace);
    wl_list_init(&g_workspace.managers);
    g_workspace.host = h;
    g_workspace.ready = 1;
    g_workspace.next_seq = 1;
    g_workspace.next_desktop = WM_WORKSPACES_DEFAULT;
    g_workspace.active_mask = 1u;
    for (uint32_t i = 0; i < WM_WORKSPACES_DEFAULT; i++) {
        WorkspaceModelItem *it = &g_workspace.items[g_workspace.count++];
        memset(it, 0, sizeof *it);
        it->seq = g_workspace.next_seq++;
        it->desktop = i;
        snprintf(it->id, sizeof it->id, "tag-%u", (unsigned)(i + 1u));
        snprintf(it->name, sizeof it->name, "%u", (unsigned)(i + 1u));
    }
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
    g_workspace.count = 0;
    g_workspace.action_count = 0;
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
    return (uint32_t)g_workspace.count;
}

uint32_t wmwl_workspaces_state(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_workspace.ready) return 0u;
    return g_workspace.active_mask;
}

static void workspace_sync_model(uint32_t count, uint32_t active_mask, uint32_t urgent_mask) {
    /* Drop workspaces whose desktop is outside the new tag range. */
    for (int i = g_workspace.count - 1; i >= 0; i--) {
        if (g_workspace.items[i].desktop < count) continue;
        if (g_workspace.count <= 1) continue;
        uint32_t seq = g_workspace.items[i].seq;
        workspace_notify_removed(seq);
        for (int j = i; j + 1 < g_workspace.count; j++) g_workspace.items[j] = g_workspace.items[j + 1];
        g_workspace.count--;
    }
    /* Ensure one base workspace exists for every tag index 0..count-1. */
    for (uint32_t d = 0; d < count; d++) {
        int found = 0;
        for (int i = 0; i < g_workspace.count; i++) {
            if (g_workspace.items[i].desktop == d) { found = 1; break; }
        }
        if (found) continue;
        if (g_workspace.count >= WORKSPACE_MAX) break;
        WorkspaceModelItem *it = &g_workspace.items[g_workspace.count];
        memset(it, 0, sizeof *it);
        it->seq = g_workspace.next_seq++;
        it->desktop = d;
        snprintf(it->id, sizeof it->id, "tag-%u", (unsigned)(d + 1u));
        snprintf(it->name, sizeof it->name, "%u", (unsigned)(d + 1u));
        g_workspace.count++;
        uint32_t seq = it->seq;
        WorkspaceManager *m;
        wl_list_for_each(m, &g_workspace.managers, link) {
            if (workspace_manager_find_handle(m, seq) == NULL) workspace_handle_create(m, seq, 1);
        }
    }
    /* Sort by desktop so coordinates follow tag order. */
    for (int i = 1; i < g_workspace.count; i++) {
        WorkspaceModelItem key = g_workspace.items[i];
        int j = i - 1;
        while (j >= 0 && g_workspace.items[j].desktop > key.desktop) {
            g_workspace.items[j + 1] = g_workspace.items[j];
            j--;
        }
        g_workspace.items[j + 1] = key;
    }
    g_workspace.active_mask = active_mask;
    g_workspace.urgent_mask = urgent_mask;
    WorkspaceManager *m;
    wl_list_for_each(m, &g_workspace.managers, link) {
        WorkspaceHandle *hd;
        wl_list_for_each(hd, &m->handles, link) {
            if (hd->removed) continue;
            int idx = workspace_item_index(hd->seq);
            if (idx >= 0) workspace_handle_send_props(hd, idx, 0);
        }
    }
    workspace_broadcast_done();
}

int32_t wmwl_workspaces_sync(uint64_t handle, uint32_t count,
                             uint32_t active_mask, uint32_t urgent_mask) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_workspace.ready || count == 0u || count > 21u) return 0;
    uint32_t mask = (1u << count) - 1u;
    active_mask &= mask;
    urgent_mask &= mask;
    if (active_mask == 0u) active_mask = 1u;
    workspace_sync_model(count, active_mask, urgent_mask);
    return 1;
}

int32_t wmwl_workspace_set_name(uint64_t handle, uint32_t index,
                                const uint8_t *name, size_t name_len) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || !g_workspace.ready || name == NULL || index >= (uint32_t)g_workspace.count) return 0;
    char buf[WORKSPACE_NAME_MAX];
    size_t n = name_len < sizeof buf - 1u ? name_len : sizeof buf - 1u;
    if (n > 0) memcpy(buf, name, n);
    buf[n] = 0;
    /* Reject an embedded NUL early (text argument is NUL-terminated). */
    for (size_t i = 0; i < n; i++) if (buf[i] == 0) { n = i; break; }
    buf[n] = 0;
    WorkspaceModelItem *it = &g_workspace.items[index];
    snprintf(it->name, sizeof it->name, "%s", buf);
    uint32_t seq = it->seq;
    WorkspaceManager *m;
    wl_list_for_each(m, &g_workspace.managers, link) {
        WorkspaceHandle *hd = workspace_manager_find_handle(m, seq);
        if (hd != NULL && !hd->removed && hd->resource != NULL) {
            ext_workspace_handle_v1_send_name(hd->resource, it->name);
        }
    }
    workspace_broadcast_done();
    return 1;
}

void protocols_extra_teardown(WmwlHost *h) {
    workspace_teardown(h);
    toplevel_icon_teardown(h);
    transient_seat_teardown(h);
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
