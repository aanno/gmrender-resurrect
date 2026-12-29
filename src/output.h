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

#include "song-meta-data.h"
#include <glib.h>

// Feedback for the controlling part what is happening with the
// output.
enum PlayFeedback {
	PLAY_STOPPED,
	PLAY_STARTED_NEXT_STREAM,
	// The output paused or resumed by itself: something in it asked for
	// that (GStreamer: an element posted request-state), e.g. a stream that
	// several rooms share was paused or resumed in another room.
	PLAY_PAUSED,
	PLAY_RESUMED,
	// Whether Pause, Play and Seek are shared changed (see
	// output_shared_controls_medium()).
	PLAY_CONTROLS_CHANGED,
};
typedef void (*output_transition_cb_t)(enum PlayFeedback);

// In case the stream gets to know details about the song, this is a
// callback with changes we send back to the controlling layer.
typedef void (*output_update_meta_cb_t)(const struct SongMetaData *);

// The output was redirected to another item by itself (GStreamer: an element
// posted a redirect, e.g. a source whose multiroom group was moved to another
// stream). The controlling layer treats uri like a new item from its control
// point: it shows it, sets it and plays it.
typedef void (*output_redirect_cb_t)(const char *uri);

// The output's volume (an amplitude fraction, as output_set_volume() takes it)
// or mute changed by itself: another program changed it (a desktop mixer), or
// an element that keeps it in sync elsewhere (a multiroom source following its
// group). The controlling layer shows it to its control points.
typedef void (*output_volume_cb_t)(float fraction, int mute);

int output_init(const char *shortname);
// The renderer's friendly name and UUID, for outputs that use them; call after
// output_init().
void output_set_identity(const char *friendly_name, const char *uuid);
// While Pause, Play and Seek act on every room that plays along: the value to
// report as PlaybackStorageMedium (free it with g_free()); else NULL. See
// output_module.h.
char *output_shared_controls_medium(void);
// The controlling layer's callback for redirects, and the call for output modules.
void output_set_redirect_callback(output_redirect_cb_t callback);
void output_redirect(const char *uri);
// The controlling layer's callback for volume changes, and the call for output
// modules. Changes by output_set_volume()/output_set_mute() may come back.
void output_set_volume_callback(output_volume_cb_t callback);
void output_volume_changed(float fraction, int mute);
int output_add_options(GOptionContext *ctx);
void output_dump_modules(void);

int output_loop(void);

// Whether the output can play uri (its scheme), after output_init(). Without
// the module's can_play_uri hook: yes.
int output_can_play_uri(const char *uri);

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

#endif /* _OUTPUT_H */
