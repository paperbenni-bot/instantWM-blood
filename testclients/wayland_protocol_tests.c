/*
 * wayland_protocol_tests.c - in-process client roundtrips for the extra
 * protocols (ext-workspace-v1, xdg-toplevel-icon-v1, ext-transient-seat-v1).
 *
 * Headless-safe, mirroring the style of wayland_tests.c: each hook opens a
 * libwayland client against this host's own socket, drives the protocol and
 * returns 1 on success, 0 on failure, -1 when the host has no socket.
 */

#define _GNU_SOURCE
#include "../instantwm/wayland_protocols_extra.h"

#include "../instantwm/protocols/ext-workspace-v1-client-protocol.h"
#include "../instantwm/protocols/ext-transient-seat-v1-client-protocol.h"
#include "../instantwm/protocols/xdg-toplevel-icon-v1-client-protocol.h"

#define PT_MAX_GLOBALS 128
#define PT_MAX_REMOVED 32
#define PT_MAX_WS 64

typedef struct PTClient {
    WmwlHost *host;
    struct wl_display *display;
    struct wl_registry *registry;
    int globals;
    struct {
        char iface[80];
        uint32_t name;
        uint32_t version;
    } seen[PT_MAX_GLOBALS];
    uint32_t seats[16];
    int seat_count;
    uint32_t removed[PT_MAX_REMOVED];
    int removed_count;
} PTClient;

static void pt_registry_global(void *data, struct wl_registry *reg, uint32_t name,
                               const char *iface, uint32_t version) {
    (void)reg;
    PTClient *c = data;
    if (c->globals < PT_MAX_GLOBALS) {
        snprintf(c->seen[c->globals].iface, sizeof c->seen[0].iface, "%s", iface);
        c->seen[c->globals].name = name;
        c->seen[c->globals].version = version;
        c->globals++;
    }
    if (iface != NULL && strcmp(iface, wl_seat_interface.name) == 0 && c->seat_count < 16) {
        c->seats[c->seat_count++] = name;
    }
}

static void pt_registry_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)reg;
    PTClient *c = data;
    if (c->removed_count < PT_MAX_REMOVED) c->removed[c->removed_count++] = name;
}

static const struct wl_registry_listener pt_registry_listener = {
    .global = pt_registry_global,
    .global_remove = pt_registry_remove,
};

static int pt_pump(PTClient *c, int rounds) {
    WmwlHost *h = c->host;
    for (int i = 0; i < rounds; i++) {
        wl_display_flush(c->display);
        wl_event_loop_dispatch(h->loop, 0);
        toplevel_icon_sync(h);
        wl_display_flush_clients(h->display);
        if (wl_display_dispatch_pending(c->display) < 0) return 0;
        if (wl_display_prepare_read(c->display) == 0) {
            struct pollfd p = { wl_display_get_fd(c->display), POLLIN, 0 };
            if (poll(&p, 1, 0) > 0) {
                wl_display_read_events(c->display);
                if (wl_display_dispatch_pending(c->display) < 0) return 0;
            } else {
                wl_display_cancel_read(c->display);
            }
        }
    }
    return 1;
}

static PTClient *pt_open(WmwlHost *h) {
    if (h == NULL || h->socket[0] == 0) return NULL;
    PTClient *c = calloc(1, sizeof *c);
    if (c == NULL) return NULL;
    c->host = h;
    c->display = wl_display_connect(h->socket);
    if (c->display == NULL) { free(c); return NULL; }
    c->registry = wl_display_get_registry(c->display);
    wl_registry_add_listener(c->registry, &pt_registry_listener, c);
    pt_pump(c, 6);
    return c;
}

static void pt_close(PTClient *c) {
    if (c == NULL) return;
    if (c->display != NULL) {
        wl_display_flush(c->display);
        wl_display_disconnect(c->display);
    }
    free(c);
}

static uint32_t pt_global_name(const PTClient *c, const char *iface) {
    for (int i = 0; i < c->globals; i++) {
        if (strcmp(c->seen[i].iface, iface) == 0) return c->seen[i].name;
    }
    return 0;
}

static int pt_has_removed(const PTClient *c, uint32_t name) {
    for (int i = 0; i < c->removed_count; i++) {
        if (c->removed[i] == name) return 1;
    }
    return 0;
}

/* --- protocol globals --- */

int32_t wmwl_test_protocol_globals(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    PTClient *c = pt_open(h);
    if (c == NULL) return 0;
    int32_t mask = 0;
    if (pt_global_name(c, "ext_workspace_manager_v1") != 0) mask |= 1;
    if (pt_global_name(c, "ext_transient_seat_manager_v1") != 0) mask |= 2;
    if (pt_global_name(c, "xdg_toplevel_icon_manager_v1") != 0) mask |= 4;
    pt_close(c);
    return mask;
}

/* ------------------------------------------------------------------------- */
/* ext-workspace-v1                                                           */
/* ------------------------------------------------------------------------- */

typedef struct Tws Tws;

typedef struct TwsWs {
    Tws *owner;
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
} TwsWs;

struct Tws {
    PTClient *c;
    struct ext_workspace_manager_v1 *manager;
    struct ext_workspace_group_handle_v1 *group;
    uint32_t group_caps;
    int output_enters;
    int groups;
    int workspaces;
    int done;
    int finished;
    TwsWs ws[PT_MAX_WS];
    int ws_count;
};

static TwsWs *tws_find_ws(Tws *t, struct ext_workspace_handle_v1 *proxy) {
    for (int i = 0; i < t->ws_count; i++) {
        if (t->ws[i].proxy == proxy) return &t->ws[i];
    }
    return NULL;
}

