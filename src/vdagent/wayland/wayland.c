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

#define dbg(w, ...) \
    do { if ((w)->debug) syslog(LOG_DEBUG, __VA_ARGS__); } while (0)

/* Defensive caps on payloads from the daemon socket and compositor pipe.
 * Well above any realistic clipboard payload, just bounded. */
#define MAX_CLIPBOARD_TYPES  32
#define MAX_CLIPBOARD_BYTES  (64 * 1024 * 1024)

/* mime ↔ SPICE clipboard type mapping. Same set as clipboard.c's atom2agent.
 * The first entry for any type is the canonical mime we use when we need to
 * pick one. */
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

static const gchar *canonical_mime_for_type(guint32 type, GPtrArray *mimes)
{
    for (gsize i = 0; i < G_N_ELEMENTS(mime2type); i++) {
        if (mime2type[i].type != type)
            continue;
        for (guint j = 0; j < mimes->len; j++) {
            if (!g_ascii_strcasecmp(g_ptr_array_index(mimes, j), mime2type[i].mime))
                return mime2type[i].mime;
        }
    }
    return NULL;
}

static guint32 spice_type_for_mime(const gchar *mime)
{
    for (gsize i = 0; i < G_N_ELEMENTS(mime2type); i++) {
        if (!g_ascii_strcasecmp(mime, mime2type[i].mime))
            return mime2type[i].type;
    }
    return VD_AGENT_CLIPBOARD_NONE;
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

    /* Most recently committed guest-side clipboard offer; mime list lives in
     * its wl_proxy user_data. NULL when the guest clipboard is empty. */
    struct ext_data_control_offer_v1 *current_offer;

    /* Source we install on the device to expose host-owned clipboard data
     * to guest applications. NULL when we don't own the clipboard. */
    struct ext_data_control_source_v1 *current_source;

    /* TRUE while our source is the active selection. Used to discard the
     * `selection` event the compositor echoes back to us when we install
     * our own source — without this guard we'd misread it as a guest copy
     * and bounce a phantom GRAB to the daemon. */
    gboolean we_own_clipboard;

    /* In-flight paste request: when source.send fires we forward a
     * VDAGENTD_CLIPBOARD_REQUEST and stash the write-end fd here; the DATA
     * reply later writes the bytes and closes it. -1 = idle. Concurrent
     * pastes are serialized: a second send while one is pending closes its
     * fd immediately. */
    int     pending_send_fd;
    guint32 pending_send_sel;
    guint32 pending_send_type;

    /* Tracked output mode. `width`/`height` are what we last reported;
     * `pending_*` are staged from wl_output Mode events and committed on Done. */
    int32_t width, height;
    int32_t pending_width, pending_height;

    GIOChannel *channel;
    guint       watch_id;
};

/* wl_output ----------------------------------------------------------- */

static void send_resolution(VDAgentWayland *w)
{
    struct vdagentd_guest_xorg_resolution res = {
        .width = w->width, .height = w->height,
        .x = 0, .y = 0, .display_id = 0,
    };
    udscs_write(w->vdagentd, VDAGENTD_GUEST_XORG_RESOLUTION,
                w->width, w->height, (uint8_t *)&res, sizeof(res));
    dbg(w, "wayland: reported resolution %dx%d", w->width, w->height);
}

