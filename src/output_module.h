/* output_module.h - Output module interface definition
 *
 * Copyright (C) 2007   Ivo Clarysse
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

#ifndef _OUTPUT_MODULE_H
#define _OUTPUT_MODULE_H

#include "output.h"

struct output_module {
        const char *shortname;
        const char *description;
	int (*add_options)(GOptionContext *ctx);

	// Commands.
	int (*init)(void);
	void (*set_uri)(const char *uri, output_update_meta_cb_t meta_info);
	void (*set_next_uri)(const char *uri);
	int (*play)(output_transition_cb_t transition_callback);
	int (*stop)(void);
	int (*pause)(void);
	int (*seek)(gint64 position_nanos);

	// parameters
	int (*get_position)(gint64 *track_duration, gint64 *track_pos);
	int (*get_volume)(float *);
	int (*set_volume)(float);
	int (*get_mute)(int *);
	int (*set_mute)(int);

	// Optional: the controller's metadata (from the DIDL) for the URI set
	// next by set_uri / set_next_uri; called before them. Fields may be NULL.
	// (PoC: for the pipewiresink titles stopgap in output_gstreamer.c.)
	void (*set_uri_meta)(const struct SongMetaData *meta);
	void (*set_next_uri_meta)(const struct SongMetaData *meta);

	// Optional: the callback for volume changes that come from the output
	// (not from the controller). (PoC: one volume per room in Snapcast
	// sessions, output_gstreamer.c.)
	void (*set_volume_callback)(output_volume_cb_t callback);

	// Optional: the callback for items the output switched to by itself.
	// (PoC: a room moved to another Snapcast session, output_gstreamer.c.)
	void (*set_uri_callback)(output_uri_cb_t callback);

	// Optional: do Pause and Seek on this renderer already act on every
	// other room that plays along with it?
	//
	// Usually they don't: each room plays its own copy of the media, and a
	// Pause here pauses only this room. But some outputs play a stream
	// that several rooms share and that is controlled in one place, e.g.
	// a Snapcast session: a Pause sent here pauses the session, and with
	// it every room that plays it; a Seek moves all of them.
	//
	// This matters for the relay (upnp_relay.h), which passes this
	// renderer's actions on to other renderers. If Pause and Seek reach
	// them anyway, the relay must not forward them as well: they would
	// act twice (a second seek is an audible glitch). For the same reason
	// a room that joins late doesn't need a Seek to the current position.
	//
	// Returns 1 if Pause and Seek are shared right now (e.g. only while a
	// session plays), else 0. NULL, as for most outputs: never shared,
	// and the relay forwards Pause and Seek.
	int (*controls_are_shared)(void);
};

#endif