static void tws_ws_id(void *data, struct ext_workspace_handle_v1 *w, const char *id) {
    (void)w;
    TwsWs *ws = data;
    if (id != NULL) snprintf(ws->id, sizeof ws->id, "%s", id);
}
static void tws_ws_name(void *data, struct ext_workspace_handle_v1 *w, const char *name) {
    (void)w;
    TwsWs *ws = data;
    if (name != NULL) snprintf(ws->name, sizeof ws->name, "%s", name);
}
static void tws_ws_coordinates(void *data, struct ext_workspace_handle_v1 *w, struct wl_array *coords) {
    (void)w;
    TwsWs *ws = data;
    if (coords != NULL && coords->size >= sizeof(uint32_t)) {
        uint32_t *v = coords->data;
        ws->coord = v[0];
        ws->have_coord = 1;
    }
}
static void tws_ws_state(void *data, struct ext_workspace_handle_v1 *w, uint32_t state) {
    (void)w;
    TwsWs *ws = data;
    ws->state = state;
    ws->state_events++;
}
static void tws_ws_caps(void *data, struct ext_workspace_handle_v1 *w, uint32_t caps) {
    (void)w;
    ((TwsWs *)data)->caps = caps;
}
static void tws_ws_removed(void *data, struct ext_workspace_handle_v1 *w) {
    (void)w;
    ((TwsWs *)data)->removed = 1;
}

static const struct ext_workspace_handle_v1_listener tws_ws_listener = {
    .id = tws_ws_id,
    .name = tws_ws_name,
    .coordinates = tws_ws_coordinates,
    .state = tws_ws_state,
    .capabilities = tws_ws_caps,
    .removed = tws_ws_removed,
};

static void tws_group_caps(void *data, struct ext_workspace_group_handle_v1 *g, uint32_t caps) {
    (void)g;
    ((Tws *)data)->group_caps = caps;
}
static void tws_group_output_enter(void *data, struct ext_workspace_group_handle_v1 *g, struct wl_output *out) {
    (void)g; (void)out;
    ((Tws *)data)->output_enters++;
}
static void tws_group_output_leave(void *data, struct ext_workspace_group_handle_v1 *g, struct wl_output *out) {
    (void)data; (void)g; (void)out;
}
static void tws_group_workspace_enter(void *data, struct ext_workspace_group_handle_v1 *g,
                                      struct ext_workspace_handle_v1 *w) {
    (void)g;
    Tws *t = data;
    TwsWs *ws = tws_find_ws(t, w);
    if (ws != NULL) ws->entered = 1;
}
static void tws_group_workspace_leave(void *data, struct ext_workspace_group_handle_v1 *g,
                                      struct ext_workspace_handle_v1 *w) {
    (void)g;
    Tws *t = data;
    TwsWs *ws = tws_find_ws(t, w);
    if (ws != NULL) ws->leaves++;
}
static void tws_group_removed(void *data, struct ext_workspace_group_handle_v1 *g) {
    (void)data; (void)g;
}

static const struct ext_workspace_group_handle_v1_listener tws_group_listener = {
    .capabilities = tws_group_caps,
    .output_enter = tws_group_output_enter,
    .output_leave = tws_group_output_leave,
    .workspace_enter = tws_group_workspace_enter,
    .workspace_leave = tws_group_workspace_leave,
    .removed = tws_group_removed,
};

static void tws_manager_group(void *data, struct ext_workspace_manager_v1 *m,
                              struct ext_workspace_group_handle_v1 *g) {
    (void)m;
    Tws *t = data;
    t->groups++;
    t->group = g;
    ext_workspace_group_handle_v1_add_listener(g, &tws_group_listener, t);
}
static void tws_manager_workspace(void *data, struct ext_workspace_manager_v1 *m,
                                  struct ext_workspace_handle_v1 *w) {
    (void)m;
    Tws *t = data;
    t->workspaces++;
    if (t->ws_count >= PT_MAX_WS) return;
    TwsWs *ws = &t->ws[t->ws_count++];
    memset(ws, 0, sizeof *ws);
    ws->owner = t;
    ws->proxy = w;
    ext_workspace_handle_v1_add_listener(w, &tws_ws_listener, ws);
}
static void tws_manager_done(void *data, struct ext_workspace_manager_v1 *m) {
    (void)m;
    ((Tws *)data)->done++;
}
static void tws_manager_finished(void *data, struct ext_workspace_manager_v1 *m) {
    (void)m;
    ((Tws *)data)->finished++;
}

static const struct ext_workspace_manager_v1_listener tws_manager_listener = {
    .workspace_group = tws_manager_group,
    .workspace = tws_manager_workspace,
    .done = tws_manager_done,
    .finished = tws_manager_finished,
};

static int tws_find_live(Tws *t, const char *name) {
    for (int i = 0; i < t->ws_count; i++) {
        if (!t->ws[i].removed && strcmp(t->ws[i].name, name) == 0) return i;
    }
    return -1;
}

static int tws_drain_activate_event(WmwlHost *h, uint32_t *desktop_out) {
    WmwlEvent ev;
    while (pop_event(h, &ev)) {
        if (ev.kind == WM_EVENT_CLIENT_MESSAGE
            && ev.data[0] == (int64_t)WM_CLIENT_MSG_WORKSPACE_ACTIVATE) {
            if (desktop_out != NULL) *desktop_out = (uint32_t)ev.data[1];
            return 1;
        }
    }
    return 0;
}

