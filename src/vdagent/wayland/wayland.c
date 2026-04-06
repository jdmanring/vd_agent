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

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include <spice/vd_agent.h>

#include <glib.h>
#include <glib-unix.h>
#include <wayland-client.h>

#include "ext-data-control-v1-protocol.h"
#include "vdagentd-proto.h"
#include "wayland.h"

/* mime ↔ SPICE clipboard type mapping. Mirrors the table in clipboard.c so
 * the two backends advertise/accept the same set. The first entry for any
 * given SPICE type is the "canonical" mime — it's what we ask the source
 * for when we need to pick one. */
static const struct {
    guint32      type;
    const gchar *mime;
} mime2type[] = {
    { VD_AGENT_CLIPBOARD_UTF8_TEXT, "text/plain;charset=utf-8" },
    { VD_AGENT_CLIPBOARD_UTF8_TEXT, "UTF8_STRING"              },
    { VD_AGENT_CLIPBOARD_UTF8_TEXT, "STRING"                   },
    { VD_AGENT_CLIPBOARD_UTF8_TEXT, "TEXT"                     },
    { VD_AGENT_CLIPBOARD_UTF8_TEXT, "text/plain"               },
    { VD_AGENT_CLIPBOARD_IMAGE_PNG, "image/png"                },
    { VD_AGENT_CLIPBOARD_IMAGE_BMP, "image/bmp"                },
    { VD_AGENT_CLIPBOARD_IMAGE_BMP, "image/x-bmp"              },
    { VD_AGENT_CLIPBOARD_IMAGE_BMP, "image/x-MS-bmp"           },
    { VD_AGENT_CLIPBOARD_IMAGE_BMP, "image/x-win-bitmap"       },
    { VD_AGENT_CLIPBOARD_IMAGE_TIFF,"image/tiff"               },
    { VD_AGENT_CLIPBOARD_IMAGE_JPG, "image/jpeg"               },
};

/* For a given SPICE type, return the canonical mime if any of its variants
 * appear in `mimes`, else NULL. */
static const gchar *canonical_mime_for_type(guint32 type, GPtrArray *mimes)
{
    for (gsize i = 0; i < G_N_ELEMENTS(mime2type); i++) {
        if (mime2type[i].type != type)
            continue;
        for (guint j = 0; j < mimes->len; j++) {
            const gchar *m = g_ptr_array_index(mimes, j);
            if (!g_ascii_strcasecmp(m, mime2type[i].mime))
                return mime2type[i].mime;
        }
    }
    return NULL;
}

struct VDAgentWayland {
    UdscsConnection *vdagentd;
    int              debug;

    struct wl_display    *display;
    struct wl_registry   *registry;
    struct wl_seat       *seat;
    struct wl_output     *output;
    struct ext_data_control_manager_v1 *data_control;
    struct ext_data_control_device_v1  *device;

    /* Currently committed clipboard offer from the guest, or NULL. Its
     * advertised mime list is reachable via wl_proxy_get_user_data(offer).
     * Used to satisfy host VDAGENTD_CLIPBOARD_REQUEST messages. */
    struct ext_data_control_offer_v1 *current_offer;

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
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags,
                        int32_t width, int32_t height, int32_t refresh)
{
    VDAgentWayland *w = data;

    /* Compositors enumerate every supported mode and tag only the active
     * one with WL_OUTPUT_MODE_CURRENT. */
    if (!(flags & WL_OUTPUT_MODE_CURRENT))
        return;
    w->pending_width  = width;
    w->pending_height = height;
}

static void output_done(void *data, struct wl_output *output)
{
    VDAgentWayland *w = data;

    if (w->pending_width <= 0 || w->pending_height <= 0)
        return;
    if (w->pending_width == w->width && w->pending_height == w->height)
        return;

    w->width  = w->pending_width;
    w->height = w->pending_height;
    syslog(LOG_INFO, "wayland: output is now %dx%d", w->width, w->height);
    send_resolution(w);
}

static void output_scale(void *data, struct wl_output *output, int32_t factor) {}
static void output_name(void *data, struct wl_output *output, const char *name) {}
static void output_description(void *data, struct wl_output *output,
                               const char *description) {}

