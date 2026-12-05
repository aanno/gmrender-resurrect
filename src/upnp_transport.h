/* upnp_transport.h - UPnP AVTransport definitions
 *
 * Copyright (C) 2005   Ivo Clarysse
 *
 * This file is part of GMediaRender.
 *
 * GMediaRender is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * GMediaRender is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Library General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with GMediaRender; if not, write to the Free Software 
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, 
 * MA 02110-1301, USA.
 *
 */

#ifndef _UPNP_TRANSPORT_H
#define _UPNP_TRANSPORT_H

#include "variable-container.h"

struct service;
struct upnp_device;

struct service *upnp_transport_get_service(void);
void upnp_transport_init(struct upnp_device *);

// Register a callback to get informed when variables change. This should
// return quickly.
void upnp_transport_register_variable_listener(variable_change_listener_t cb,
						       void *userdata);

// An observer learns which AVTransport actions a control point sent to this
// renderer, e.g. to pass them on to other renderers (see upnp_relay.h). The
// transport itself knows nothing about what an observer does with them.
//
// Each callback is optional (NULL: not interested). It is called after the
// action was carried out here, and only if it succeeded; the arguments are the
// action's own (meta may be ""). Callbacks run while the transport service is
// locked, in a libupnp thread: they must return quickly (hand the work to a
// thread of their own) and must not call into the transport.
struct transport_observer {
	const char *name;  // for the log
	void (*set_uri)(const char *uri, const char *meta);
	void (*set_next_uri)(const char *uri, const char *meta);
	void (*play)(const char *speed);
	void (*stop)(void);
	void (*pause)(void);
	void (*seek)(const char *unit, const char *target);
};

// Add an observer (kept, not copied). Call before upnp_transport_init().
// Returns 0, or -1 if there are too many.
int upnp_transport_add_observer(const struct transport_observer *observer);

#endif /* _UPNP_TRANSPORT_H */