int32_t wmwl_test_workspace(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    PTClient *c = pt_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    Tws t;
    memset(&t, 0, sizeof t);
    t.c = c;
    struct wl_output *output = NULL;
    uint32_t mgr_name = pt_global_name(c, "ext_workspace_manager_v1");
    uint32_t out_name = pt_global_name(c, "wl_output");
    if (mgr_name == 0 || out_name == 0) goto out;
    output = wl_registry_bind(c->registry, out_name, &wl_output_interface, 2);
    t.manager = wl_registry_bind(c->registry, mgr_name, &ext_workspace_manager_v1_interface, 1);
    if (output == NULL || t.manager == NULL) goto out;
    ext_workspace_manager_v1_add_listener(t.manager, &tws_manager_listener, &t);
    if (!pt_pump(c, 10)) goto out;
    if (t.groups != 1 || t.group == NULL) goto out;
    if ((t.group_caps & EXT_WORKSPACE_GROUP_HANDLE_V1_GROUP_CAPABILITIES_CREATE_WORKSPACE) == 0u) goto out;
    if (t.output_enters < 1) goto out;
    if (t.ws_count != 20 || t.workspaces != 20) goto out;
    if (t.done < 1) goto out;
    for (int i = 0; i < 20; i++) {
        TwsWs *ws = &t.ws[i];
        char want[16];
        snprintf(want, sizeof want, "%d", i + 1);
        if (strcmp(ws->name, want) != 0) goto out;
        if (ws->id[0] == 0) goto out;
        if (!ws->have_coord || ws->coord != (uint32_t)i) goto out;
        if (!ws->entered) goto out;
        if ((ws->caps & EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_ACTIVATE) == 0u) goto out;
        if ((ws->caps & EXT_WORKSPACE_HANDLE_V1_WORKSPACE_CAPABILITIES_REMOVE) == 0u) goto out;
        uint32_t want_state = i == 0 ? EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE : 0u;
        if (ws->state != want_state) goto out;
    }
    if (wmwl_workspaces_count(handle) != 20u || wmwl_workspaces_state(handle) != 1u) goto out;

    /* Activate workspace 3 (index 2) + commit: WM gets a desktop-switch event. */
    int idx2 = tws_find_live(&t, "3");
    if (idx2 < 0) goto out;
    tws_drain_activate_event(h, NULL);
    ext_workspace_handle_v1_activate(t.ws[idx2].proxy);
    ext_workspace_manager_v1_commit(t.manager);
    if (!pt_pump(c, 8)) goto out;
    if (t.ws[idx2].state != EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) goto out;
    if (t.ws[0].state != 0u) goto out;
    if (wmwl_workspaces_state(handle) != (1u << 2)) goto out;
    uint32_t desktop = 99u;
    if (!tws_drain_activate_event(h, &desktop) || desktop != 2u) goto out;

    /* Deactivating the only active workspace is ignored (WM always views one). */
    ext_workspace_handle_v1_deactivate(t.ws[idx2].proxy);
    ext_workspace_manager_v1_commit(t.manager);
    if (!pt_pump(c, 8)) goto out;
    if (t.ws[idx2].state != EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) goto out;
    tws_drain_activate_event(h, NULL);

    /* create_workspace("work") appends a workspace in the same group. */
    ext_workspace_group_handle_v1_create_workspace(t.group, "work");
    ext_workspace_manager_v1_commit(t.manager);
    if (!pt_pump(c, 10)) goto out;
    int work = tws_find_live(&t, "work");
    if (work < 0) goto out;
    if (wmwl_workspaces_count(handle) != 21u) goto out;
    if (!t.ws[work].entered) goto out;
    if (!t.ws[work].have_coord || t.ws[work].coord != 20u) goto out;
    if (t.ws[work].state & EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) goto out;

    /* remove the dynamic workspace: leave + removed, count back to 20. */
    ext_workspace_handle_v1_remove(t.ws[work].proxy);
    ext_workspace_manager_v1_commit(t.manager);
    if (!pt_pump(c, 10)) goto out;
    if (!t.ws[work].removed || t.ws[work].leaves < 1) goto out;
    if (wmwl_workspaces_count(handle) != 20u) goto out;

    /* Host-side sync from WM tag state: shrink to 9 tags, activate tag 2,
     * mark tag 4 urgent. */
    if (wmwl_workspaces_sync(handle, 9u, 1u << 1, 1u << 3) != 1) goto out;
    if (!pt_pump(c, 10)) goto out;
    if (wmwl_workspaces_count(handle) != 9u || wmwl_workspaces_state(handle) != (1u << 1)) goto out;
    int idx1 = -1, idx3 = -1, removed_seen = 0;
    for (int i = 0; i < t.ws_count; i++) {
        if (t.ws[i].removed) { removed_seen++; continue; }
        if (strcmp(t.ws[i].name, "2") == 0) idx1 = i;
        if (strcmp(t.ws[i].name, "4") == 0) idx3 = i;
    }
    if (removed_seen < 11) goto out;
    if (idx1 < 0 || idx3 < 0) goto out;
    if (t.ws[idx1].state != EXT_WORKSPACE_HANDLE_V1_STATE_ACTIVE) goto out;
    if (t.ws[idx3].state != EXT_WORKSPACE_HANDLE_V1_STATE_URGENT) goto out;

    /* Renaming through the host API reaches the protocol client. */
    if (wmwl_workspace_set_name(handle, 1u, (const uint8_t *)"dev", 3u) != 1) goto out;
    if (!pt_pump(c, 8)) goto out;
    int renamed = -1;
    for (int i = 0; i < t.ws_count; i++) {
        if (!t.ws[i].removed && strcmp(t.ws[i].name, "dev") == 0) { renamed = i; break; }
    }
    if (renamed < 0) goto out;

    /* stop -> finished (manager object destroyed by the server). */
    ext_workspace_manager_v1_stop(t.manager);
    t.manager = NULL;
    if (!pt_pump(c, 8)) goto out;
    if (t.finished != 1) goto out;
    rc = 1;

out:
    if (t.manager != NULL) {
        /* Manager has no destroy request; disconnecting cleans it up. */
    }
    if (output != NULL) wl_output_destroy(output);
    pt_close(c);
    return rc;
}