static const struct wl_output_listener output_listener = {
    .geometry    = output_geometry,
    .mode        = output_mode,
    .done        = output_done,
    .scale       = output_scale,
    .name        = output_name,
    .description = output_description,
};

/* ------------------------------------------------------------------ */
/* ext_data_control_offer_v1 — incoming clipboard offer from the guest */
/* ------------------------------------------------------------------ */

/* Each offer object carries its own mime list. We pass the GPtrArray as the
 * listener `data` argument so offer.offer events can append to it directly.
 *
 * We don't destroy offers eagerly: the compositor sends both clipboard and
 * primary selection on bind, and a stray destroy of one would race with the
 * still-queued selection event for the other. Offers are torn down only when
 * their selection/primary_selection event tells us what they were for (or
 * when they are superseded by a later selection event). */

static GPtrArray *offer_mimes(struct ext_data_control_offer_v1 *offer)
{
    /* `wl_proxy_add_listener` stores its `data` argument as the proxy's
     * user_data, so we read it back through the standard accessor. */
    return wl_proxy_get_user_data((struct wl_proxy *)offer);
}

static void offer_destroy_with_mimes(struct ext_data_control_offer_v1 *offer)
{
    if (offer == NULL)
        return;
    GPtrArray *mimes = offer_mimes(offer);
    if (mimes)
        g_ptr_array_unref(mimes);
    ext_data_control_offer_v1_destroy(offer);
}

static void offer_offer(void *data, struct ext_data_control_offer_v1 *offer,
                        const char *mime_type)
{
    GPtrArray *mimes = data;
    g_ptr_array_add(mimes, g_strdup(mime_type));
}

static const struct ext_data_control_offer_v1_listener offer_listener = {
    .offer = offer_offer,
};

/* ------------------------------------------------------------------ */
/* ext_data_control_device_v1 — selection events from the guest        */
/* ------------------------------------------------------------------ */

static void device_data_offer(void *data, struct ext_data_control_device_v1 *device,
                              struct ext_data_control_offer_v1 *id)
{
    /* Attach a fresh mime list to the new offer as the listener data — that
     * doubles as the proxy's user_data. It will be populated by subsequent
     * offer.offer events and consumed when the matching selection /
     * primary_selection event arrives. */
    GPtrArray *mimes = g_ptr_array_new_with_free_func(g_free);
    ext_data_control_offer_v1_add_listener(id, &offer_listener, mimes);
}

/* Build a SPICE-type array from an offer's advertised mime list, in the
 * canonical (mime2type) order, with each type appearing at most once.
 * Caller frees with g_array_free(arr, TRUE). Returns NULL if no SPICE
 * type maps to any of the offered mimes. */
static GArray *types_from_mimes(GPtrArray *mimes)
{
    /* Track which SPICE types we've already emitted so the same type isn't
     * appended twice when multiple mime variants for it are offered. */
    gboolean seen[VD_AGENT_CLIPBOARD_IMAGE_JPG + 1] = { 0 };
    GArray *types = g_array_new(FALSE, FALSE, sizeof(guint32));

    for (gsize i = 0; i < G_N_ELEMENTS(mime2type); i++) {
        guint32 t = mime2type[i].type;
        if (t > VD_AGENT_CLIPBOARD_IMAGE_JPG || seen[t])
            continue;
        for (guint j = 0; j < mimes->len; j++) {
            if (!g_ascii_strcasecmp(g_ptr_array_index(mimes, j),
                                    mime2type[i].mime)) {
                g_array_append_val(types, t);
                seen[t] = TRUE;
                break;
            }
        }
    }
    if (types->len == 0) {
        g_array_free(types, TRUE);
        return NULL;
    }
    return types;
}

static void device_selection(void *data, struct ext_data_control_device_v1 *device,
                             struct ext_data_control_offer_v1 *id)
{
    VDAgentWayland *w = data;
    GPtrArray *mimes;
    GArray *types;

    /* Replace the previously committed clipboard offer (if any). */
    if (w->current_offer != NULL && w->current_offer != id) {
        offer_destroy_with_mimes(w->current_offer);
        w->current_offer = NULL;
    }
    if (id == NULL) {
        /* Clipboard cleared on the guest side. */
        return;
    }
    w->current_offer = id;

