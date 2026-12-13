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

#include <glib.h>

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

	// Optional: can this output play uri (e.g. does it handle its scheme)?
	// Asked before a representation offered by the media server replaces
	// the controller's URL (representation.h). NULL: any URI is tried.
	int (*can_play_uri)(const char *uri);

	// Optional: the renderer's identity, its friendly name and UUID, for
	// outputs that pass it on (e.g. to a source that names itself on a
	// multiroom server). Called once, after init.
	void (*set_identity)(const char *friendly_name, const char *uuid);

	// Optional: do Pause, Play and Seek on this renderer act on every room
	// that plays along with it right now? Usually not: each room plays its
	// own copy of the media. But a stream that several rooms share and that
	// is controlled in one place (e.g. a Snapcast session) pauses, resumes
	// and seeks for all of them. A control point that passes this
	// renderer's actions on to other renderers must then not forward Pause
	// and Seek as well: they would act twice.
	//
	// Returns the value to report as PlaybackStorageMedium while they are
	// shared (newly allocated), or NULL: not shared. A NULL function, as
	// for most outputs: never shared.
	char *(*shared_controls_medium)(void);

	// Optional: the controller's metadata (from the DIDL) for the URI set
	// next by set_uri / set_next_uri; called before them. Fields may be NULL.
	// (PoC: for the pipewiresink titles stopgap in output_gstreamer.c.)
	void (*set_uri_meta)(const struct SongMetaData *meta);
	void (*set_next_uri_meta)(const struct SongMetaData *meta);
};

#endif