/* Query one adapter-visible workspace name (by 1-D coordinate index) through
 * a fresh ext-workspace client: proves the WM runtime's synced name reached
 * the protocol model and is sent to bound clients. */
int32_t wmwl_test_workspace_name(uint64_t handle, uint32_t index,
                                 uint8_t *out, size_t cap) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    PTClient *c = pt_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    Tws t;
    memset(&t, 0, sizeof t);
    t.c = c;
    uint32_t mgr_name = pt_global_name(c, "ext_workspace_manager_v1");
    if (mgr_name == 0) goto out;
    t.manager = wl_registry_bind(c->registry, mgr_name, &ext_workspace_manager_v1_interface, 1);
    if (t.manager == NULL) goto out;
    ext_workspace_manager_v1_add_listener(t.manager, &tws_manager_listener, &t);
    if (!pt_pump(c, 10)) goto out;
    if (t.done < 1) goto out;
    for (int i = 0; i < t.ws_count; i++) {
        if (t.ws[i].removed || !t.ws[i].have_coord) continue;
        if (t.ws[i].coord != index) continue;
        if (out != NULL && cap > 0) {
            size_t len = strlen(t.ws[i].name);
            if (len >= cap) len = cap - 1u;
            memcpy(out, t.ws[i].name, len);
            out[len] = 0;
        }
        rc = 1;
        break;
    }
    if (t.manager != NULL) ext_workspace_manager_v1_stop(t.manager);
    pt_pump(c, 2);
out:
    pt_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* xdg-toplevel-icon-v1                                                       */
/* ------------------------------------------------------------------------- */

typedef struct Ticon {
    int sizes[8];
    int size_count;
    int done;
} Ticon;

static void ti_manager_size(void *data, struct xdg_toplevel_icon_manager_v1 *m, int32_t size) {
    (void)m;
    Ticon *t = data;
    if (t->size_count < 8) t->sizes[t->size_count++] = (int)size;
}
static void ti_manager_done(void *data, struct xdg_toplevel_icon_manager_v1 *m) {
    (void)m;
    ((Ticon *)data)->done = 1;
}
static const struct xdg_toplevel_icon_manager_v1_listener ti_manager_listener = {
    .icon_size = ti_manager_size,
    .done = ti_manager_done,
};

typedef struct Txdg {
    int configured;
    uint32_t serial;
} Txdg;

static void tx_surface_configure(void *data, struct xdg_surface *xs, uint32_t serial) {
    Txdg *x = data;
    x->serial = serial;
    x->configured = 1;
    xdg_surface_ack_configure(xs, serial);
}
static const struct xdg_surface_listener tx_surface_listener = {
    .configure = tx_surface_configure,
};
static void tx_toplevel_configure(void *data, struct xdg_toplevel *tl, int32_t w, int32_t h,
                                  struct wl_array *states) {
    (void)data; (void)tl; (void)w; (void)h; (void)states;
}
static void tx_toplevel_close(void *data, struct xdg_toplevel *tl) { (void)data; (void)tl; }
static const struct xdg_toplevel_listener tx_toplevel_listener = {
    .configure = tx_toplevel_configure,
    .close = tx_toplevel_close,
};

