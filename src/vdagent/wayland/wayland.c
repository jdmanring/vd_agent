/*  wayland.c - native Wayland backend for the per-session vdagent

    Copyright 2026 Viacheslav Dermichev

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/
#include <config.h>

#ifdef WITH_WAYLAND

#include <stdlib.h>
#include <string.h>
#include <syslog.h>

#include <glib.h>
#include <wayland-client.h>

#include "ext-data-control-v1-protocol.h"
#include "vdagentd-proto.h"
#include "wayland.h"

struct VDAgentWayland {
    UdscsConnection *vdagentd;
    int              debug;

    struct wl_display    *display;
    struct wl_registry   *registry;
    struct wl_seat       *seat;
    struct wl_output     *output;
    struct ext_data_control_manager_v1 *data_control;

    /* Output geometry. `width`/`height` are the values most recently sent
     * to the daemon; `pending_*` are staged from wl_output Mode events and
     * committed on Done. */
    int32_t width;
    int32_t height;
    int32_t pending_width;
    int32_t pending_height;

    GIOChannel *channel;
    guint       watch_id;
};

static void send_resolution(VDAgentWayland *w);

/* ------------------------------------------------------------------ */
/* wl_output: track current mode, report to spice-vdagentd             */
/* ------------------------------------------------------------------ */

static void send_resolution(VDAgentWayland *w)
{
    struct vdagentd_guest_xorg_resolution res = {
        .width      = w->width,
        .height     = w->height,
        .x          = 0,
        .y          = 0,
        .display_id = 0,
    };
    udscs_write(w->vdagentd, VDAGENTD_GUEST_XORG_RESOLUTION,
                w->width, w->height,
                (uint8_t *)&res, sizeof(res));
    if (w->debug)
        syslog(LOG_DEBUG, "wayland: reported resolution %dx%d",
               w->width, w->height);
}

static void output_geometry(void *data, struct wl_output *output,
                            int32_t x, int32_t y, int32_t physical_width,
                            int32_t physical_height, int32_t subpixel,
                            const char *make, const char *model, int32_t transform)
{
    (void)data;
    (void)output;
    (void)x;
    (void)y;
    (void)physical_width;
    (void)physical_height;
    (void)subpixel;
    (void)make;
    (void)model;
    (void)transform;
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags,
                        int32_t width, int32_t height, int32_t refresh)
{
    VDAgentWayland *w = data;

    (void)output;
    (void)refresh;

    /* Compositors enumerate every supported mode at startup and tag the
     * active one with WL_OUTPUT_MODE_CURRENT. We only care about that one. */
    if (!(flags & WL_OUTPUT_MODE_CURRENT))
        return;

    w->pending_width  = width;
    w->pending_height = height;
}

static void output_done(void *data, struct wl_output *output)
{
    VDAgentWayland *w = data;

    (void)output;

    if (w->pending_width <= 0 || w->pending_height <= 0)
        return;
    if (w->pending_width == w->width && w->pending_height == w->height)
        return;

    w->width  = w->pending_width;
    w->height = w->pending_height;
    syslog(LOG_INFO, "wayland: output is now %dx%d", w->width, w->height);
    send_resolution(w);
}

static void output_scale(void *data, struct wl_output *output, int32_t factor)
{
    (void)data;
    (void)output;
    (void)factor;
}

static void output_name(void *data, struct wl_output *output, const char *name)
{
    (void)data;
    (void)output;
    (void)name;
}

static void output_description(void *data, struct wl_output *output,
                               const char *description)
{
    (void)data;
    (void)output;
    (void)description;
}

static const struct wl_output_listener output_listener = {
    .geometry    = output_geometry,
    .mode        = output_mode,
    .done        = output_done,
    .scale       = output_scale,
    .name        = output_name,
    .description = output_description,
};

/* ------------------------------------------------------------------ */
/* Registry binding                                                    */
/* ------------------------------------------------------------------ */

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *interface, uint32_t version)
{
    VDAgentWayland *w = data;

    if (strcmp(interface, wl_seat_interface.name) == 0 && w->seat == NULL) {
        w->seat = wl_registry_bind(registry, name, &wl_seat_interface,
                                   MIN(version, 1));
        if (w->debug)
            syslog(LOG_DEBUG, "wayland: bound %s v%u", interface, version);
    } else if (strcmp(interface, wl_output_interface.name) == 0 && w->output == NULL) {
        /* Bind v2 if available — gives the `done` event we use to commit
         * pending mode updates atomically. v1 also works (mode events fire,
         * just no explicit done barrier). */
        w->output = wl_registry_bind(registry, name, &wl_output_interface,
                                     MIN(version, 2));
        wl_output_add_listener(w->output, &output_listener, w);
        if (w->debug)
            syslog(LOG_DEBUG, "wayland: bound %s v%u", interface, version);
    } else if (strcmp(interface, ext_data_control_manager_v1_interface.name) == 0
               && w->data_control == NULL) {
        w->data_control = wl_registry_bind(registry, name,
                                           &ext_data_control_manager_v1_interface,
                                           MIN(version, 1));
        syslog(LOG_INFO, "wayland: bound %s v%u", interface, version);
    }
}

static void registry_global_remove(void *data, struct wl_registry *registry,
                                   uint32_t name)
{
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global        = registry_global,
    .global_remove = registry_global_remove,
};

/* ------------------------------------------------------------------ */
/* GMainLoop integration                                               */
/* ------------------------------------------------------------------ */

