/*
 * wayland_output_ext.c - output control protocols:
 * zwlr_output_management_unstable_v1 and zwlr_output_power_management_unstable_v1.
 *
 * The nested host has one logical output whose size follows the host window.
 * Output management therefore has one head with one (dynamic) mode; applying
 * a configuration with set_custom_mode really resizes the output (all bound
 * wl_output and xdg-output objects are updated), set_scale changes the scale,
 * and disable_head stops scene rendering. Output power's "off" blanks the
 * output (the scene renders black until "normal").
 */

#define _GNU_SOURCE
#include "wayland_host.h"

#include "wlr-output-management-unstable-v1-server-protocol.h"
#include "wlr-output-power-management-unstable-v1-server-protocol.h"

/* wayland_hostwin.c: resize the nested host window to the output mode. */
void host_window_sync_output(WmwlHost *h);

/* Mirrors OutputConfigState / OutputConfigHead in backend/output_config.blood. */
typedef struct OutputConfigState {
    uint32_t enabled;
    int32_t width, height, refresh;
    int32_t scale_milli, scale_int;
    int32_t transform;
    int32_t x, y;
} OutputConfigState;

typedef struct OutputConfigHead {
    uint32_t enabled;
    uint32_t mode_set;
    int32_t width, height, refresh;
    uint32_t have_scale;
    int32_t scale_fixed;
    uint32_t have_position;
    int32_t x, y;
    uint32_t have_transform;
    int32_t transform;
} OutputConfigHead;

_Static_assert(sizeof(OutputConfigState) == 36, "OutputConfigState layout");
_Static_assert(sizeof(OutputConfigHead) == 48, "OutputConfigHead layout");

extern int32_t wmwl_output_config_apply(OutputConfigState *state,
                                        const OutputConfigHead *heads,
                                        size_t count, uint32_t commit);

/* ------------------------------------------------------------------------- */
/* Output management                                                          */
/* ------------------------------------------------------------------------- */

typedef struct WmwlOutputHead {
    struct wl_list link;
    struct wl_resource *resource;
    struct wl_resource *mode_resource;
    struct wl_resource *manager_res;
    int mode_announced;
} WmwlOutputHead;

struct WmwlConfig;
typedef struct WmwlConfigHead {
    struct wl_list link;     /* WmwlConfig.heads */
    struct WmwlConfig *cfg;  /* NULL once the configuration is destroyed */
    WmwlOutputHead *head;
    int has_resource;        /* resource owns/frees the struct when true */
    int enabled;
    int mode_set;
    int32_t w, h, refresh;
    int32_t x, y;
    int have_position;
    int32_t transform;
    int have_transform;
    wl_fixed_t scale;
    int have_scale;
} WmwlConfigHead;

typedef struct WmwlConfig {
    struct wl_resource *resource;
    struct wl_list heads;    /* WmwlConfigHead.link */
} WmwlConfig;

static void head_send_mode(WmwlHost *h, WmwlOutputHead *head) {
    if (head->mode_resource == NULL) return;
    zwlr_output_mode_v1_send_size(head->mode_resource, h->width, h->height);
    zwlr_output_mode_v1_send_refresh(head->mode_resource,
                                      h->output_refresh > 0 ? (int32_t)h->output_refresh : 60000);
    zwlr_output_mode_v1_send_preferred(head->mode_resource);
}