int32_t wmwl_test_toplevel_icon(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    PTClient *c = pt_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    uint32_t comp_name = pt_global_name(c, "wl_compositor");
    uint32_t shm_name = pt_global_name(c, "wl_shm");
    uint32_t xdg_name = pt_global_name(c, "xdg_wm_base");
    uint32_t icon_name = pt_global_name(c, "xdg_toplevel_icon_manager_v1");
    struct wl_compositor *comp = NULL;
    struct wl_shm *shm = NULL;
    struct xdg_wm_base *xdg = NULL;
    struct xdg_toplevel_icon_manager_v1 *mgr = NULL;
    struct wl_surface *surf = NULL;
    struct xdg_surface *xs = NULL;
    struct xdg_toplevel *tl = NULL;
    struct wl_buffer *buf = NULL;
    struct wl_buffer *buf2 = NULL;
    uint8_t *pixels = NULL;
    uint8_t *pixels2 = NULL;
    if (comp_name == 0 || shm_name == 0 || xdg_name == 0 || icon_name == 0) goto out;
    comp = wl_registry_bind(c->registry, comp_name, &wl_compositor_interface, 4);
    shm = wl_registry_bind(c->registry, shm_name, &wl_shm_interface, 1);
    xdg = wl_registry_bind(c->registry, xdg_name, &xdg_wm_base_interface, 2);
    if (comp == NULL || shm == NULL || xdg == NULL) goto out;

    surf = wl_compositor_create_surface(comp);
    xs = xdg_wm_base_get_xdg_surface(xdg, surf);
    tl = xdg_surface_get_toplevel(xs);
    Txdg xda;
    memset(&xda, 0, sizeof xda);
    xdg_surface_add_listener(xs, &tx_surface_listener, &xda);
    xdg_toplevel_add_listener(tl, &tx_toplevel_listener, &xda);
    wl_surface_commit(surf);
    if (!pt_pump(c, 8)) goto out;
    uint32_t win = 0;
    WmwlEvent ev;
    while (pop_event(h, &ev)) {
        if (ev.kind == WM_EVENT_MAP_REQUEST) { win = ev.win; break; }
    }
    if (win == 0) goto out;

    mgr = wl_registry_bind(c->registry, icon_name, &xdg_toplevel_icon_manager_v1_interface, 1);
    if (mgr == NULL) goto out;
    Ticon ti;
    memset(&ti, 0, sizeof ti);
    xdg_toplevel_icon_manager_v1_add_listener(mgr, &ti_manager_listener, &ti);
    if (!pt_pump(c, 8)) goto out;
    if (!ti.done) goto out;
    int have16 = 0, have32 = 0;
    for (int i = 0; i < ti.size_count; i++) {
        if (ti.sizes[i] == 16) have16 = 1;
        if (ti.sizes[i] == 32) have32 = 1;
    }
    if (!have16 || !have32) goto out;

    uint8_t name_buf[64];
    memset(name_buf, 0, sizeof name_buf);
    if (wmwl_toplevel_icon_name(handle, win, name_buf, sizeof name_buf) >= 0) goto out;

    /* Build a 16x16 RGBA-ish icon: test pattern in shm ARGB8888 (B,G,R,A). */
    {
        int32_t dim = 16;
        size_t stride = (size_t)dim * 4u;
        size_t size = stride * (size_t)dim;
        int fd = memfd_create("instantwm-icon", MFD_CLOEXEC);
        if (fd < 0) goto out;
        if (ftruncate(fd, (off_t)size) != 0) { close(fd); goto out; }
        pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (pixels == MAP_FAILED) { pixels = NULL; close(fd); goto out; }
        for (int y = 0; y < dim; y++) {
            for (int x = 0; x < dim; x++) {
                uint8_t *p = pixels + (size_t)y * stride + (size_t)x * 4u;
                p[0] = 0x10u; /* B */
                p[1] = 0x20u; /* G */
                p[2] = 0x30u; /* R */
                p[3] = 0xFFu; /* A */
            }
        }
        struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
        buf = wl_shm_pool_create_buffer(pool, 0, dim, dim, (int32_t)stride, WL_SHM_FORMAT_ARGB8888);
        wl_shm_pool_destroy(pool);
        close(fd);
        if (buf == NULL) goto out;
    }

    struct xdg_toplevel_icon_v1 *icon = xdg_toplevel_icon_manager_v1_create_icon(mgr);
    if (icon == NULL) goto out;
    xdg_toplevel_icon_v1_set_name(icon, "test.icon");
    xdg_toplevel_icon_v1_add_buffer(icon, buf, 1);
    xdg_toplevel_icon_manager_v1_set_icon(mgr, tl, icon);
    /* Pending only: applied on the next wl_surface.commit. */
    if (wmwl_toplevel_icon_name(handle, win, name_buf, sizeof name_buf) >= 0) goto out;
    wl_surface_commit(surf);
    if (!pt_pump(c, 8)) goto out;
    int32_t n = wmwl_toplevel_icon_name(handle, win, name_buf, sizeof name_buf);
    if (n < 0 || strcmp((const char *)name_buf, "test.icon") != 0) goto out;
    int32_t sz[3] = { 0, 0, 0 };
    if (wmwl_toplevel_icon_size(handle, win, sz, 3) != 1) goto out;
    if (sz[0] != 16 || sz[1] != 16 || sz[2] != 1) goto out;
    uint8_t icon_px[16 * 16 * 4];
    int32_t got = wmwl_toplevel_icon_pixels(handle, win, icon_px, sizeof icon_px);
    if (got != (int32_t)sizeof icon_px) goto out;
    if (icon_px[0] != 0x30u || icon_px[1] != 0x20u || icon_px[2] != 0x10u || icon_px[3] != 0xFFu) goto out;

    /* Destroying the icon object keeps it applied; only "icon" owns buffer
     * lifetime, so the buffer can be destroyed after the icon object. */
    xdg_toplevel_icon_v1_destroy(icon);
    if (!pt_pump(c, 4)) goto out;
    if (wmwl_toplevel_icon_name(handle, win, name_buf, sizeof name_buf) < 0) goto out;
    if (strcmp((const char *)name_buf, "test.icon") != 0) goto out;
    wl_buffer_destroy(buf);
    buf = NULL;
    if (!pt_pump(c, 4)) goto out;

    /* Clearing with a null icon is also double-buffered. */
    xdg_toplevel_icon_manager_v1_set_icon(mgr, tl, NULL);
    if (wmwl_toplevel_icon_name(handle, win, name_buf, sizeof name_buf) < 0) goto out;
    wl_surface_commit(surf);
    if (!pt_pump(c, 8)) goto out;
    if (wmwl_toplevel_icon_name(handle, win, name_buf, sizeof name_buf) >= 0) goto out;

    /* Buffer-only icon at scale 1, 8x8. */
    {
        int32_t dim = 8;
        size_t stride = (size_t)dim * 4u;
        size_t size = stride * (size_t)dim;
        int fd = memfd_create("instantwm-icon2", MFD_CLOEXEC);
        if (fd < 0) goto out;
        if (ftruncate(fd, (off_t)size) != 0) { close(fd); goto out; }
        pixels2 = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (pixels2 == MAP_FAILED) { pixels2 = NULL; close(fd); goto out; }
        for (size_t i = 0; i < size; i += 4) {
            pixels2[i] = 0x01u;
            pixels2[i + 1] = 0x02u;
            pixels2[i + 2] = 0x03u;
            pixels2[i + 3] = 0xFFu;
        }
        struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)size);
        buf2 = wl_shm_pool_create_buffer(pool, 0, dim, dim, (int32_t)stride, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
        close(fd);
        if (buf2 == NULL) goto out;
    }
    struct xdg_toplevel_icon_v1 *icon2 = xdg_toplevel_icon_manager_v1_create_icon(mgr);
    if (icon2 == NULL) goto out;
    xdg_toplevel_icon_v1_add_buffer(icon2, buf2, 1);
    xdg_toplevel_icon_manager_v1_set_icon(mgr, tl, icon2);
    wl_surface_commit(surf);
    if (!pt_pump(c, 8)) goto out;
    if (wmwl_toplevel_icon_name(handle, win, name_buf, sizeof name_buf) >= 0) goto out;
    sz[0] = sz[1] = sz[2] = 0;
    if (wmwl_toplevel_icon_size(handle, win, sz, 3) != 1) goto out;
    if (sz[0] != 8 || sz[1] != 8 || sz[2] != 1) goto out;
    uint8_t icon_px2[8 * 8 * 4];
    got = wmwl_toplevel_icon_pixels(handle, win, icon_px2, sizeof icon_px2);
    if (got != (int32_t)sizeof icon_px2) goto out;
    if (icon_px2[0] != 0x03u || icon_px2[2] != 0x01u || icon_px2[3] != 0xFFu) goto out;
    xdg_toplevel_icon_v1_destroy(icon2);
    wl_buffer_destroy(buf2);
    buf2 = NULL;
    xdg_toplevel_icon_manager_v1_destroy(mgr);
    mgr = NULL;
    if (!pt_pump(c, 4)) goto out;
    rc = 1;