static gboolean wayland_io_cb(GIOChannel *source, GIOCondition cond, gpointer data)
{
    VDAgentWayland *w = data;

    (void)source;

    if (cond & (G_IO_ERR | G_IO_HUP)) {
        syslog(LOG_ERR, "wayland: display fd error/hup, terminating");
        return G_SOURCE_REMOVE;
    }

    while (wl_display_prepare_read(w->display) != 0) {
        if (wl_display_dispatch_pending(w->display) < 0) {
            syslog(LOG_ERR, "wayland: dispatch_pending failed");
            return G_SOURCE_REMOVE;
        }
    }
    if (wl_display_read_events(w->display) < 0) {
        syslog(LOG_ERR, "wayland: read_events failed");
        return G_SOURCE_REMOVE;
    }
    if (wl_display_dispatch_pending(w->display) < 0) {
        syslog(LOG_ERR, "wayland: dispatch_pending failed");
        return G_SOURCE_REMOVE;
    }
    wl_display_flush(w->display);
    return G_SOURCE_CONTINUE;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

gboolean vdagent_wayland_session_active(void)
{
    const char *env = getenv("WAYLAND_DISPLAY");
    return env != NULL && env[0] != '\0';
}

VDAgentWayland *vdagent_wayland_create(UdscsConnection *vdagentd, int debug)
{
    VDAgentWayland *w;

    w = g_new0(VDAgentWayland, 1);
    w->vdagentd = vdagentd;
    w->debug = debug;

    w->display = wl_display_connect(NULL);
    if (w->display == NULL) {
        syslog(LOG_ERR, "wayland: failed to connect to display");
        g_free(w);
        return NULL;
    }

    w->registry = wl_display_get_registry(w->display);
    wl_registry_add_listener(w->registry, &registry_listener, w);

    /* First roundtrip: registry advertisements arrive. */
    if (wl_display_roundtrip(w->display) < 0) {
        syslog(LOG_ERR, "wayland: initial roundtrip failed");
        goto err;
    }

    if (w->data_control == NULL) {
        syslog(LOG_ERR,
               "wayland: compositor does not advertise ext_data_control_manager_v1");
        goto err;
    }
    if (w->seat == NULL) {
        syslog(LOG_ERR, "wayland: compositor advertised no wl_seat");
        goto err;
    }
    if (w->output == NULL) {
        syslog(LOG_WARNING, "wayland: compositor advertised no wl_output");
    } else {
        /* Second roundtrip — wl_output Mode/Geometry/Done arrive after the
         * registry advertisement we processed above. */
        if (wl_display_roundtrip(w->display) < 0) {
            syslog(LOG_ERR, "wayland: output roundtrip failed");
            goto err;
        }
    }

    /* Hand the display fd to the GMainLoop so events drain in the same
     * iteration as the udscs socket. */
    w->channel = g_io_channel_unix_new(wl_display_get_fd(w->display));
    if (w->channel == NULL) {
        syslog(LOG_ERR, "wayland: failed to create GIOChannel");
        goto err;
    }
    g_io_channel_set_encoding(w->channel, NULL, NULL);
    w->watch_id = g_io_add_watch(w->channel,
                                 G_IO_IN | G_IO_ERR | G_IO_HUP,
                                 wayland_io_cb, w);
    wl_display_flush(w->display);

    syslog(LOG_INFO, "wayland: backend ready");
    return w;

err:
    if (w->data_control)
        ext_data_control_manager_v1_destroy(w->data_control);
    if (w->seat)
        wl_seat_destroy(w->seat);
    if (w->output)
        wl_output_destroy(w->output);
    if (w->registry)
        wl_registry_destroy(w->registry);
    if (w->display)
        wl_display_disconnect(w->display);
    g_free(w);
    return NULL;
}

void vdagent_wayland_destroy(VDAgentWayland *w)
{
    if (w == NULL)
        return;

    if (w->watch_id)
        g_source_remove(w->watch_id);
    if (w->channel)
        g_io_channel_unref(w->channel);

    if (w->data_control)
        ext_data_control_manager_v1_destroy(w->data_control);
    if (w->seat)
        wl_seat_destroy(w->seat);
    if (w->output)
        wl_output_destroy(w->output);
    if (w->registry)
        wl_registry_destroy(w->registry);
    if (w->display)
        wl_display_disconnect(w->display);

    g_free(w);
}

void vdagent_wayland_clipboard_grab(VDAgentWayland *w, guint sel_id,
                                    guint32 *types, guint n_types)
{
    (void)w;
    (void)sel_id;
    (void)types;
    (void)n_types;
}

void vdagent_wayland_clipboard_request(VDAgentWayland *w, guint sel_id, guint type)
{
    (void)w;
    (void)sel_id;
    (void)type;
}

void vdagent_wayland_clipboard_data(VDAgentWayland *w, guint sel_id, guint type,
                                    guchar *data, guint size)
{
    (void)w;
    (void)sel_id;
    (void)type;
    (void)data;
    (void)size;
}

void vdagent_wayland_clipboard_release(VDAgentWayland *w, guint sel_id)
{
    (void)w;
    (void)sel_id;
}

void vdagent_wayland_set_monitor_config(VDAgentWayland *w,
                                        VDAgentMonitorsConfig *mon_config)
{
    (void)w;
    (void)mon_config;
}

#endif /* WITH_WAYLAND */
