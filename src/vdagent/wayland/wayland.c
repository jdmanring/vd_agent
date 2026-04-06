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

#include <wayland-client.h>

#include "ext-data-control-v1-protocol.h"
#include "vdagentd-proto.h"
#include "wayland.h"

struct VDAgentWayland {
    UdscsConnection *vdagentd;
    int              debug;
    /* TODO: wl_display, wl_seat, wl_output, ext_data_control_manager_v1,
     * resolution tracking, in-flight clipboard source/offer state. */
};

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

    syslog(LOG_INFO, "wayland: backend stub created (no behaviour wired yet)");
    return w;
}

void vdagent_wayland_destroy(VDAgentWayland *w)
{
    if (w == NULL)
        return;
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