out:
    if (pixels != NULL) munmap(pixels, 16u * 16u * 4u);
    if (pixels2 != NULL) munmap(pixels2, 8u * 8u * 4u);
    if (buf != NULL) wl_buffer_destroy(buf);
    if (buf2 != NULL) wl_buffer_destroy(buf2);
    if (tl != NULL) xdg_toplevel_destroy(tl);
    if (xs != NULL) xdg_surface_destroy(xs);
    if (surf != NULL) wl_surface_destroy(surf);
    if (mgr != NULL) xdg_toplevel_icon_manager_v1_destroy(mgr);
    if (xdg != NULL) xdg_wm_base_destroy(xdg);
    if (shm != NULL) wl_shm_destroy(shm);
    if (comp != NULL) wl_compositor_destroy(comp);
    pt_close(c);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Live toplevel-icon window for bar/title display tests                     */
/* ------------------------------------------------------------------------- */

typedef struct TiconLive {
    PTClient *client;
    struct wl_compositor *comp;
    struct wl_shm *shm;
    struct xdg_wm_base *xdg;
    struct xdg_toplevel_icon_manager_v1 *mgr;
    struct wl_surface *surf;
    struct xdg_surface *xs;
    struct xdg_toplevel *tl;
    Txdg xdg_state;
    uint32_t win;
} TiconLive;

static TiconLive g_icon_live;

static void ticon_live_close(WmwlHost *h) {
    if (g_icon_live.tl != NULL) xdg_toplevel_destroy(g_icon_live.tl);
    if (g_icon_live.xs != NULL) xdg_surface_destroy(g_icon_live.xs);
    if (g_icon_live.surf != NULL) wl_surface_destroy(g_icon_live.surf);
    if (g_icon_live.mgr != NULL) xdg_toplevel_icon_manager_v1_destroy(g_icon_live.mgr);
    if (g_icon_live.xdg != NULL) xdg_wm_base_destroy(g_icon_live.xdg);
    if (g_icon_live.shm != NULL) wl_shm_destroy(g_icon_live.shm);
    if (g_icon_live.comp != NULL) wl_compositor_destroy(g_icon_live.comp);
    if (g_icon_live.client != NULL) pt_close(g_icon_live.client);
    memset(&g_icon_live, 0, sizeof g_icon_live);
    if (h != NULL && h->loop != NULL && h->display != NULL) {
        for (int i = 0; i < 4; i++) {
            wl_event_loop_dispatch(h->loop, 0);
            wl_display_flush_clients(h->display);
        }
    }
}