static void head_send_all(WmwlHost *h, WmwlOutputHead *head) {
    struct wl_resource *res = head->resource;
    if (res == NULL) return;
    zwlr_output_head_v1_send_name(res, "WL-1");
    zwlr_output_head_v1_send_description(res, "instantWM nested output");
    zwlr_output_head_v1_send_physical_size(res, 300, 200);
    if (head->mode_resource != NULL && !head->mode_announced) {
        zwlr_output_head_v1_send_mode(res, head->mode_resource);
        head->mode_announced = 1;
    }
    head_send_mode(h, head);
    zwlr_output_head_v1_send_enabled(res, h->output_enabled ? 1 : 0);
    zwlr_output_head_v1_send_current_mode(res, head->mode_resource);
    zwlr_output_head_v1_send_position(res, h->output_x, h->output_y);
    zwlr_output_head_v1_send_transform(res, h->output_transform);
    {
        int32_t sm = (h->scale_milli > 0 ? h->scale_milli : (h->scale > 0 ? h->scale * 1000 : 1000));
        zwlr_output_head_v1_send_scale(res, wl_fixed_from_double((double)sm / 1000.0));
    }
    zwlr_output_head_v1_send_make(res, "instantWM");
    zwlr_output_head_v1_send_model(res, "nested");
    zwlr_output_head_v1_send_serial_number(res, "1");
    if (head->manager_res != NULL) {
        zwlr_output_manager_v1_send_done(head->manager_res, h->output_serial++);
    }
}

void output_heads_broadcast(WmwlHost *h) {
    WmwlOutputHead *head;
    wl_list_for_each(head, &h->output_heads, link) head_send_all(h, head);
}

static void mode_resource_destroy(struct wl_resource *res) {
    WmwlOutputHead *head;
    wl_list_for_each(head, &g_host.output_heads, link) {
        if (head->mode_resource == res) head->mode_resource = NULL;
    }
}

/* --- configuration head --- */

static void config_head_resource_destroy(struct wl_resource *res) {
    WmwlConfigHead *ch = wl_resource_get_user_data(res);
    if (ch == NULL) return;
    if (ch->cfg != NULL) {
        wl_list_remove(&ch->link);
        ch->cfg = NULL;
    }
    free(ch);
}

static void config_head_set_mode(struct wl_client *client, struct wl_resource *res,
                                 struct wl_resource *mode) {
    (void)client; (void)mode;
    WmwlConfigHead *ch = wl_resource_get_user_data(res);
    if (ch == NULL) return;
    ch->mode_set = 1;
    ch->w = g_host.width;
    ch->h = g_host.height;
    ch->refresh = 60000;
}

static void config_head_set_custom_mode(struct wl_client *client, struct wl_resource *res,
                                        int32_t width, int32_t height, int32_t refresh) {
    (void)client;
    WmwlConfigHead *ch = wl_resource_get_user_data(res);
    if (ch == NULL) return;
    if (width <= 0 || height <= 0) {
        wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_CUSTOM_MODE,
                               "invalid custom mode");
        return;
    }
    if (width > WM_MAX_OUTPUT_DIM || height > WM_MAX_OUTPUT_DIM) {
        wl_resource_post_error(res, ZWLR_OUTPUT_CONFIGURATION_HEAD_V1_ERROR_INVALID_CUSTOM_MODE,
                               "custom mode too large");
        return;
    }
    ch->mode_set = 1;
    ch->w = width;
    ch->h = height;
    ch->refresh = refresh;
}

static void config_head_set_position(struct wl_client *client, struct wl_resource *res,
                                     int32_t x, int32_t y) {
    (void)client;
    WmwlConfigHead *ch = wl_resource_get_user_data(res);
    if (ch == NULL) return;
    ch->x = x;
    ch->y = y;
    ch->have_position = 1;
}

static void config_head_set_transform(struct wl_client *client, struct wl_resource *res,
                                      int32_t transform) {
    (void)client;
    WmwlConfigHead *ch = wl_resource_get_user_data(res);
    if (ch == NULL) return;
    ch->transform = transform;
    ch->have_transform = 1;
}

static void config_head_set_scale(struct wl_client *client, struct wl_resource *res, wl_fixed_t scale) {
    (void)client;
    WmwlConfigHead *ch = wl_resource_get_user_data(res);
    if (ch == NULL) return;
    ch->scale = scale;
    ch->have_scale = 1;
}

static const struct zwlr_output_configuration_head_v1_interface config_head_impl = {
    .set_mode = config_head_set_mode,
    .set_custom_mode = config_head_set_custom_mode,
    .set_position = config_head_set_position,
    .set_transform = config_head_set_transform,
    .set_scale = config_head_set_scale,
};