    mimes = offer_mimes(id);
    types = (mimes && mimes->len) ? types_from_mimes(mimes) : NULL;
    if (types == NULL) {
        if (w->debug)
            syslog(LOG_DEBUG, "wayland: guest selection has no supported mime");
        return;
    }

    syslog(LOG_INFO, "wayland: guest selection changed, GRAB %u type(s)",
           types->len);
    udscs_write(w->vdagentd, VDAGENTD_CLIPBOARD_GRAB,
                VD_AGENT_CLIPBOARD_SELECTION_CLIPBOARD, 0,
                (uint8_t *)types->data, types->len * sizeof(guint32));
    g_array_free(types, TRUE);
}

static void device_finished(void *data, struct ext_data_control_device_v1 *device)
{
    VDAgentWayland *w = data;

    syslog(LOG_WARNING, "wayland: data control device finished");
    if (w->current_offer) {
        offer_destroy_with_mimes(w->current_offer);
        w->current_offer = NULL;
    }
    /* The device proxy itself is now inert per the spec; drop our reference
     * so the cleanup path doesn't redundantly destroy it. */
    if (w->device == device) {
        ext_data_control_device_v1_destroy(w->device);
        w->device = NULL;
    }
}

static void device_primary_selection(void *data,
                                     struct ext_data_control_device_v1 *device,
                                     struct ext_data_control_offer_v1 *id)
{
    /* PRIMARY selection (middle-click paste) is intentionally ignored for
     * now. We still must destroy any non-NULL offer the compositor passes
     * us — leaving it leaks both the proxy and its mime list. */
    if (id != NULL)
        offer_destroy_with_mimes(id);
}