int32_t wmwl_test_icon_window_open(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    if (g_icon_live.client != NULL) ticon_live_close(h);
    PTClient *c = pt_open(h);
    if (c == NULL) return 0;
    g_icon_live.client = c;
    uint32_t comp_name = pt_global_name(c, "wl_compositor");
    uint32_t shm_name = pt_global_name(c, "wl_shm");
    uint32_t xdg_name = pt_global_name(c, "xdg_wm_base");
    uint32_t icon_name = pt_global_name(c, "xdg_toplevel_icon_manager_v1");
    if (comp_name == 0 || shm_name == 0 || xdg_name == 0 || icon_name == 0) goto fail;
    g_icon_live.comp = wl_registry_bind(c->registry, comp_name, &wl_compositor_interface, 4);
    g_icon_live.shm = wl_registry_bind(c->registry, shm_name, &wl_shm_interface, 1);
    g_icon_live.xdg = wl_registry_bind(c->registry, xdg_name, &xdg_wm_base_interface, 2);
    g_icon_live.mgr = wl_registry_bind(c->registry, icon_name,
                                       &xdg_toplevel_icon_manager_v1_interface, 1);
    if (g_icon_live.comp == NULL || g_icon_live.shm == NULL || g_icon_live.xdg == NULL
        || g_icon_live.mgr == NULL) goto fail;

    g_icon_live.surf = wl_compositor_create_surface(g_icon_live.comp);
    g_icon_live.xs = xdg_wm_base_get_xdg_surface(g_icon_live.xdg, g_icon_live.surf);
    if (g_icon_live.surf == NULL || g_icon_live.xs == NULL) goto fail;
    memset(&g_icon_live.xdg_state, 0, sizeof g_icon_live.xdg_state);
    xdg_surface_add_listener(g_icon_live.xs, &tx_surface_listener, &g_icon_live.xdg_state);
    g_icon_live.tl = xdg_surface_get_toplevel(g_icon_live.xs);
    if (g_icon_live.tl == NULL) goto fail;
    xdg_toplevel_add_listener(g_icon_live.tl, &tx_toplevel_listener, &g_icon_live.xdg_state);
    xdg_toplevel_set_title(g_icon_live.tl, "icon-title");
    xdg_toplevel_set_app_id(g_icon_live.tl, "test.icon");
    wl_surface_commit(g_icon_live.surf);
    if (!pt_pump(c, 8)) goto fail;
    {
        WmwlEvent ev;
        for (int i = 0; i < 128; i++) {
            if (!pop_event(h, &ev)) break;
            if (ev.kind == WM_EVENT_MAP_REQUEST) { g_icon_live.win = ev.win; break; }
        }
    }
    if (g_icon_live.win == 0u) goto fail;

    /* Solid 8x8 ARGB8888 icon, shm bytes B,G,R,A -> RGBA (0xE0,0x20,0x30,0xFF). */
    {
        int32_t dim = 8;
        size_t stride = (size_t)dim * 4u;
        size_t size = stride * (size_t)dim;
        int fd = memfd_create("instantwm-icon-live", MFD_CLOEXEC);
        if (fd < 0) goto fail;
        if (ftruncate(fd, (off_t)size) != 0) { close(fd); goto fail; }
        uint8_t *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (pixels == MAP_FAILED) { close(fd); goto fail; }
        for (int32_t y = 0; y < dim; y++) {
            for (int32_t x = 0; x < dim; x++) {
                uint8_t *p = pixels + (size_t)y * stride + (size_t)x * 4u;
                p[0] = 0x30u; p[1] = 0x20u; p[2] = 0xE0u; p[3] = 0xFFu;
            }
        }
        struct wl_shm_pool *pool = wl_shm_create_pool(g_icon_live.shm, fd, (int32_t)size);
        struct wl_buffer *buf = pool != NULL
            ? wl_shm_pool_create_buffer(pool, 0, dim, dim, (int32_t)stride,
                                        WL_SHM_FORMAT_ARGB8888)
            : NULL;
        if (pool != NULL) wl_shm_pool_destroy(pool);
        close(fd);
        if (buf == NULL) { munmap(pixels, size); goto fail; }
        struct xdg_toplevel_icon_v1 *icon =
            xdg_toplevel_icon_manager_v1_create_icon(g_icon_live.mgr);
        if (icon == NULL) {
            wl_buffer_destroy(buf);
            munmap(pixels, size);
            goto fail;
        }
        xdg_toplevel_icon_v1_set_name(icon, "test.live.icon");
        xdg_toplevel_icon_v1_add_buffer(icon, buf, 1);
        xdg_toplevel_icon_manager_v1_set_icon(g_icon_live.mgr, g_icon_live.tl, icon);
        wl_surface_commit(g_icon_live.surf);
        if (!pt_pump(c, 8)) {
            xdg_toplevel_icon_v1_destroy(icon);
            wl_buffer_destroy(buf);
            munmap(pixels, size);
            goto fail;
        }
        /* Applied icon survives icon-object/buffer destruction. */
        xdg_toplevel_icon_v1_destroy(icon);
        if (!pt_pump(c, 4)) { wl_buffer_destroy(buf); munmap(pixels, size); goto fail; }
        wl_buffer_destroy(buf);
        munmap(pixels, size);
        if (!pt_pump(c, 4)) goto fail;
    }
    return (int32_t)g_icon_live.win;

fail:
    ticon_live_close(h);
    return 0;
}

int32_t wmwl_test_icon_window_clear(uint64_t handle) {
    (void)handle;
    if (g_icon_live.client == NULL || g_icon_live.mgr == NULL || g_icon_live.tl == NULL
        || g_icon_live.surf == NULL) return 0;
    xdg_toplevel_icon_manager_v1_set_icon(g_icon_live.mgr, g_icon_live.tl, NULL);
    wl_surface_commit(g_icon_live.surf);
    if (!pt_pump(g_icon_live.client, 8)) return 0;
    return 1;
}

void wmwl_test_icon_window_close(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (g_icon_live.client == NULL) return;
    ticon_live_close(h);
}

/* ------------------------------------------------------------------------- */
/* ext-transient-seat-v1                                                      */
/* ------------------------------------------------------------------------- */

typedef struct Tseat {
    uint32_t caps;
    int have_caps;
    int have_name;
    char name[64];
} Tseat;

static void tseat_caps(void *data, struct wl_seat *seat, uint32_t caps) {
    (void)seat;
    Tseat *t = data;
    t->caps = caps;
    t->have_caps = 1;
}
static void tseat_name(void *data, struct wl_seat *seat, const char *name) {
    (void)seat;
    Tseat *t = data;
    if (name != NULL) snprintf(t->name, sizeof t->name, "%s", name);
    t->have_name = 1;
}
static const struct wl_seat_listener tseat_listener = {
    .capabilities = tseat_caps,
    .name = tseat_name,
};

typedef struct Tts {
    int ready;
    int denied_count;
    uint32_t global_name;
    int global_name_count;
} Tts;

static void tts_ready(void *data, struct ext_transient_seat_v1 *ts, uint32_t global_name) {
    (void)ts;
    Tts *t = data;
    t->global_name = global_name;
    t->global_name_count++;
    t->ready = 1;
}
static void tts_denied(void *data, struct ext_transient_seat_v1 *ts) {
    (void)ts;
    ((Tts *)data)->denied_count++;
}
static const struct ext_transient_seat_v1_listener tts_listener = {
    .ready = tts_ready,
    .denied = tts_denied,
};