static OutputConfigState config_state_from_host(const WmwlHost *h) {
    OutputConfigState st;
    memset(&st, 0, sizeof st);
    st.enabled = h->output_enabled ? 1u : 0u;
    st.width = h->width;
    st.height = h->height;
    st.refresh = (int32_t)h->output_refresh;
    st.scale_milli = h->scale_milli;
    st.scale_int = h->scale;
    st.transform = h->output_transform;
    st.x = h->output_x;
    st.y = h->output_y;
    return st;
}

static void config_state_to_host(WmwlHost *h, OutputConfigState st) {
    h->output_enabled = st.enabled != 0u ? 1 : 0;
    h->width = st.width;
    h->height = st.height;
    h->output_refresh = (uint32_t)st.refresh;
    h->scale_milli = st.scale_milli;
    h->scale = st.scale_int;
    h->output_transform = st.transform;
    h->output_x = st.x;
    h->output_y = st.y;
}

static OutputConfigHead config_head_fill(const WmwlConfigHead *ch) {
    OutputConfigHead head;
    memset(&head, 0, sizeof head);
    head.enabled = ch->enabled ? 1u : 0u;
    head.mode_set = ch->mode_set ? 1u : 0u;
    head.width = ch->w;
    head.height = ch->h;
    head.refresh = ch->refresh;
    head.have_scale = ch->have_scale ? 1u : 0u;
    head.scale_fixed = (int32_t)ch->scale;
    head.have_position = ch->have_position ? 1u : 0u;
    head.x = ch->x;
    head.y = ch->y;
    head.have_transform = ch->have_transform ? 1u : 0u;
    head.transform = ch->transform;
    return head;
}

static void config_apply(WmwlConfig *cfg, WmwlHost *h, int only_test) {
    size_t count = 0;
    WmwlConfigHead *ch;
    wl_list_for_each(ch, &cfg->heads, link) count++;
    OutputConfigHead *heads = NULL;
    if (count > 0u) {
        heads = malloc(count * sizeof *heads);
        if (heads == NULL) {
            wl_client_post_no_memory(wl_resource_get_client(cfg->resource));
            return;
        }
        size_t i = 0;
        wl_list_for_each(ch, &cfg->heads, link) {
            heads[i++] = config_head_fill(ch);
        }
    }
    OutputConfigState state = config_state_from_host(h);
    int ok = wmwl_output_config_apply(&state, heads, count, only_test ? 0u : 1u);
    free(heads);
    if (ok && !only_test) {
        config_state_to_host(h, state);
        host_window_sync_output(h);
        output_send_state(h);
        xdg_outputs_update(h);
        output_heads_broadcast(h);
        mark_dirty(h);
    }
    if (ok) zwlr_output_configuration_v1_send_succeeded(cfg->resource);
    else zwlr_output_configuration_v1_send_failed(cfg->resource);
}

/* --- configuration --- */

static void config_resource_destroy(struct wl_resource *res) {
    WmwlConfig *cfg = wl_resource_get_user_data(res);
    if (cfg == NULL) return;
    /* Detach every head before freeing the configuration list head: the
     * client may destroy configuration-head objects later (or on disconnect
     * in any order), and disabled heads have no resource to free them. */
    WmwlConfigHead *ch, *tmp;
    wl_list_for_each_safe(ch, tmp, &cfg->heads, link) {
        wl_list_remove(&ch->link);
        wl_list_init(&ch->link);
        ch->cfg = NULL;
        if (!ch->has_resource) free(ch);
    }
    free(cfg);
}

static void config_apply_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlConfig *cfg = wl_resource_get_user_data(res);
    if (cfg != NULL) config_apply(cfg, &g_host, 0);
}

static void config_test_req(struct wl_client *client, struct wl_resource *res) {
    (void)client;
    WmwlConfig *cfg = wl_resource_get_user_data(res);
    if (cfg != NULL) config_apply(cfg, &g_host, 1);
}

