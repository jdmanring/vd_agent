/*  wayland.h - native Wayland backend header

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

#ifndef __VDAGENT_WAYLAND_H
#define __VDAGENT_WAYLAND_H

#ifdef WITH_WAYLAND

#include <glib.h>
#include <spice/vd_agent.h>

#include "udscs.h"

typedef struct VDAgentWayland VDAgentWayland;

/* Returns TRUE if a Wayland session is reachable (WAYLAND_DISPLAY set and a
 * compositor is listening). Doesn't allocate. */
gboolean vdagent_wayland_session_active(void);

VDAgentWayland *vdagent_wayland_create(UdscsConnection *vdagentd, int debug);
void vdagent_wayland_destroy(VDAgentWayland *w);

void vdagent_wayland_clipboard_grab(VDAgentWayland *w, guint sel_id,
                                    guint32 *types, guint n_types);
void vdagent_wayland_clipboard_request(VDAgentWayland *w, guint sel_id, guint type);
void vdagent_wayland_clipboard_data(VDAgentWayland *w, guint sel_id, guint type,
                                    guchar *data, guint size);
void vdagent_wayland_clipboard_release(VDAgentWayland *w, guint sel_id);
void vdagent_wayland_set_monitor_config(VDAgentWayland *w,
                                        VDAgentMonitorsConfig *mon_config);

#endif /* WITH_WAYLAND */

#endif /* __VDAGENT_WAYLAND_H */