int32_t wmwl_test_transient_seat(uint64_t handle) {
    WmwlHost *h = host_of(handle);
    if (h == NULL || h->socket[0] == 0) return -1;
    PTClient *c = pt_open(h);
    if (c == NULL) return 0;
    int32_t rc = 0;
    struct wl_seat *main_seat = NULL;
    struct ext_transient_seat_manager_v1 *mgr = NULL;
    uint32_t mgr_name = pt_global_name(c, "ext_transient_seat_manager_v1");
    if (mgr_name == 0) goto out;
    if (c->seat_count != 1) goto out;
    uint32_t main_seat_name = c->seats[0];

    /* Main seat still has pointer+keyboard capabilities. */
    main_seat = wl_registry_bind(c->registry, main_seat_name, &wl_seat_interface, 5);
    if (main_seat == NULL) goto out;
    Tseat ms;
    memset(&ms, 0, sizeof ms);
    wl_seat_add_listener(main_seat, &tseat_listener, &ms);
    if (!pt_pump(c, 6)) goto out;
    if (!ms.have_caps || (ms.caps & (WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD)) == 0u) goto out;

    mgr = wl_registry_bind(c->registry, mgr_name, &ext_transient_seat_manager_v1_interface, 1);
    if (mgr == NULL) goto out;

    /* First transient seat: ready global name, bindable, no capabilities. */
    Tts t1;
    memset(&t1, 0, sizeof t1);
    struct ext_transient_seat_v1 *ts1 = ext_transient_seat_manager_v1_create(mgr);
    if (ts1 == NULL) goto out;
    ext_transient_seat_v1_add_listener(ts1, &tts_listener, &t1);
    if (!pt_pump(c, 8)) goto out;
    if (!t1.ready || t1.global_name_count != 1 || t1.denied_count != 0) goto out;
    if (t1.global_name == main_seat_name) goto out;
    if (c->seat_count != 2) goto out;
    if (c->seats[1] != t1.global_name) goto out;
    struct wl_seat *s1 = wl_registry_bind(c->registry, t1.global_name, &wl_seat_interface, 5);
    if (s1 == NULL) goto out;
    Tseat caps1;
    memset(&caps1, 0, sizeof caps1);
    wl_seat_add_listener(s1, &tseat_listener, &caps1);
    if (!pt_pump(c, 6)) goto out;
    if (!caps1.have_caps || caps1.caps != 0u) goto out;
    if (!caps1.have_name || strcmp(caps1.name, "transient-seat-1") != 0) goto out;
    wl_seat_release(s1);
    if (!pt_pump(c, 4)) goto out;
    ext_transient_seat_v1_destroy(ts1);
    if (!pt_pump(c, 8)) goto out;
    if (!pt_has_removed(c, t1.global_name)) goto out;

    /* Destroying the manager leaves created seats alive; destroying the seat
     * handle then removes the global. */
    Tts t2;
    memset(&t2, 0, sizeof t2);
    struct ext_transient_seat_v1 *ts2 = ext_transient_seat_manager_v1_create(mgr);
    if (ts2 == NULL) goto out;
    ext_transient_seat_v1_add_listener(ts2, &tts_listener, &t2);
    if (!pt_pump(c, 8)) goto out;
    if (!t2.ready || t2.global_name == 0u) goto out;
    if (c->seat_count != 3 || c->seats[2] != t2.global_name) goto out;
    ext_transient_seat_manager_v1_destroy(mgr);
    mgr = NULL;
    if (!pt_pump(c, 6)) goto out;
    if (pt_has_removed(c, t2.global_name)) goto out;
    struct wl_seat *s2 = wl_registry_bind(c->registry, t2.global_name, &wl_seat_interface, 5);
    if (s2 == NULL) goto out;
    Tseat caps2;
    memset(&caps2, 0, sizeof caps2);
    wl_seat_add_listener(s2, &tseat_listener, &caps2);
    if (!pt_pump(c, 6)) goto out;
    if (!caps2.have_caps || caps2.caps != 0u) goto out;
    if (!caps2.have_name || strcmp(caps2.name, "transient-seat-2") != 0) goto out;
    wl_seat_release(s2);
    if (!pt_pump(c, 4)) goto out;
    ext_transient_seat_v1_destroy(ts2);
    if (!pt_pump(c, 8)) goto out;
    if (!pt_has_removed(c, t2.global_name)) goto out;

    /* Leave one manager-created seat and one bound wl_seat alive across the
     * client disconnect: the host must tear both down without crashing. */
    Tts t3;
    memset(&t3, 0, sizeof t3);
    struct ext_transient_seat_manager_v1 *mgr2 =
        wl_registry_bind(c->registry, mgr_name, &ext_transient_seat_manager_v1_interface, 1);
    if (mgr2 == NULL) goto out;
    struct ext_transient_seat_v1 *ts3 = ext_transient_seat_manager_v1_create(mgr2);
    if (ts3 == NULL) { ext_transient_seat_manager_v1_destroy(mgr2); goto out; }
    ext_transient_seat_v1_add_listener(ts3, &tts_listener, &t3);
    if (!pt_pump(c, 8)) { ext_transient_seat_manager_v1_destroy(mgr2); goto out; }
    if (!t3.ready || t3.global_name == 0u) { ext_transient_seat_manager_v1_destroy(mgr2); goto out; }
    struct wl_seat *s3 = wl_registry_bind(c->registry, t3.global_name, &wl_seat_interface, 5);
    if (s3 == NULL) { ext_transient_seat_manager_v1_destroy(mgr2); goto out; }
    Tseat caps3;
    memset(&caps3, 0, sizeof caps3);
    wl_seat_add_listener(s3, &tseat_listener, &caps3);
    if (!pt_pump(c, 6)) { ext_transient_seat_manager_v1_destroy(mgr2); goto out; }
    if (!caps3.have_caps || caps3.caps != 0u) { ext_transient_seat_manager_v1_destroy(mgr2); goto out; }
    ext_transient_seat_manager_v1_destroy(mgr2);
    if (!pt_pump(c, 4)) goto out;

    wl_seat_release(main_seat);
    main_seat = NULL;
    if (!pt_pump(c, 4)) goto out;
    rc = 1;

out:
    if (mgr != NULL) ext_transient_seat_manager_v1_destroy(mgr);
    if (main_seat != NULL) wl_seat_release(main_seat);
    pt_close(c);
    return rc;
}
