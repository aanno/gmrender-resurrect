/* output.h - Output module frontend
 *
 * Copyright (C) 2007 Ivo Clarysse,  (C) 2012 Henner Zeller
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

#ifndef _OUTPUT_H
#define _OUTPUT_H

#include <glib.h>
#include "song-meta-data.h"

// Feedback for the controlling part what is happening with the
// output.
enum PlayFeedback {
	PLAY_STOPPED,
	PLAY_STARTED_NEXT_STREAM,
	// A Snapcast session was paused or resumed elsewhere (another room or a
	// Snapcast controller); PoC, see snapcast_session.h.
	PLAY_PAUSED,
	PLAY_RESUMED,
};
typedef void (*output_transition_cb_t)(enum PlayFeedback);

// In case the stream gets to know details about the song, this is a
// callback with changes we send back to the controlling layer.
typedef void (*output_update_meta_cb_t)(const struct SongMetaData *);

// The output's volume (a fraction, as for output_set_volume) or mute changed
// by itself, e.g. by a Snapcast controller or the desktop's mixer: the
// controlling layer shows it. (PoC, see output_gstreamer.c.)
typedef void (*output_volume_cb_t)(float volume, int mute);

// The output now plays another item by itself: a Snapcast controller moved
// this room to another session. uri is that item's URL (the session's
// metadata url): the controlling layer shows it. (PoC, see output_gstreamer.c.)
typedef void (*output_uri_cb_t)(const char *uri);

int output_init(const char *shortname);
int output_add_options(GOptionContext *ctx);
void output_dump_modules(void);

int output_loop(void);

void output_set_uri(const char *uri, output_update_meta_cb_t meta_info);
void output_set_next_uri(const char *uri);
// The controller's DIDL metadata for the URI about to be set (call before
// output_set_uri / output_set_next_uri). NULL or empty: none.
void output_set_uri_meta(const char *didl);
void output_set_next_uri_meta(const char *didl);

int output_play(output_transition_cb_t done_callback);
int output_stop(void);
int output_pause(void);
int output_get_position(gint64 *track_dur_nanos, gint64 *track_pos_nanos);
int output_seek(gint64 position_nanos);

int output_get_volume(float *v);
int output_set_volume(float v);
int output_get_mute(int *m);
int output_set_mute(int m);
void output_set_volume_callback(output_volume_cb_t callback);
void output_set_uri_callback(output_uri_cb_t callback);
// Do Pause and Seek act on every room already? See output_module.h.
int output_controls_are_shared(void);

#endif /* _OUTPUT_H */
