/* output_gstreamer.c - Output module for GStreamer
 *
 * Copyright (C) 2005-2007   Ivo Clarysse
 *
 * Adapted to gstreamer-0.10 2006 David Siorpaes
 * Adapted to output to snapcast 2017 Daniel Jäcksch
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

#ifdef HAVE_CONFIG_H
#include "config.h"
#endif

#include <assert.h>
#include <glib.h>
#include <gst/gst.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "logging.h"
#include "output_gstreamer.h"
#include "output_module.h"
#include "song-meta-data.h"
#include "upnp_connmgr.h"

static double buffer_duration = 0.0; /* Buffer disbled by default, see #182 */

static void scan_mime_list(void)
{
	GstRegistry* registry = NULL;

#if (GST_VERSION_MAJOR < 1)
	registry = gst_registry_get_default();
#else
	registry = gst_registry_get();
#endif

	// Fetch a list of all element factories
	GList* features =
		gst_registry_get_feature_list(registry, GST_TYPE_ELEMENT_FACTORY);

	// Save a copy of the list root so we can properly free later
	GList* root = features;

	while (features != NULL) {
		GstPluginFeature* feature = GST_PLUGIN_FEATURE(features->data);

		// Advance list
		features = g_list_next(features);

		// Better be an element factory
		assert(GST_IS_ELEMENT_FACTORY(feature));

		GstElementFactory* factory = GST_ELEMENT_FACTORY(feature);

		// Ignore elements without pads
		if (gst_element_factory_get_num_pad_templates(factory) == 0) continue;

		// Fetch a list of all pads
		const GList* pads = gst_element_factory_get_static_pad_templates(factory);

		while (pads) {
			GstStaticPadTemplate* padTemplate = (GstStaticPadTemplate*)pads->data;

			// Advance list
			pads = g_list_next(pads);

			// Skip pads that aren't sinks
			if (padTemplate->direction != GST_PAD_SINK) continue;

			// This is literally all known pad presences so it should be OK!
			assert(padTemplate->presence == GST_PAD_ALWAYS ||
				   padTemplate->presence == GST_PAD_SOMETIMES ||
				   padTemplate->presence == GST_PAD_REQUEST);

			GstCaps* capabilities = gst_static_caps_get(&padTemplate->static_caps);

			// Skip capabilities that tell us nothing
			if (capabilities == NULL) {
				continue;
			}
			if (gst_caps_is_any(capabilities) ||
			    gst_caps_is_empty(capabilities)) {
				gst_caps_unref(capabilities);
				continue;
			}

			for (guint i = 0; i < gst_caps_get_size(capabilities); i++) {
				GstStructure* structure = gst_caps_get_structure(capabilities, i);

				register_mime_type(gst_structure_get_name(structure));
			}

			gst_caps_unref(capabilities);
		}
	}

	// Free any allocated memory
	gst_plugin_feature_list_free(root);

	// There seem to be all kinds of mime types out there that start with
	// "audio/" but are not explicitly supported by gstreamer. Let's just
	// tell the controller that we can handle everything "audio/*" and hope
	// for the best.
	register_mime_type("audio/*");
}

static GstElement *player_ = NULL;
static char *gsuri_ = NULL;         // locally strdup()ed
static char *gs_next_uri_ = NULL;   // locally strdup()ed
static struct SongMetaData song_meta_;

static output_transition_cb_t play_trans_callback_ = NULL;
static output_update_meta_cb_t meta_update_callback_ = NULL;

struct track_time_info {
	gint64 duration;
	gint64 position;
};
static struct track_time_info last_known_time_ = {0, 0};

// A seek that came while the stream was starting (-1: none). Until data flows,
// playbin's decodebin hasn't linked the source to the sink yet, so a seek
// fails there; a control point that seeks right after Play (e.g. BubbleUPnP
// resuming an item) would lose it, while the transport already shows the
// target. Kept and tried again every 100 ms (seek_pending()), up to 3 s; a
// new track or Stop drops it. Not at GST_MESSAGE_STREAM_START: with a live
// source (snapsrc), a seek still failed there; the 4th try (~400 ms) worked.
static gint64 pending_seek_nanos_ = -1;
static guint pending_seek_timer_ = 0;     // its retry timer, 0: none
static guint pending_seek_tries_ = 0;

static void drop_pending_seek(void) {
	pending_seek_nanos_ = -1;
	if (pending_seek_timer_ != 0) {
		g_source_remove(pending_seek_timer_);
		pending_seek_timer_ = 0;
	}
}

static GstState get_current_player_state() {
	GstState state = GST_STATE_PLAYING;
	GstState pending = GST_STATE_NULL;
	gst_element_get_state(player_, &state, &pending, 0);
	return state;
}

// Whether Pause, Play and Seek on the playing item reach other rooms too, as
// the source says with the element message "transport-controls" (fields
// "shared", boolean, and the optional "playback-medium", the value to report
// as PlaybackStorageMedium; the convention: gstreamer-snapcast-rs
// docs/snapsrc-session-control.md, convention 5). NULL: not shared. Reset for
// every new URI; read from libupnp's threads, hence the lock.
static GMutex shared_medium_lock_;
static char *shared_medium_ = NULL;