static void output_mode(void *data, struct wl_output *output, uint32_t flags,
                        int32_t width, int32_t height, int32_t refresh)
{
    VDAgentWayland *w = data;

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

static void output_geometry(void *d, struct wl_output *o, int32_t x, int32_t y,
    int32_t pw, int32_t ph, int32_t sub, const char *make, const char *model,
    int32_t transform) {}
static void output_scale(void *d, struct wl_output *o, int32_t f) {}
static void output_name(void *d, struct wl_output *o, const char *n) {}
static void output_description(void *d, struct wl_output *o, const char *desc) {}

static const struct wl_output_listener output_listener = {
    .geometry    = output_geometry,
    .mode        = output_mode,
    .done        = output_done,
    .scale       = output_scale,
    .name        = output_name,
    .description = output_description,
};

/* ext_data_control_offer_v1 ------------------------------------------- */

/* Each offer carries its own GPtrArray of mimes as the listener data —
 * `wl_proxy_add_listener` writes the data argument as the proxy's
 * user_data, so wl_proxy_get_user_data() reads it back. We don't destroy
 * offers eagerly: at bind time the compositor sends both clipboard and
 * primary selection back-to-back, and a stray destroy of one would race
 * with the still-queued selection event for the other. Offers are torn
 * down when the matching selection/primary_selection event arrives, or
 * when superseded by a later selection. */

static GPtrArray *offer_mimes(struct ext_data_control_offer_v1 *o)
{
    return wl_proxy_get_user_data((struct wl_proxy *)o);
}

static void offer_destroy_with_mimes(struct ext_data_control_offer_v1 *o)
{
    if (o == NULL)
        return;
    GPtrArray *mimes = offer_mimes(o);
    if (mimes)
        g_ptr_array_unref(mimes);
    ext_data_control_offer_v1_destroy(o);
}

static void offer_offer(void *data, struct ext_data_control_offer_v1 *offer,
                        const char *mime_type)
{
    g_ptr_array_add((GPtrArray *)data, g_strdup(mime_type));
}

static const struct ext_data_control_offer_v1_listener offer_listener = {
    .offer = offer_offer,
};

/* ext_data_control_device_v1 ------------------------------------------ */

static void device_data_offer(void *data, struct ext_data_control_device_v1 *device,
                              struct ext_data_control_offer_v1 *id)
{
    GPtrArray *mimes = g_ptr_array_new_with_free_func(g_free);
    ext_data_control_offer_v1_add_listener(id, &offer_listener, mimes);
}

/* Build a SPICE-type array from an offer's mimes, in mime2type order, with
 * each type appearing at most once. Returns NULL if no type matches. */
static GArray *types_from_mimes(GPtrArray *mimes)
{
    gboolean seen[VD_AGENT_CLIPBOARD_IMAGE_JPG + 1] = { 0 };
    GArray *types = g_array_new(FALSE, FALSE, sizeof(guint32));

    for (gsize i = 0; i < G_N_ELEMENTS(mime2type); i++) {
        guint32 t = mime2type[i].type;
        if (t > VD_AGENT_CLIPBOARD_IMAGE_JPG || seen[t])
            continue;
        for (guint j = 0; j < mimes->len; j++) {
            if (!g_ascii_strcasecmp(g_ptr_array_index(mimes, j), mime2type[i].mime)) {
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

    if (w->current_offer != NULL && w->current_offer != id) {
        offer_destroy_with_mimes(w->current_offer);
        w->current_offer = NULL;
    }
    if (id == NULL)
        return;

    if (w->we_own_clipboard) {
        /* Echo of our own set_selection — discard, don't bounce a GRAB. */
        offer_destroy_with_mimes(id);
        return;
    }

    w->current_offer = id;
    GPtrArray *mimes = offer_mimes(id);
    GArray *types = (mimes && mimes->len) ? types_from_mimes(mimes) : NULL;
    if (types == NULL) {
        dbg(w, "wayland: guest selection has no supported mime");
        return;
    }
    syslog(LOG_INFO, "wayland: guest selection changed, GRAB %u type(s)", types->len);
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
    if (w->device == device) {
        ext_data_control_device_v1_destroy(w->device);
        w->device = NULL;
    }
}

static void device_primary_selection(void *data,
                                     struct ext_data_control_device_v1 *device,
                                     struct ext_data_control_offer_v1 *id)
{
    /* Primary selection is intentionally not forwarded; just clean up. */
    if (id != NULL)
        offer_destroy_with_mimes(id);
}

static const struct ext_data_control_device_v1_listener device_listener = {
    .data_offer        = device_data_offer,
    .selection         = device_selection,
    .finished          = device_finished,
    .primary_selection = device_primary_selection,
};

/* ext_data_control_source_v1 ------------------------------------------ */

static void close_pending_send(VDAgentWayland *w)
{
    if (w->pending_send_fd >= 0) {
        close(w->pending_send_fd);
        w->pending_send_fd = -1;
    }
}

static void release_source(VDAgentWayland *w)
{
    close_pending_send(w);
    w->we_own_clipboard = FALSE;
    g_clear_pointer(&w->current_source, ext_data_control_source_v1_destroy);
}

static void source_send(void *data, struct ext_data_control_source_v1 *source,
                        const char *mime_type, int32_t fd)
{
    VDAgentWayland *w = data;
    guint32 type = spice_type_for_mime(mime_type);

    if (type == VD_AGENT_CLIPBOARD_NONE) {
        dbg(w, "wayland: source.send for unknown mime %s", mime_type);
        close(fd);
        return;
    }
    if (w->pending_send_fd >= 0) {
        dbg(w, "wayland: source.send for %s while previous is pending, dropping",
            mime_type);
        close(fd);
        return;
    }

    w->pending_send_fd   = fd;
    w->pending_send_sel  = VD_AGENT_CLIPBOARD_SELECTION_CLIPBOARD;
    w->pending_send_type = type;
    dbg(w, "wayland: source.send %s -> REQUEST type=%u", mime_type, type);
    udscs_write(w->vdagentd, VDAGENTD_CLIPBOARD_REQUEST,
                VD_AGENT_CLIPBOARD_SELECTION_CLIPBOARD, type, NULL, 0);
}

static void source_cancelled(void *data, struct ext_data_control_source_v1 *source)
{
    VDAgentWayland *w = data;

    dbg(w, "wayland: source cancelled");
    if (w->current_source == source)
        release_source(w);
    else
        close_pending_send(w);
}

static const struct ext_data_control_source_v1_listener source_listener = {
    .send      = source_send,
    .cancelled = source_cancelled,
};

/* Registry & event loop ----------------------------------------------- */

static void registry_global(void *data, struct wl_registry *registry,
                            uint32_t name, const char *interface, uint32_t version)
{
    VDAgentWayland *w = data;

    if (strcmp(interface, wl_seat_interface.name) == 0 && w->seat == NULL) {
        w->seat = wl_registry_bind(registry, name, &wl_seat_interface, MIN(version, 1));
    } else if (strcmp(interface, wl_output_interface.name) == 0 && w->output == NULL) {
        w->output = wl_registry_bind(registry, name, &wl_output_interface, MIN(version, 2));
        wl_output_add_listener(w->output, &output_listener, w);
    } else if (strcmp(interface, ext_data_control_manager_v1_interface.name) == 0
               && w->data_control == NULL) {
        w->data_control = wl_registry_bind(registry, name,
                                           &ext_data_control_manager_v1_interface,
                                           MIN(version, 1));
    }
}

static void registry_global_remove(void *d, struct wl_registry *r, uint32_t n) {}

static const struct wl_registry_listener registry_listener = {
    .global        = registry_global,
    .global_remove = registry_global_remove,
};

static gboolean wayland_io_cb(GIOChannel *source, GIOCondition cond, gpointer data)
{
    VDAgentWayland *w = data;

    if (cond & (G_IO_ERR | G_IO_HUP)) {
        syslog(LOG_ERR, "wayland: display fd error/hup, terminating");
        return G_SOURCE_REMOVE;
    }
    /* Standard wayland-client read pattern: drain anything queued, read the
     * fd, dispatch, flush any requests we generated. */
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

/* Public API ---------------------------------------------------------- */

static void cleanup_resources(VDAgentWayland *w)
{
    if (w->watch_id) {
        g_source_remove(w->watch_id);
        w->watch_id = 0;
    }
    close_pending_send(w);
    g_clear_pointer(&w->channel,        g_io_channel_unref);
    g_clear_pointer(&w->current_offer,  offer_destroy_with_mimes);
    g_clear_pointer(&w->current_source, ext_data_control_source_v1_destroy);
    g_clear_pointer(&w->device,         ext_data_control_device_v1_destroy);
    g_clear_pointer(&w->data_control,   ext_data_control_manager_v1_destroy);
    g_clear_pointer(&w->seat,           wl_seat_destroy);
    g_clear_pointer(&w->output,         wl_output_destroy);
    g_clear_pointer(&w->registry,       wl_registry_destroy);
    g_clear_pointer(&w->display,        wl_display_disconnect);
}

gboolean vdagent_wayland_session_active(void)
{
    const char *env = getenv("WAYLAND_DISPLAY");
    return env != NULL && env[0] != '\0';
}

VDAgentWayland *vdagent_wayland_create(UdscsConnection *vdagentd, int debug)
{
    VDAgentWayland *w = g_new0(VDAgentWayland, 1);
    w->vdagentd = vdagentd;
    w->debug = debug;
    w->pending_send_fd = -1;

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
        syslog(LOG_ERR, "wayland: compositor does not advertise %s",
               ext_data_control_manager_v1_interface.name);
        goto err;
    }
    if (w->seat == NULL) {
        syslog(LOG_ERR, "wayland: compositor advertised no wl_seat");
        goto err;
    }
    w->device = ext_data_control_manager_v1_get_data_device(w->data_control, w->seat);
    if (w->device == NULL) {
        syslog(LOG_ERR, "wayland: failed to obtain data-control device");
        goto err;
    }
    ext_data_control_device_v1_add_listener(w->device, &device_listener, w);

    if (w->output == NULL)
        syslog(LOG_WARNING, "wayland: compositor advertised no wl_output");

    /* Second roundtrip: wl_output Mode/Done and any current selection arrive. */
    if (wl_display_roundtrip(w->display) < 0) {
        syslog(LOG_ERR, "wayland: post-bind roundtrip failed");
        goto err;
    }

    /* Hand the display fd to the GMainLoop. */
    w->channel = g_io_channel_unix_new(wl_display_get_fd(w->display));
    if (w->channel == NULL) {
        syslog(LOG_ERR, "wayland: failed to create GIOChannel");
        goto err;
    }
    g_io_channel_set_encoding(w->channel, NULL, NULL);
    w->watch_id = g_io_add_watch(w->channel, G_IO_IN | G_IO_ERR | G_IO_HUP,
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
    guint advertised = 0;

    if (sel_id != VD_AGENT_CLIPBOARD_SELECTION_CLIPBOARD)
        return;
    if (w->data_control == NULL || w->device == NULL)
        return;
    if (n_types > MAX_CLIPBOARD_TYPES) {
        syslog(LOG_WARNING, "wayland: host GRAB with %u types, capping at %u",
               n_types, MAX_CLIPBOARD_TYPES);
        n_types = MAX_CLIPBOARD_TYPES;
    }

    release_source(w);

    w->current_source = ext_data_control_manager_v1_create_data_source(w->data_control);
    if (w->current_source == NULL) {
        syslog(LOG_ERR, "wayland: create_data_source failed");
        return;
    }
    ext_data_control_source_v1_add_listener(w->current_source, &source_listener, w);

    for (guint i = 0; i < n_types; i++) {
        for (gsize j = 0; j < G_N_ELEMENTS(mime2type); j++) {
            if (mime2type[j].type == types[i]) {
                ext_data_control_source_v1_offer(w->current_source, mime2type[j].mime);
                advertised++;
            }
        }
    }
    if (advertised == 0) {
        dbg(w, "wayland: host GRAB with no supported types, dropping");
        g_clear_pointer(&w->current_source, ext_data_control_source_v1_destroy);
        return;
    }

    w->we_own_clipboard = TRUE;
    ext_data_control_device_v1_set_selection(w->device, w->current_source);
    wl_display_flush(w->display);
    syslog(LOG_INFO, "wayland: host GRAB, offering %u mime(s) for %u type(s)",
           advertised, n_types);
}

void vdagent_wayland_clipboard_data(VDAgentWayland *w, guint sel_id, guint type,
                                    guchar *data, guint size)
{
    ssize_t written = 0;

    if (w->pending_send_fd < 0)
        return; /* stray reply */
    if (sel_id != w->pending_send_sel || type != w->pending_send_type) {
        dbg(w, "wayland: DATA sel=%u type=%u doesn't match pending sel=%u type=%u",
            sel_id, type, w->pending_send_sel, w->pending_send_type);
        close_pending_send(w);
        return;
    }
    if (size > MAX_CLIPBOARD_BYTES) {
        syslog(LOG_WARNING, "wayland: DATA payload %u exceeds %u byte cap, dropping",
               size, MAX_CLIPBOARD_BYTES);
        close_pending_send(w);
        return;
    }

    if (type != VD_AGENT_CLIPBOARD_NONE && size > 0) {
        while (written < (ssize_t)size) {
            ssize_t n = write(w->pending_send_fd, data + written, size - written);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                syslog(LOG_ERR, "wayland: write to send fd: %s", strerror(errno));
                break;
            }
            written += n;
        }
        dbg(w, "wayland: served %zd/%u bytes for type=%u", written, size, type);
    }
    close_pending_send(w);
}

void vdagent_wayland_clipboard_release(VDAgentWayland *w, guint sel_id)
{
    if (sel_id != VD_AGENT_CLIPBOARD_SELECTION_CLIPBOARD || w->current_source == NULL)
        return;
    if (w->device)
        ext_data_control_device_v1_set_selection(w->device, NULL);
    release_source(w);
    if (w->display)
        wl_display_flush(w->display);
}

/* Drain `w->current_offer` for `mime` via a fresh pipe. */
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
    /* Push the request out and drop our write end so read() sees EOF. */
    wl_display_flush(w->display);
    close(fds[1]);

    buf = g_byte_array_new();
    while ((n = read(fds[0], chunk, sizeof(chunk))) > 0) {
        if (buf->len + (gsize)n > MAX_CLIPBOARD_BYTES) {
            syslog(LOG_WARNING, "wayland: offer for %s exceeds %u byte cap, truncating",
                   mime, MAX_CLIPBOARD_BYTES);
            break;
        }
        g_byte_array_append(buf, chunk, n);
    }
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

void vdagent_wayland_clipboard_request(VDAgentWayland *w, guint sel_id, guint type)
{
    const gchar *mime;
    GPtrArray *mimes;
    GBytes *bytes;

    if (sel_id != VD_AGENT_CLIPBOARD_SELECTION_CLIPBOARD || w->current_offer == NULL)
        goto reply_none;

    mimes = offer_mimes(w->current_offer);
    mime = mimes ? canonical_mime_for_type(type, mimes) : NULL;
    if (mime == NULL) {
        dbg(w, "wayland: REQUEST type=%u not advertised by current offer", type);
        goto reply_none;
    }

    bytes = receive_offer(w, mime);
    if (bytes == NULL)
        goto reply_none;

    gsize len;
    const guint8 *data = g_bytes_get_data(bytes, &len);
    dbg(w, "wayland: serving %zu bytes for type=%u (%s)", len, type, mime);
    udscs_write(w->vdagentd, VDAGENTD_CLIPBOARD_DATA, sel_id, type,
                data, (uint32_t)len);
    g_bytes_unref(bytes);
    return;

reply_none:
    udscs_write(w->vdagentd, VDAGENTD_CLIPBOARD_DATA, sel_id,
                VD_AGENT_CLIPBOARD_NONE, NULL, 0);
}

/* Monitors config ----------------------------------------------------- */

static gboolean spawn_compositor_cmd(const gchar *prog, gchar **argv)
{
    GError *err = NULL;
    if (g_spawn_async(NULL, argv, NULL,
                      G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL
                          | G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, NULL, &err))
        return TRUE;
    syslog(LOG_WARNING, "wayland: failed to spawn %s: %s", prog, err->message);
    g_error_free(err);
    return FALSE;
}

void vdagent_wayland_set_monitor_config(VDAgentWayland *w,
                                        VDAgentMonitorsConfig *mon_config)
{
    uint32_t width, height;

    if (mon_config == NULL || mon_config->num_of_monitors == 0)
        return;

    /* First-monitor only. SPICE display index → compositor output name is
     * compositor-specific (Hyprland's "DP-1", sway's "HEADLESS-1", ...) and
     * deferred until someone has a multi-head SPICE guest to test against. */
    width  = mon_config->monitors[0].width;
    height = mon_config->monitors[0].height;
    if (width == 0 || height == 0)
        return;

    syslog(LOG_INFO, "wayland: host requests resize to %ux%u", width, height);

    if (g_getenv("HYPRLAND_INSTANCE_SIGNATURE") != NULL) {
        gchar *spec = g_strdup_printf(",%ux%u@60,0x0,1", width, height);
        gchar *argv[] = { "hyprctl", "keyword", "monitor", spec, NULL };
        gboolean ok = spawn_compositor_cmd("hyprctl", argv);
        g_free(spec);
        if (ok)
            return;
    }
    if (g_getenv("SWAYSOCK") != NULL) {
        gchar *mode = g_strdup_printf("%ux%u", width, height);
        gchar *argv[] = { "swaymsg", "output", "*", "mode", mode, NULL };
        gboolean ok = spawn_compositor_cmd("swaymsg", argv);
        g_free(mode);
        if (ok)
            return;
    }
    syslog(LOG_DEBUG, "wayland: MONITORS_CONFIG %ux%u — no supported compositor backend",
           width, height);
}

#endif /* WITH_WAYLAND */