static void config_enable_head(struct wl_client *client, struct wl_resource *res, uint32_t id,
                               struct wl_resource *head_res) {
    WmwlConfig *cfg = wl_resource_get_user_data(res);
    if (cfg == NULL) return;
    struct wl_resource *r = wl_resource_create(client, &zwlr_output_configuration_head_v1_interface, 1, id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlConfigHead *ch = calloc(1, sizeof *ch);
    if (ch == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    ch->cfg = cfg;
    ch->head = wl_resource_get_user_data(head_res);
    ch->enabled = 1;
    ch->has_resource = 1;
    wl_list_insert(&cfg->heads, &ch->link);
    wl_resource_set_implementation(r, &config_head_impl, ch, config_head_resource_destroy);
}

static void config_disable_head(struct wl_client *client, struct wl_resource *res,
                                struct wl_resource *head_res) {
    (void)client;
    WmwlConfig *cfg = wl_resource_get_user_data(res);
    if (cfg == NULL) return;
    WmwlConfigHead *ch = calloc(1, sizeof *ch);
    if (ch == NULL) return;
    ch->cfg = cfg;
    ch->head = wl_resource_get_user_data(head_res);
    ch->enabled = 0;
    ch->has_resource = 0;
    wl_list_insert(&cfg->heads, &ch->link);
}

static const struct zwlr_output_configuration_v1_interface config_impl = {
    .enable_head = config_enable_head,
    .disable_head = config_disable_head,
    .apply = config_apply_req,
    .test = config_test_req,
    .destroy = wmwl_resource_release,
};

/* --- manager --- */

static void head_resource_destroy(struct wl_resource *res) {
    WmwlOutputHead *head = wl_resource_get_user_data(res);
    if (head == NULL) return;
    wl_list_remove(&head->link);
    free(head);
}

static void manager_create_config(struct wl_client *client, struct wl_resource *res,
                                  uint32_t id, uint32_t serial) {
    (void)serial;
    struct wl_resource *r = wl_resource_create(client, &zwlr_output_configuration_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    WmwlConfig *cfg = calloc(1, sizeof *cfg);
    if (cfg == NULL) { wl_resource_destroy(r); wl_client_post_no_memory(client); return; }
    cfg->resource = r;
    wl_list_init(&cfg->heads);
    wl_resource_set_implementation(r, &config_impl, cfg, config_resource_destroy);
}

static void manager_stop(struct wl_client *client, struct wl_resource *res) {
    (void)client; (void)res;
}

static const struct zwlr_output_manager_v1_interface manager_impl = {
    .create_configuration = manager_create_config,
    .stop = manager_stop,
};

static void output_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    WmwlHost *h = data;
    struct wl_resource *res = wl_resource_create(client, &zwlr_output_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &manager_impl, h, NULL);

    WmwlOutputHead *head = calloc(1, sizeof *head);
    struct wl_resource *head_res = wl_resource_create(client, &zwlr_output_head_v1_interface, version, 0);
    struct wl_resource *mode_res = head_res != NULL
        ? wl_resource_create(client, &zwlr_output_mode_v1_interface, version, 0) : NULL;
    if (head == NULL || head_res == NULL) {
        free(head);
        if (head_res != NULL) wl_resource_destroy(head_res);
        if (mode_res != NULL) wl_resource_destroy(mode_res);
        return;
    }
    head->resource = head_res;
    head->mode_resource = mode_res;
    head->manager_res = res;
    if (mode_res != NULL) wl_resource_set_implementation(mode_res, NULL, NULL, mode_resource_destroy);
    wl_list_insert(&h->output_heads, &head->link);
    wl_resource_set_implementation(head_res, NULL, head, head_resource_destroy);
    zwlr_output_manager_v1_send_head(res, head_res);
    head_send_all(h, head);
    zwlr_output_manager_v1_send_done(res, h->output_serial++);
}

/* ------------------------------------------------------------------------- */
/* Output power                                                               */
/* ------------------------------------------------------------------------- */

static void power_set_mode(struct wl_client *client, struct wl_resource *res, uint32_t mode) {
    (void)client;
    WmwlHost *h = &g_host;
    h->output_power_off = mode == ZWLR_OUTPUT_POWER_V1_MODE_OFF;
    zwlr_output_power_v1_send_mode(res, mode);
    mark_dirty(h);
}

static const struct zwlr_output_power_v1_interface power_impl = {
    .set_mode = power_set_mode,
    .destroy = wmwl_resource_release,
};

static void power_manager_get(struct wl_client *client, struct wl_resource *res,
                              uint32_t id, struct wl_resource *output) {
    (void)output;
    struct wl_resource *r = wl_resource_create(client, &zwlr_output_power_v1_interface,
                                              wl_resource_get_version(res), id);
    if (r == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &power_impl, NULL, NULL);
    zwlr_output_power_v1_send_mode(r, g_host.output_power_off
        ? ZWLR_OUTPUT_POWER_V1_MODE_OFF : ZWLR_OUTPUT_POWER_V1_MODE_ON);
}

static const struct zwlr_output_power_manager_v1_interface power_manager_impl = {
    .get_output_power = power_manager_get,
    .destroy = wmwl_resource_release,
};

static void power_manager_bind(struct wl_client *client, void *data, uint32_t version, uint32_t id) {
    (void)data;
    struct wl_resource *res = wl_resource_create(client, &zwlr_output_power_manager_v1_interface, version, id);
    if (res == NULL) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(res, &power_manager_impl, NULL, NULL);
}

void output_ext_register(WmwlHost *h) {
    wl_global_create(h->display, &zwlr_output_manager_v1_interface,
                     (int)zwlr_output_manager_v1_interface.version, h, output_manager_bind);
    wl_global_create(h->display, &zwlr_output_power_manager_v1_interface,
                     (int)zwlr_output_power_manager_v1_interface.version, h, power_manager_bind);
    h->output_serial = 1;
    h->output_enabled = 1;
}

/* Apply the WM's `[monitors]` output policy to the single nested head.
 * Returns 1 when accepted (including unchanged), 0 for an invalid request. */
int32_t wmwl_apply_output_config(uint64_t handle, int32_t enabled, int32_t width,
                                 int32_t height, int32_t refresh_milli,
                                 int32_t x, int32_t y, int32_t transform,
                                 int32_t scale) {
    WmwlHost *h = host_of(handle);
    if (h == NULL) return 0;
    /* `scale` is an integer whole-unit scale (1..16, legacy API callers) or
     * a milli-scale (100..1024000, e.g. 1500 = 1.5x). */
    int32_t scale_milli = scale;
    if (scale_milli > 0 && scale_milli <= 16) scale_milli *= 1000;
    if (enabled != 0) {
        if (width <= 0) width = h->width;
        if (height <= 0) height = h->height;
        if (width <= 0 || height <= 0
            || width > WM_MAX_OUTPUT_DIM || height > WM_MAX_OUTPUT_DIM) return 0;
        if (refresh_milli <= 0) refresh_milli = (int32_t)(h->output_refresh > 0 ? h->output_refresh : 60000u);
        if (scale_milli < 100 || scale_milli > WM_MAX_OUTPUT_SCALE * 1000) return 0;
        if (transform < 0 || transform > 7) transform = 0;
    }
    int32_t scale_int = (scale_milli > 0 ? (int32_t)((scale_milli + 999) / 1000) : 1);
    if (scale_int < 1) scale_int = 1;
    int changed = h->output_enabled != (enabled != 0);
    if (enabled != 0) {
        changed = changed || h->width != width || h->height != height
            || (int32_t)h->output_refresh != refresh_milli
            || h->output_x != x || h->output_y != y
            || h->output_transform != transform || h->scale_milli != scale_milli;
    }
    if (!changed) return 1;
    h->output_enabled = enabled != 0;
    if (enabled != 0) {
        h->width = width;
        h->height = height;
        h->output_refresh = (uint32_t)refresh_milli;
        h->output_x = x;
        h->output_y = y;
        h->output_transform = transform;
        h->scale_milli = scale_milli;
        h->scale = scale_int;
    }
    host_window_sync_output(h);
    output_send_state(h);
    xdg_outputs_update(h);
    output_heads_broadcast(h);
    mark_dirty(h);
    return 1;
}