// Returns whether it changed.
static gboolean set_shared_medium(const char *medium) {
	g_mutex_lock(&shared_medium_lock_);
	gboolean changed = g_strcmp0(shared_medium_, medium) != 0;
	if (changed) {
		g_free(shared_medium_);
		shared_medium_ = g_strdup(medium);
	}
	g_mutex_unlock(&shared_medium_lock_);
	return changed;
}

static char *output_gstreamer_shared_controls_medium(void) {
	g_mutex_lock(&shared_medium_lock_);
	char *medium = g_strdup(shared_medium_);
	g_mutex_unlock(&shared_medium_lock_);
	return medium;
}

static void on_transport_controls(const GstStructure *s, const char *src) {
	gboolean shared = FALSE;
	gst_structure_get_boolean(s, "shared", &shared);
	const char *medium = gst_structure_get_string(s, "playback-medium");
	if (shared && (medium == NULL || *medium == '\0'))
		medium = "NETWORK";
	if (shared)
		Log_info("gstreamer", "%s: transport controls shared, "
			 "PlaybackStorageMedium %s", src, medium);
	else
		Log_info("gstreamer", "%s: transport controls not shared", src);
	if (set_shared_medium(shared ? medium : NULL) && play_trans_callback_)
		play_trans_callback_(PLAY_CONTROLS_CHANGED);
}

/* PoC stopgap, off by default: --gstout-pipewire-titles (gstreamer-snapcast-rs
 * docs/pipewire.md, section 1). It works around a missing feature of another
 * project's element; remove it once pipewiresink handles tags (a patch for
 * PipeWire is planned there, section 2).
 *
 * pipewiresink (PipeWire 1.6) ignores tag events, so desktop mixers
 * (pavucontrol) show no track title for it, while pulsesink turns the tags
 * into its stream's properties. As a workaround, the controller's title and
 * artist go into the sink's "stream-properties" (media.title, media.artist)
 * before each track:
 * - pipewiresink reads "stream-properties" only when it creates its PipeWire
 *   stream, on NULL -> READY. So for a new track the pipeline goes down to
 *   NULL instead of READY (reset_for_new_track()): a new PipeWire connection
 *   per track, and a slightly slower start.
 * - The title comes from the DIDL of SetAVTransportURI/SetNextAVTransportURI
 *   (the output API's set_uri_meta hooks), because the sink's stream is
 *   created before the media (or a Snapcast session) has sent any tags.
 * - pavucontrol shows neither media.title nor media.artist, only
 *   "application.name: media.name" (host test 16). So the title goes into
 *   media.name too ("Title – Artist"), as pulsesink does. That is safe only
 *   because the stream also gets an application.name (the sink's client-name,
 *   unless the user gave one in stream-properties): WirePlumber saves a
 *   stream's volume and output under the first of media.role, application.id,
 *   application.name, media.name, node.name it has (state-stream.lua,
 *   formKey). Without application.name the key would be media.name and follow
 *   the title, and every track would start at a default volume and output.
 *   Turning the switch on moves the room's saved settings once, from
 *   "media.name:<room>" to "application.name:<room>". Other stream-properties
 *   the user gave (e.g. media.role) are kept.
 * - Not on the gapless path (about-to-finish switches the URI without a
 *   state change): there the old title stays until the next track change. */
static gboolean pipewire_titles_ = FALSE;  // the option
static GstElement *pw_sink_ = NULL;        // the pipewiresink, while it applies
static struct SongMetaData pw_meta_;       // title/artist of the current URI
static struct SongMetaData pw_next_meta_;  // ... and of the next URI

// dst = title and artist of src (copied).
static void pw_meta_set(struct SongMetaData *dst,
			const struct SongMetaData *src) {
	SongMetaData_clear(dst);
	dst->title = (src && src->title && *src->title) ? strdup(src->title) : NULL;
	dst->artist = (src && src->artist && *src->artist) ? strdup(src->artist) : NULL;
}

static void output_gstreamer_set_uri_meta(const struct SongMetaData *meta) {
	pw_meta_set(&pw_meta_, meta);
}

static void output_gstreamer_set_next_uri_meta(const struct SongMetaData *meta) {
	pw_meta_set(&pw_next_meta_, meta);
}

// The next URI becomes the current one: so does its metadata.
static void pw_meta_advance(void) {
	pw_meta_set(&pw_meta_, &pw_next_meta_);
	SongMetaData_clear(&pw_next_meta_);
}

static void pw_set_or_remove(GstStructure *props, const char *key,
			     const char *value) {
	if (value != NULL)
		gst_structure_set(props, key, G_TYPE_STRING, value, NULL);
	else
		gst_structure_remove_field(props, key);
}