static const struct ext_data_control_device_v1_listener device_listener = {
    .data_offer        = device_data_offer,
    .selection         = device_selection,
    .finished          = device_finished,
    .primary_selection = device_primary_selection,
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

    if (cond & (G_IO_ERR | G_IO_HUP)) {
        syslog(LOG_ERR, "wayland: display fd error/hup, terminating");
        return G_SOURCE_REMOVE;
    }

    /* Standard wayland-client read pattern: drain anything already queued
     * before reading, read pending bytes off the fd, dispatch, then flush
     * any client requests we generated as a result. */
    while (wl_display_prepare_read(w->display) != 0) {
        if (wl_display_dispatch_pending(w->display) < 0)
            goto err;
    }
    if (wl_display_read_events(w->display) < 0)
        goto err;
    if (wl_display_dispatch_pending(w->display) < 0)
        goto err;
    wl_display_flush(w->display);
    return G_SOURCE_CONTINUE;

err:
    syslog(LOG_ERR, "wayland: dispatch failed: %s", strerror(errno));
    return G_SOURCE_REMOVE;
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/* Tear down everything we may have allocated. Safe at any point during
 * vdagent_wayland_create — g_clear_pointer is a no-op on NULL — so the
 * error path can call this directly. */
static void cleanup_resources(VDAgentWayland *w)
{
    if (w->watch_id) {
        g_source_remove(w->watch_id);
        w->watch_id = 0;
    }
    g_clear_pointer(&w->channel,       g_io_channel_unref);
    g_clear_pointer(&w->current_offer, offer_destroy_with_mimes);
    g_clear_pointer(&w->device,        ext_data_control_device_v1_destroy);
    g_clear_pointer(&w->data_control,  ext_data_control_manager_v1_destroy);
    g_clear_pointer(&w->seat,          wl_seat_destroy);
    g_clear_pointer(&w->output,        wl_output_destroy);
    g_clear_pointer(&w->registry,      wl_registry_destroy);
    g_clear_pointer(&w->display,       wl_display_disconnect);
}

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
    /* Get a data-control device for the seat and start listening for
     * incoming clipboard offers. */
    w->device = ext_data_control_manager_v1_get_data_device(w->data_control,
                                                            w->seat);
    if (w->device == NULL) {
        syslog(LOG_ERR, "wayland: failed to obtain data-control device");
        goto err;
    }
    ext_data_control_device_v1_add_listener(w->device, &device_listener, w);

    if (w->output == NULL) {
        syslog(LOG_WARNING, "wayland: compositor advertised no wl_output");
    }

    /* Second roundtrip — wl_output Mode/Geometry/Done arrive after the
     * registry advertisement, and a current selection (if any) is delivered
     * via data_offer + selection on the device we just bound. */
    if (wl_display_roundtrip(w->display) < 0) {
        syslog(LOG_ERR, "wayland: post-bind roundtrip failed");
        goto err;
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
    cleanup_resources(w);
    g_free(w);
    return NULL;
}

void vdagent_wayland_destroy(VDAgentWayland *w)
{
    if (w == NULL)
        return;
    cleanup_resources(w);
    g_free(w);
}

void vdagent_wayland_clipboard_grab(VDAgentWayland *w, guint sel_id,
                                    guint32 *types, guint n_types)
{
    /* TODO: implemented in Feature 4 */
}

/* Drain `w->current_offer` for `mime` via a fresh pipe. Returns a heap-owned
 * GBytes (caller frees with g_bytes_unref) or NULL on failure or empty read. */
static GBytes *receive_offer(VDAgentWayland *w, const gchar *mime)
{
    int fds[2];
    GByteArray *buf;
    guint8 chunk[4096];
    ssize_t n;
    GError *err = NULL;

    if (!g_unix_open_pipe(fds, FD_CLOEXEC, &err)) {
        syslog(LOG_ERR, "wayland: pipe(): %s", err->message);
        g_error_free(err);
        return NULL;
    }

    ext_data_control_offer_v1_receive(w->current_offer, mime, fds[1]);
    /* Push the receive request out and immediately drop our copy of the
     * write end so read() returns EOF once the source closes its dup. */
    wl_display_flush(w->display);
    close(fds[1]);

    buf = g_byte_array_new();
    while ((n = read(fds[0], chunk, sizeof(chunk))) > 0)
        g_byte_array_append(buf, chunk, n);
    close(fds[0]);

    if (n < 0) {
        syslog(LOG_ERR, "wayland: read from offer pipe: %s", strerror(errno));
        g_byte_array_free(buf, TRUE);
        return NULL;
    }
    if (buf->len == 0) {
        g_byte_array_free(buf, TRUE);
        return NULL;
    }
    return g_byte_array_free_to_bytes(buf);
}

static void reply_clipboard_none(VDAgentWayland *w, guint sel_id)
{
    udscs_write(w->vdagentd, VDAGENTD_CLIPBOARD_DATA, sel_id,
                VD_AGENT_CLIPBOARD_NONE, NULL, 0);
}

void vdagent_wayland_clipboard_request(VDAgentWayland *w, guint sel_id, guint type)
{
    const gchar *mime;
    GPtrArray *mimes;
    GBytes *bytes;

    if (sel_id != VD_AGENT_CLIPBOARD_SELECTION_CLIPBOARD || w->current_offer == NULL) {
        reply_clipboard_none(w, sel_id);
        return;
    }

    mimes = offer_mimes(w->current_offer);
    mime = mimes ? canonical_mime_for_type(type, mimes) : NULL;
    if (mime == NULL) {
        if (w->debug)
            syslog(LOG_DEBUG,
                   "wayland: REQUEST type=%u not advertised by current offer",
                   type);
        reply_clipboard_none(w, sel_id);
        return;
    }

    bytes = receive_offer(w, mime);
    if (bytes == NULL) {
        reply_clipboard_none(w, sel_id);
        return;
    }

    gsize len;
    const guint8 *data = g_bytes_get_data(bytes, &len);
    if (w->debug)
        syslog(LOG_DEBUG, "wayland: serving %zu bytes for type=%u (%s)",
               len, type, mime);
    udscs_write(w->vdagentd, VDAGENTD_CLIPBOARD_DATA, sel_id, type,
                data, (uint32_t)len);
    g_bytes_unref(bytes);
}

void vdagent_wayland_clipboard_data(VDAgentWayland *w, guint sel_id, guint type,
                                    guchar *data, guint size)
{
    /* TODO: implemented in Feature 4 */
}

void vdagent_wayland_clipboard_release(VDAgentWayland *w, guint sel_id)
{
    /* TODO: implemented in Feature 4 */
}

void vdagent_wayland_set_monitor_config(VDAgentWayland *w,
                                        VDAgentMonitorsConfig *mon_config)
{
    /* TODO: implemented in Feature 5 */
}

#endif /* WITH_WAYLAND */