// Writes the current title and artist into pipewiresink's stream-properties
// (media.title, media.artist, and media.name with an application.name, see
// above). The sink must be in NULL, so that it creates its stream with them.
static void pipewire_titles_apply(void) {
	GstStructure *props = NULL;
	gchar *client_name = NULL;
	g_object_get(G_OBJECT(pw_sink_), "stream-properties", &props,
		     "client-name", &client_name, NULL);
	if (props == NULL)
		props = gst_structure_new_empty("props");
	if (!gst_structure_has_field(props, "application.name") &&
	    client_name != NULL && *client_name)
		gst_structure_set(props, "application.name", G_TYPE_STRING,
				  client_name, NULL);
	pw_set_or_remove(props, "media.title", pw_meta_.title);
	pw_set_or_remove(props, "media.artist", pw_meta_.artist);
	gchar *name = NULL;
	if (gst_structure_has_field(props, "application.name")) {
		if (pw_meta_.title && pw_meta_.artist)
			name = g_strdup_printf("%s \xe2\x80\x93 %s", pw_meta_.title,  // en dash
					       pw_meta_.artist);
		else if (pw_meta_.title)
			name = g_strdup(pw_meta_.title);
		else
			name = g_strdup(client_name);  // NULL: the sink's default
		pw_set_or_remove(props, "media.name", name);
	}
	g_object_set(G_OBJECT(pw_sink_), "stream-properties", props, NULL);
	Log_info("gstreamer", "pipewiresink titles: title '%s', artist '%s', "
		 "media.name '%s'",
		 pw_meta_.title ? pw_meta_.title : "",
		 pw_meta_.artist ? pw_meta_.artist : "",
		 name ? name : "(untouched)");
	g_free(name);
	g_free(client_name);
	gst_structure_free(props);
}

// Before playbin gets a new URI: down to READY, or with the stopgap on, to
// NULL with the new title in place (see above).
static GstStateChangeReturn reset_for_new_track(void) {
	drop_pending_seek();
	if (pw_sink_ == NULL)
		return gst_element_set_state(player_, GST_STATE_READY);
	GstStateChangeReturn result = gst_element_set_state(player_, GST_STATE_NULL);
	pipewire_titles_apply();
	return result;
}

static gint is_pipewiresink(gconstpointer item, gconstpointer unused) {
	(void)unused;
	GstElement *element = GST_ELEMENT(g_value_get_object((const GValue *)item));
	GstElementFactory *factory = gst_element_get_factory(element);
	return (factory != NULL &&
		strcmp(GST_OBJECT_NAME(factory), "pipewiresink") == 0) ? 0 : 1;
}

// The pipewiresink in playbin's audio sink (the element itself, or inside the
// bin of --gstout-audiopipe), with a reference; NULL if there is none.
static GstElement *find_pipewiresink(void) {
	GstElement *sink = NULL;
	GstElement *found = NULL;
	g_object_get(G_OBJECT(player_), "audio-sink", &sink, NULL);
	if (sink == NULL)
		return NULL;
	GValue item = G_VALUE_INIT;
	g_value_init(&item, GST_TYPE_ELEMENT);
	g_value_set_object(&item, sink);
	if (is_pipewiresink(&item, NULL) == 0) {
		found = gst_object_ref(sink);
	} else if (GST_IS_BIN(sink)) {
		GValue match = G_VALUE_INIT;
		GstIterator *it = gst_bin_iterate_recurse(GST_BIN(sink));
		if (gst_iterator_find_custom(it, is_pipewiresink, &match, NULL)) {
			found = GST_ELEMENT(g_value_dup_object(&match));
			g_value_unset(&match);
		}
		gst_iterator_free(it);
	}
	g_value_unset(&item);
	gst_object_unref(sink);
	return found;
}

static int output_gstreamer_play(output_transition_cb_t callback) {
	play_trans_callback_ = callback;
	if (get_current_player_state() != GST_STATE_PAUSED) {
		if (reset_for_new_track() == GST_STATE_CHANGE_FAILURE) {
			Log_error("gstreamer", "setting play state failed (1)");
			// Error, but continue; can't get worse :)
		}
		g_object_set(G_OBJECT(player_), "uri", gsuri_, NULL);
		set_shared_medium(NULL);  // until the new source says so
	}
	if (gst_element_set_state(player_, GST_STATE_PLAYING) ==
	    GST_STATE_CHANGE_FAILURE) {
		Log_error("gstreamer", "setting play state failed (2)");
		return -1;
	}
	return 0;
}

static int output_gstreamer_stop(void) {
	drop_pending_seek();
	if (gst_element_set_state(player_, GST_STATE_READY) ==
	    GST_STATE_CHANGE_FAILURE) {
		return -1;
	} else {
		return 0;
	}
}

static int output_gstreamer_pause(void) {
	if (gst_element_set_state(player_, GST_STATE_PAUSED) ==
	    GST_STATE_CHANGE_FAILURE) {
		return -1;
	} else {
		return 0;
	}
}

// Tries the kept seek every 100 ms, up to 3 s.
static gboolean seek_pending(gpointer unused) {
	(void)unused;
	gint64 position = pending_seek_nanos_;
	pending_seek_tries_++;
	if (gst_element_seek_simple(player_, GST_FORMAT_TIME,
				    GST_SEEK_FLAG_FLUSH, position)) {
		Log_info("gstreamer", "The kept seek to %" GST_TIME_FORMAT
			 " done (try %u)", GST_TIME_ARGS(position),
			 pending_seek_tries_);
		pending_seek_nanos_ = -1;
		pending_seek_timer_ = 0;
		return G_SOURCE_REMOVE;
	}
	if (pending_seek_tries_ >= 30) {
		Log_error("gstreamer", "The kept seek to %" GST_TIME_FORMAT
			  " failed %u times: dropped", GST_TIME_ARGS(position),
			  pending_seek_tries_);
		pending_seek_nanos_ = -1;
		pending_seek_timer_ = 0;
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static int output_gstreamer_seek(gint64 position_nanos) {
	if (gst_element_seek_simple(player_, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH,
								position_nanos)) {
		drop_pending_seek();
		return 0;
	}
	// Starting (asked to play, no data yet): keep it and try again.
	GstState state = GST_STATE_NULL;
	GstState pending = GST_STATE_VOID_PENDING;
	gst_element_get_state(player_, &state, &pending, 0);
	if (state == GST_STATE_PLAYING || pending == GST_STATE_PLAYING) {
		Log_info("gstreamer", "Seek to %" GST_TIME_FORMAT
			 " before the stream started: kept, tried again",
			 GST_TIME_ARGS(position_nanos));
		pending_seek_nanos_ = position_nanos;
		pending_seek_tries_ = 0;
		if (pending_seek_timer_ == 0)
			pending_seek_timer_ =
				g_timeout_add(100, seek_pending, NULL);
		return 0;
	}
	return -1;
}

static void output_gstreamer_set_next_uri(const char *uri) {
	Log_info("gstreamer", "Set next uri to '%s'", uri);
	free(gs_next_uri_);
	gs_next_uri_ = (uri && *uri) ? strdup(uri) : NULL;
}

static void output_gstreamer_set_uri(const char *uri,
				     output_update_meta_cb_t meta_cb) {
	Log_info("gstreamer", "Set uri to '%s'", uri);
	free(gsuri_);
	gsuri_ = (uri && *uri) ? strdup(uri) : NULL;
	meta_update_callback_ = meta_cb;
	SongMetaData_clear(&song_meta_);

	// If already playing, update the playbin's URI
	if (get_current_player_state() == GST_STATE_PLAYING)
		output_gstreamer_play(play_trans_callback_);
}

#if 0
static const char *gststate_get_name(GstState state)
{
	switch(state) {
	case GST_STATE_VOID_PENDING:
		return "VOID_PENDING";
	case GST_STATE_NULL:
		return "NULL";
	case GST_STATE_READY:
		return "READY";
	case GST_STATE_PAUSED:
		return "PAUSED";
	case GST_STATE_PLAYING:
		return "PLAYING";
	default:
		return "Unknown";
	}
}
#endif

// This is crazy. I want C++ :)
struct MetaModify {
	struct SongMetaData *meta;
	int any_change;
};

static const char kStreamUrlTag[] = "stream-url";

static int is_image_uri(const char *uri)
{
	const char *end = strpbrk(uri, "?#");
	const char *path_end = end ? end : uri + strlen(uri);
	const char *extension = NULL;
	const char *cursor = path_end;
	while (cursor > uri && cursor[-1] != '/') {
		if (cursor[-1] == '.') {
			extension = cursor - 1;
			break;
		}
		cursor--;
	}
	if (extension == NULL) {
		return 0;
	}
	return (path_end - extension == 4 &&
		strncasecmp(extension, ".jpg", 4) == 0) ||
	       (path_end - extension == 5 &&
		strncasecmp(extension, ".jpeg", 5) == 0) ||
	       (path_end - extension == 4 &&
		strncasecmp(extension, ".png", 4) == 0) ||
	       (path_end - extension == 4 &&
		strncasecmp(extension, ".gif", 4) == 0) ||
	       (path_end - extension == 5 &&
		strncasecmp(extension, ".webp", 5) == 0);
}

static void MetaModify_add_tag(const GstTagList *list, const gchar *tag,
			       gpointer user_data) {
	struct MetaModify *data = (struct MetaModify*) user_data;
	const char **destination = NULL;
	if (strcmp(tag, GST_TAG_TITLE) == 0) {
		destination = &data->meta->title;
	} else if (strcmp(tag, GST_TAG_ARTIST) == 0) {
		destination = &data->meta->artist;
	} else if (strcmp(tag, GST_TAG_ALBUM) == 0) {
		destination = &data->meta->album;
	} else if (strcmp(tag, GST_TAG_GENRE) == 0) {
		destination = &data->meta->genre;
	} else if (strcmp(tag, GST_TAG_COMPOSER) == 0) {
		destination = &data->meta->composer;
	} else if (strcmp(tag, kStreamUrlTag) == 0 ||
		   strcmp(tag, GST_TAG_HOMEPAGE) == 0) {
		destination = &data->meta->album_art_uri;
	}
	if (destination != NULL) {
		char *replace = NULL;
		gst_tag_list_get_string(list, tag, &replace);
		if (destination == &data->meta->album_art_uri &&
		    (replace == NULL || !is_image_uri(replace))) {
			free(replace);
			return;
		}
		if (replace != NULL &&
		    (*destination == NULL
		     || strcmp(replace, *destination) != 0)) {
			free((char*)*destination);
			*destination = replace;
			data->any_change++;
		} else {
			free(replace);
		}
	}
}

static gboolean my_bus_callback(GstBus * bus, GstMessage * msg,
				gpointer data)
{
	(void)bus;
	(void)data;

	GstMessageType msgType;
	const GstObject *msgSrc;
	const gchar *msgSrcName;

	msgType = GST_MESSAGE_TYPE(msg);
	msgSrc = GST_MESSAGE_SRC(msg);
	msgSrcName = GST_OBJECT_NAME(msgSrc);

	switch (msgType) {
	case GST_MESSAGE_EOS:
		Log_info("gstreamer", "%s: End-of-stream", msgSrcName);
		if (gs_next_uri_ != NULL) {
			// If playbin does not support gapless (old
			// versions didn't), this will trigger.
			free(gsuri_);
			gsuri_ = gs_next_uri_;
			gs_next_uri_ = NULL;
			pw_meta_advance();
			reset_for_new_track();
			g_object_set(G_OBJECT(player_), "uri", gsuri_, NULL);
			set_shared_medium(NULL);
			gst_element_set_state(player_, GST_STATE_PLAYING);
			if (play_trans_callback_) {
				play_trans_callback_(PLAY_STARTED_NEXT_STREAM);
			}
		} else if (play_trans_callback_) {
			play_trans_callback_(PLAY_STOPPED);
		}
		break;

	case GST_MESSAGE_ERROR: {
		gchar *debug;
		GError *err;

		gst_message_parse_error(msg, &err, &debug);

		Log_error("gstreamer", "%s: Error: %s (Debug: %s)",
			  msgSrcName, err->message, debug);
		g_error_free(err);
		g_free(debug);

		break;
	}
	case GST_MESSAGE_STATE_CHANGED: {
		GstState oldstate, newstate, pending;
		gst_message_parse_state_changed(msg, &oldstate, &newstate,
						&pending);
		/*
		g_print("GStreamer: %s: State change: '%s' -> '%s', "
			"PENDING: '%s'\n", msgSrcName,
			gststate_get_name(oldstate),
			gststate_get_name(newstate),
			gststate_get_name(pending));
		*/
		break;
	}

	case GST_MESSAGE_TAG: {
		GstTagList *tags = NULL;

		if (meta_update_callback_ != NULL) {
			gst_message_parse_tag(msg, &tags);
			/*g_print("GStreamer: Got tags from element %s\n",
				GST_OBJECT_NAME (msg->src));
			*/
			struct MetaModify modify;
			modify.meta = &song_meta_;
			modify.any_change = 0;
			gst_tag_list_foreach(tags, &MetaModify_add_tag, &modify);
			gst_tag_list_free(tags);
			if (modify.any_change) {
				meta_update_callback_(&song_meta_);
			}
		}
		break;
	}

	case GST_MESSAGE_ELEMENT: {
		const GstStructure *s = gst_message_get_structure(msg);
		if (s && gst_structure_has_name(s, "transport-controls"))
			on_transport_controls(s, msgSrcName);
		break;
	}

	case GST_MESSAGE_REDIRECT: {
		// An element says the stream continues elsewhere, e.g. a source
		// whose multiroom group was moved to another stream: the new item's
		// URL. Handled like a new item from the control point (output.h).
		const gchar *location = NULL;
		if (gst_message_get_num_redirect_entries(msg) > 0)
			gst_message_parse_redirect_entry(msg, 0, &location,
							 NULL, NULL);
		Log_info("gstreamer", "%s redirects to %s", msgSrcName,
			 location ? location : "(nothing)");
		if (location)
			output_redirect(location);
		break;
	}

	case GST_MESSAGE_REQUEST_STATE: {
		// An element asks for a state (GStreamer: "the application should
		// set the requested state"), e.g. a source playing a stream that
		// several rooms share, which another room paused or resumed. The
		// transport shows it, so control points see what plays.
		GstState state;
		gst_message_parse_request_state(msg, &state);
		if (state != GST_STATE_PAUSED && state != GST_STATE_PLAYING) {
			Log_info("gstreamer", "%s requests state %s: ignored",
				 msgSrcName, gst_element_state_get_name(state));
			break;
		}
		Log_info("gstreamer", "%s requests state %s", msgSrcName,
			 gst_element_state_get_name(state));
		gst_element_set_state(player_, state);
		if (play_trans_callback_) {
			play_trans_callback_(state == GST_STATE_PAUSED
					     ? PLAY_PAUSED : PLAY_RESUMED);
		}
		break;
	}

	case GST_MESSAGE_BUFFERING:
        {
                if (buffer_duration <= 0.0) break;  /* nothing to buffer */

                gint percent = 0;
                gst_message_parse_buffering (msg, &percent);


                /* Pause playback until buffering is complete. */
                if (percent < 100)
                        gst_element_set_state(player_, GST_STATE_PAUSED);
                else
                        gst_element_set_state(player_, GST_STATE_PLAYING);
		break;
        }
	default:
		/*
		g_print("GStreamer: %s: unhandled message type %d (%s)\n",
		        msgSrcName, msgType, gst_message_type_get_name(msgType));
		*/
		break;
	}

	return TRUE;
}

static gchar *audio_sink = NULL;
static gchar *audio_device = NULL;
static gchar *audio_pipe = NULL;
static gchar *video_sink = NULL;
static gchar *video_pipe = NULL;
static double initial_db = 0.0;

/* Options specific to output_gstreamer */
static GOptionEntry option_entries[] = {
        { "gstout-audiosink", 0, 0, G_OPTION_ARG_STRING, &audio_sink,
          "GStreamer audio sink to use "
	  "(autoaudiosink, alsasink, osssink, esdsink, ...)",
	  NULL },
        { "gstout-audiodevice", 0, 0, G_OPTION_ARG_STRING, &audio_device,
          "GStreamer device for the given audiosink. ",
	  NULL },
        { "gstout-audiopipe", 0, 0, G_OPTION_ARG_STRING, &audio_pipe,
          "GStreamer audio sink to pipeline"
          "(gst-launch format) useful for further output format conversion.",
	  NULL },
        { "gstout-videosink", 0, 0, G_OPTION_ARG_STRING, &video_sink,
          "GStreamer video sink to use "
	  "(autovideosink, xvimagesink, ximagesink, ...)",
	  NULL },
        { "gstout-videopipe", 0, 0, G_OPTION_ARG_STRING, &video_pipe,
          "GStreamer video sink to pipeline"
          "(gst-launch format) useful for further output format conversion.",
	  NULL },
        { "gstout-buffer-duration", 0, 0, G_OPTION_ARG_DOUBLE, &buffer_duration,
          "The size of the buffer in seconds. Set to zero to disable buffering.",
          NULL },
        { "gstout-initial-volume-db", 0, 0, G_OPTION_ARG_DOUBLE, &initial_db,
          "GStreamer initial volume in decibel (e.g. 0.0 = max; -6 = 1/2 max) ",
	  NULL },
        { "gstout-pipewire-titles", 0, 0, G_OPTION_ARG_NONE, &pipewire_titles_,
          "Stopgap (PoC): show the track's title and artist for a pipewiresink, "
          "which ignores tags. Sets the stream's application.name (client-name) "
          "and media.name (the title). Goes through the NULL state at each track.",
	  NULL },
        { NULL }
};


static int output_gstreamer_add_options(GOptionContext *ctx)
{
	GOptionGroup *option_group;
	option_group = g_option_group_new("gstout", "GStreamer Output Options",
	                                  "Show GStreamer Output Options",
	                                  NULL, NULL);
	g_option_group_add_entries(option_group, option_entries);

	g_option_context_add_group (ctx, option_group);

	g_option_context_add_group (ctx, gst_init_get_option_group ());
	return 0;
}

static int output_gstreamer_get_position(gint64 *track_duration,
					 gint64 *track_pos) {
	*track_duration = last_known_time_.duration;
	*track_pos = last_known_time_.position;

	int rc = 0;
	if (get_current_player_state() != GST_STATE_PLAYING) {
		return rc;  // playbin2 only returns valid values then.
	}
#if (GST_VERSION_MAJOR < 1)
	GstFormat fmt = GST_FORMAT_TIME;
	GstFormat* query_type = &fmt;
#else
	GstFormat query_type = GST_FORMAT_TIME;
#endif
	if (!gst_element_query_duration(player_, query_type, track_duration)) {
		Log_error("gstreamer", "Failed to get track duration.");
		rc = -1;
	}
	if (!gst_element_query_position(player_, query_type, track_pos)) {
		Log_error("gstreamer", "Failed to get track pos");
		rc = -1;
	}
	// playbin2 does not allow to query while paused. Remember in case
	// we're asked then (it actually returns something, but it is bogus).
	last_known_time_.duration = *track_duration;
	last_known_time_.position = *track_pos;
	return rc;
}

static int output_gstreamer_get_volume(float *v) {
	double volume;
	g_object_get(player_, "volume", &volume, NULL);
	Log_info("gstreamer", "Query volume fraction: %f", volume);
	*v = volume;
	return 0;
}
static int output_gstreamer_set_volume(float value) {
	Log_info("gstreamer", "Set volume fraction to %f", value);
	g_object_set(player_, "volume", (double) value, NULL);
	return 0;
}
static int output_gstreamer_get_mute(int *m) {
	gboolean val;
	g_object_get(player_, "mute", &val, NULL);
	*m = val;
	return 0;
}
static int output_gstreamer_set_mute(int m) {
	Log_info("gstreamer", "Set mute to %s", m ? "on" : "off");
	g_object_set(player_, "mute", (gboolean) m, NULL);
	return 0;
}

static void prepare_next_stream(GstElement *obj, gpointer userdata) {
	(void)obj;
	(void)userdata;

	Log_info("gstreamer", "about-to-finish cb: setting uri %s",
		 gs_next_uri_);
	free(gsuri_);
	gsuri_ = gs_next_uri_;
	gs_next_uri_ = NULL;
	pw_meta_advance();  // the sink keeps its title here (gapless, see above)
	if (gsuri_ != NULL) {
		g_object_set(G_OBJECT(player_), "uri", gsuri_, NULL);
		set_shared_medium(NULL);  // evented with the next stream
		if (play_trans_callback_) {
			// TODO(hzeller): can we figure out when we _actually_
			// start playing this ? there are probably a couple
			// of seconds between now and actual start.
			play_trans_callback_(PLAY_STARTED_NEXT_STREAM);
		}
	}
}

// Playable if an installed GStreamer source element handles the URI's scheme.
static int output_gstreamer_can_play_uri(const char *uri) {
	if (!gst_uri_is_valid(uri))
		return 0;
	gchar *protocol = gst_uri_get_protocol(uri);
	int supported = gst_uri_protocol_is_supported(GST_URI_SRC, protocol);
	g_free(protocol);
	return supported;
}

// The renderer's identity as a GstContext of type "renderer-identity" (fields
// "name" and "id") on playbin, which passes it on to the elements it creates.
// A source that plays a multiroom stream may ask for it (need-context) to name
// itself on the group's server; the Snapcast source (snapsrc,
// gstreamer-snapcast-rs) does, so that the server's controllers show the
// friendly name, and rooms on one host keep their own name and volume there.
// Persistent: it stays through every state change of the player.
static void output_gstreamer_set_identity(const char *friendly_name,
					  const char *uuid) {
#if GST_CHECK_VERSION(1,2,0)
	if (player_ == NULL)
		return;
	GstContext *context = gst_context_new("renderer-identity", TRUE);
	GstStructure *s = gst_context_writable_structure(context);
	gst_structure_set(s,
			  "name", G_TYPE_STRING, friendly_name ? friendly_name : "",
			  "id", G_TYPE_STRING, uuid ? uuid : "",
			  NULL);
	gst_element_set_context(player_, context);
	gst_context_unref(context);
	Log_info("gstreamer", "Renderer identity for sources: '%s', %s",
		 friendly_name ? friendly_name : "", uuid ? uuid : "");
#else
	(void)friendly_name;
	(void)uuid;
#endif
}

// playbin's volume or mute changed (notify, any thread). Also by itself: the
// sink's stream volume in a sound server's mixer (pulsesink), or a multiroom
// source keeping it in sync with its group (snapsrc). One report per main loop
// turn, with the values then current.
static gint volume_report_pending_ = 0;

static gboolean report_volume(gpointer unused) {
	(void)unused;
	g_atomic_int_set(&volume_report_pending_, 0);
	gdouble volume = 1.0;
	gboolean mute = FALSE;
	g_object_get(G_OBJECT(player_), "volume", &volume, "mute", &mute, NULL);
	output_volume_changed((float) volume, mute);
	return G_SOURCE_REMOVE;
}

static void on_volume_notify(GObject *object, GParamSpec *pspec,
			     gpointer unused) {
	(void)object;
	(void)pspec;
	(void)unused;
	if (g_atomic_int_compare_and_exchange(&volume_report_pending_, 0, 1))
		g_idle_add(report_volume, NULL);
}

static int output_gstreamer_init(void)
{
	GstBus *bus;

	SongMetaData_init(&song_meta_);
	SongMetaData_init(&pw_meta_);
	SongMetaData_init(&pw_next_meta_);
	scan_mime_list();

#if (GST_VERSION_MAJOR < 1)
	const char player_element_name[] = "playbin2";
#else
	const char player_element_name[] = "playbin";
#endif

	player_ = gst_element_factory_make(player_element_name, "play");
	if (!player_) {
		Log_error("gstreamer", "Can not initialize '%s'; "
			  "gstreamer installation with plugins complete ?",
			  player_element_name);
		return 1;
	}
	g_signal_connect(player_, "notify::volume",
			 G_CALLBACK(on_volume_notify), NULL);
	g_signal_connect(player_, "notify::mute",
			 G_CALLBACK(on_volume_notify), NULL);

        /* set buffer size */
        if (buffer_duration > 0) {
                gint64 buffer_duration_ns = round(buffer_duration * 1.0e9);
                Log_info("gstreamer",
                         "Setting buffer duration to %" PRId64 "ms",
                         buffer_duration_ns / 1000000);
                g_object_set(G_OBJECT(player_),
                             "buffer-duration",
                             buffer_duration_ns,
                             NULL);
        } else {
                Log_info("gstreamer",
			 "Buffering disabled (--gstout-buffer-duration)");
        }

	bus = gst_pipeline_get_bus(GST_PIPELINE(player_));
	gst_bus_add_watch(bus, my_bus_callback, NULL);
	gst_object_unref(bus);

	if (audio_sink != NULL && audio_pipe != NULL) {
		Log_error("gstreamer", "--gstout-audosink and --gstout-audiopipe are mutually exclusive.");
		return 1;
	}
	if (video_sink != NULL && video_pipe != NULL) {
		Log_error("gstreamer", "--gstout-videosink and --gstout-videopipe are mutually exclusive.");
		return 1;
	}

	if (audio_sink != NULL) {
		GstElement *sink = NULL;
		Log_info("gstreamer", "Setting audio sink to %s; device=%s\n",
			 audio_sink, audio_device ? audio_device : "");
		sink = gst_element_factory_make (audio_sink, "sink");
		if (sink == NULL) {
		  Log_error("gstreamer", "Couldn't create sink '%s'",
			    audio_sink);
		} else {
		  if (audio_device != NULL) {
		    g_object_set (G_OBJECT(sink), "device", audio_device, NULL);
		  }
		  g_object_set (G_OBJECT (player_), "audio-sink", sink, NULL);
		}
	}
	if (audio_pipe != NULL) {
		GstElement *sink = NULL;
		Log_info("gstreamer", "Setting audio sink-pipeline to %s\n",audio_pipe);
		sink = gst_parse_bin_from_description(audio_pipe, TRUE, NULL);

		if (sink == NULL) {
			Log_error("gstreamer", "Could not create pipeline.");
		} else {
			g_object_set (G_OBJECT (player_), "audio-sink", sink, NULL);
		}
	}
	if (video_sink != NULL) {
		GstElement *sink = NULL;
		Log_info("gstreamer", "Setting video sink to %s", video_sink);
		sink = gst_element_factory_make (video_sink, "sink");
		if (sink == NULL) {
			Log_error("gstreamer", "Couldn't create sink '%s'",
				  video_sink);
		} else {
			g_object_set (G_OBJECT (player_), "video-sink", sink, NULL);
		}
	}
	if (video_pipe != NULL) {
		GstElement *sink = NULL;
		Log_info("gstreamer", "Setting video sink-pipeline to %s\n", video_pipe);
		sink = gst_parse_bin_from_description(video_pipe, TRUE, NULL);

		if (sink == NULL) {
			Log_error("gstreamer", "Could not create pipeline.");
		} else {
			g_object_set (G_OBJECT (player_), "video-sink", sink, NULL);
		}
	}

	if (pipewire_titles_) {
		pw_sink_ = find_pipewiresink();
		if (pw_sink_ == NULL)
			Log_error("gstreamer", "--gstout-pipewire-titles has no effect: "
				  "the audio sink has no pipewiresink.");
		else
			Log_info("gstreamer", "pipewiresink titles stopgap on (%s): "
				 "the pipeline goes to NULL at each track.",
				 GST_OBJECT_NAME(pw_sink_));
	}

	if (gst_element_set_state(player_, GST_STATE_READY) ==
	    GST_STATE_CHANGE_FAILURE) {
		Log_error("gstreamer", "Error: pipeline doesn't become ready.");
	}

	g_signal_connect(G_OBJECT(player_), "about-to-finish",
			 G_CALLBACK(prepare_next_stream), NULL);
	output_gstreamer_set_mute(0);
	if (initial_db < 0) {
		output_gstreamer_set_volume(exp(initial_db / 20 * log(10)));
	}

	return 0;
}

struct output_module gstreamer_output = {
        .shortname = "gst",
	.description = "GStreamer multimedia framework",
	.add_options = output_gstreamer_add_options,

	.init        = output_gstreamer_init,
	.set_uri     = output_gstreamer_set_uri,
	.set_uri_meta      = output_gstreamer_set_uri_meta,
	.set_next_uri_meta = output_gstreamer_set_next_uri_meta,
	.set_next_uri= output_gstreamer_set_next_uri,
	.play        = output_gstreamer_play,
	.stop        = output_gstreamer_stop,
	.pause       = output_gstreamer_pause,
	.seek        = output_gstreamer_seek,

	.get_position = output_gstreamer_get_position,
	.get_volume  = output_gstreamer_get_volume,
	.set_volume  = output_gstreamer_set_volume,
	.get_mute  = output_gstreamer_get_mute,
	.set_mute  = output_gstreamer_set_mute,

	.can_play_uri = output_gstreamer_can_play_uri,
	.set_identity = output_gstreamer_set_identity,
	.shared_controls_medium = output_gstreamer_shared_controls_medium,
};
