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
#include <gst/gst.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <inttypes.h>

#include "logging.h"
#include "upnp_connmgr.h"
#include "output_module.h"
#include "output_gstreamer.h"
#include "snapcast_session.h"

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

			// Skip capabilities that they tell us nothing
			if (capabilities == NULL || gst_caps_is_any(capabilities) ||
				gst_caps_is_empty(capabilities))
			{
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

/* Snapcast sessions (PoC, gstreamer-snapcast-rs docs/dlna.md): when the URI is a
 * snapcast-tcp:// session (see snapcast_session.h), snapsrc plays it, and the
 * session is shared by every room playing it. So Pause and Seek become commands
 * to the session (snapsrc's "stream-control" action signal) instead of pausing
 * or seeking playbin, which keeps playing (snapsrc outputs silence while the
 * session is paused). Position, duration and the playback state come from the
 * session (snapsrc's "snapcast-session" bus messages). The volume is this
 * room's volume on the Snapcast server ("set-server-volume"), which snapsrc
 * applies; playbin stays at full volume. Stop leaves the session. */
static const char kSessionScheme[] = "snapcast-tcp://";
static struct {
	char playback[16];      // "playing", "paused", "stopped" or ""
	double position_s;      // -1: unknown
	double duration_s;      // -1: unknown
	gint64 position_at_us;  // g_get_monotonic_time() of position_s
	int seen_playing;       // reached "playing" since it was set
	int sent_percent;       // the volume last sent (-1: none yet)
	int sent_mute;
	char *stream;           // the stream last reported (g_free()), or NULL
} session_;
static char *player_uri_ = NULL;     // the URI playbin got last (strdup()ed)
static double local_volume_ = 1.0;   // playbin's volume outside sessions
static int local_mute_ = 0;
// What playbin's volume and mute were last set to (initially playbin's
// defaults, never set). playbin hands them to a sink with a volume of its own
// (pulsesink, pipewiresink): each set becomes the stream's volume in the sound
// server, and the sink opens every later stream with it. So set them only when
// they change: setting 1.0 on each session track put the stream back to 100 %,
// overriding the volume the user gave it in pavucontrol (which WirePlumber had
// saved), at every track (host test 15, 2026-11-29).
static double player_volume_ = 1.0;
static int player_mute_ = 0;

static void player_set_volume(double volume, int mute) {
	if (volume != player_volume_) {
		Log_info("gstreamer", "playbin volume %f", volume);
		g_object_set(G_OBJECT(player_), "volume", volume, NULL);
		player_volume_ = volume;
	}
	if (mute != player_mute_) {
		Log_info("gstreamer", "playbin mute %s", mute ? "on" : "off");
		g_object_set(G_OBJECT(player_), "mute", (gboolean) mute, NULL);
		player_mute_ = mute;
	}
}

static int is_session_uri(const char *uri) {
	return uri != NULL && strncmp(uri, kSessionScheme,
				      strlen(kSessionScheme)) == 0;
}

static int playing_session(void) {
	return is_session_uri(player_uri_);
}

// The same as playing_session(), for other threads (the relay's followers ask
// controls_are_shared() from theirs): player_uri_ is replaced under them.
// Set with player_uri_ in set_player_uri(); a moved session stays a session.
static gint playing_session_atomic_ = 0;

// Pause and Seek in a session are commands to the session, which every room
// playing it follows (see above). So the relay (upnp_relay.h) must not pass
// them on as well: the followers would pause or seek twice.
static int output_gstreamer_controls_are_shared(void) {
	return g_atomic_int_get(&playing_session_atomic_);
}

static void session_reset(void) {
	session_.playback[0] = '\0';
	session_.position_s = -1;
	session_.duration_s = -1;
	session_.position_at_us = 0;
	session_.seen_playing = 0;
	session_.sent_percent = -1;
	session_.sent_mute = 0;
	g_free(session_.stream);
	session_.stream = NULL;
}

// playbin's source if it is snapsrc (unref it), else NULL.
static GstElement *session_source(void) {
	GstElement *src = NULL;
	g_object_get(player_, "source", &src, NULL);
	if (src != NULL && strcmp(G_OBJECT_TYPE_NAME(src), "GstSnapSrc") != 0) {
		gst_object_unref(src);
		src = NULL;
	}
	return src;
}

static int session_command(const char *command, const char *params) {
	GstElement *src = session_source();
	if (src == NULL) {
		Log_error("snapcast", "%s: no snapsrc playing", command);
		return -1;
	}
	gboolean ok = FALSE;
	Log_info("snapcast", "Session command %s %s", command, params);
	g_signal_emit_by_name(src, "stream-control", command, params, &ok);
	gst_object_unref(src);
	return ok ? 0 : -1;
}

// The control point's volume level (0..100) for an amplitude fraction: the
// inverse of upnp_control.c's level -> decibel -> fraction mapping (-60 dB at 0,
// -20 dB at 50, 0 dB at 100). A session's volume is a Snapcast percent, which
// Snapweb shows too, so it gets the level the control point shows.
static guint volume_level_of_fraction(double fraction) {
	if (fraction <= 0) return 0;
	const double db = 20 * log10(fraction);
	double level;
	if (db < -60) level = 0;
	else if (db < -20) level = (db + 60) * 50 / 40;
	else level = 50 + (db + 20) * 50 / 20;
	if (level > 100) level = 100;
	return (guint) (level + 0.5);
}

static void session_set_volume(void) {
	guint percent = volume_level_of_fraction(local_volume_);
	// A control point's SetVolume also sets the mute: send each change once.
	if ((int) percent == session_.sent_percent
	    && local_mute_ == session_.sent_mute)
		return;
	GstElement *src = session_source();
	if (src == NULL) return;
	gboolean ok = FALSE;
	g_signal_emit_by_name(src, "set-server-volume", percent,
			      (gboolean) local_mute_, &ok);
	gst_object_unref(src);
	if (ok) {
		session_.sent_percent = (int) percent;
		session_.sent_mute = local_mute_;
	}
	// Not ok: no session right now; the next one gets it when it starts.
	Log_info("snapcast", "Session volume %u %%%s: %s", percent,
		 local_mute_ ? " (muted)" : "",
		 ok ? "sent" : "kept for the next session");
}

/* One volume per room in sessions (PoC, gstreamer-snapcast-rs
 * docs/dlna-tests.md finding 12 and 6). Without it, a session has two volumes
 * in a row: the room's Snapcast volume (control points, Snapweb), applied to
 * the samples by snapsrc, and the stream's volume in the sound server
 * (pavucontrol), and neither shows the other.
 *
 * With a sink that has a volume of its own (pulsesink; found by a "volume"
 * property, as playbin finds it), the room has one volume:
 * - snapsrc leaves the samples alone (apply-volume=false, at source-setup);
 *   gmrender puts the Snapcast volume on playbin, which hands it to the sink:
 *   the stream's volume.
 * - At the start of a session, the stream's volume wins: it is what the room
 *   last played at (the sink keeps it from track to track, the sound server
 *   restores it for a new stream), so it goes to the server. The server's
 *   volume can't be trusted there: it gives a client it doesn't know 100 %.
 *   It is read when the first buffer reaches the sink (then the sink's
 *   stream exists), and nothing from either side is applied before.
 * - Then a change on either side goes to the other: the server's (a control
 *   point's SetVolume goes there first, or Snapweb) to the stream, the
 *   stream's (pavucontrol) to the server; both go to the control point
 *   (LastChange). A value is applied only if it differs from the last one
 *   synced, with 1 % slack for rounding, so a change doesn't come back.
 *   After gmrender sets the stream's volume, the sink's reports are ignored
 *   for half a second, then read once: the sink confirms each set late, so
 *   after quick steps it reported a step already replaced and gmrender sent
 *   it back to the server (host test 18: 51, 41, then 51 again).
 * - The percent is pavucontrol's (cubic): BubbleUPnP, Snapweb and pavucontrol
 *   show the same number. (A C++ snapclient is louder at the same percent:
 *   its curve is (10^p - 1) / 9.)
 * With pipewiresink (no volume) and other sinks, snapsrc applies the volume
 * as before, and Play sends the control point's volume (finding 6). */
static int sink_volume_ = 0;            // the sink has a volume: sync is on
static gint session_sync_ = 0;          // ... and this session's snapsrc can
static output_volume_cb_t volume_cb_ = NULL;
static int adopt_pending_ = 0;          // a new session's start, not adopted yet
static gint adopt_armed_ = 0;           // the next buffer at the sink adopts
static int room_percent_ = -1;          // the volume synced last (-1: none)
static int room_mute_ = 0;
static gint64 sink_quiet_until_ = 0;    // ignore the sink's reports until then
static guint sink_recheck_ = 0;         // the timeout reading them afterwards
static const gint64 kSinkQuietUs = 500000;

static double gain_of_percent(int percent) {
	const double c = percent / 100.0;
	return c * c * c;
}

static int percent_of_gain(double gain) {
	if (gain <= 0) return 0;
	const int percent = (int) (cbrt(gain) * 100 + 0.5);
	return percent > 100 ? 100 : percent;
}

// The amplitude fraction of a control point's level: the inverse of
// volume_level_of_fraction().
static double fraction_of_level(int level) {
	if (level <= 0) return 0;
	const double db = level < 50 ? -60 + level * 40.0 / 50
				     : -20 + (level - 50) * 20.0 / 50;
	return pow(10, db / 20);
}

static void output_gstreamer_set_volume_callback(output_volume_cb_t cb) {
	volume_cb_ = cb;
}

static output_uri_cb_t uri_cb_ = NULL;

static void output_gstreamer_set_uri_callback(output_uri_cb_t cb) {
	uri_cb_ = cb;
}

// The room's volume is now percent/mute on all sides: the control point shows
// it, and Play/SetVolume don't send it again.
static void room_volume_show(int percent, int mute) {
	room_percent_ = percent;
	room_mute_ = mute;
	local_volume_ = fraction_of_level(percent);
	local_mute_ = mute;
	session_.sent_percent = percent;
	session_.sent_mute = mute;
	if (volume_cb_ != NULL)
		volume_cb_((float) local_volume_, mute);
}

static int room_volume_is(int percent, int mute) {
	return room_percent_ >= 0 && abs(percent - room_percent_) <= 1
		&& mute == room_mute_;
}

static void room_volume_to_server(int percent, int mute) {
	GstElement *src = session_source();
	gboolean ok = FALSE;
	if (src != NULL) {
		g_signal_emit_by_name(src, "set-server-volume", (guint) percent,
				      (gboolean) mute, &ok);
		gst_object_unref(src);
	}
	if (!ok)
		Log_error("snapcast", "Room volume %d %%: not sent (no session)",
			  percent);
}

static int syncing(void) {
	return playing_session() && g_atomic_int_get(&session_sync_)
		&& !adopt_pending_;
}

// Main loop: the session's start, the first buffer has reached the sink.
static gboolean adopt_room_volume(gpointer unused) {
	(void)unused;
	if (!adopt_pending_ || !playing_session()
	    || !g_atomic_int_get(&session_sync_))
		return G_SOURCE_REMOVE;
	adopt_pending_ = 0;
	gdouble volume = 1.0;
	gboolean mute = FALSE;
	g_object_get(G_OBJECT(player_), "volume", &volume, "mute", &mute, NULL);
	player_volume_ = volume;
	player_mute_ = mute;
	const int percent = percent_of_gain(volume);
	Log_info("snapcast", "Room volume %d %%%s: the stream's, to the session",
		 percent, mute ? " (muted)" : "");
	room_volume_to_server(percent, mute);
	room_volume_show(percent, mute);
	return G_SOURCE_REMOVE;
}

// Streaming thread: a buffer at the sink.
static GstPadProbeReturn sink_buffer_probe(GstPad *pad, GstPadProbeInfo *info,
					   gpointer unused) {
	(void)pad;
	(void)info;
	(void)unused;
	if (g_atomic_int_compare_and_exchange(&adopt_armed_, 1, 0))
		g_idle_add(adopt_room_volume, NULL);
	return GST_PAD_PROBE_OK;
}

// Main loop: snapsrc's volume/mute changed (the server's, for this client).
static gboolean server_volume_changed(gpointer unused) {
	(void)unused;
	if (!syncing()) return G_SOURCE_REMOVE;
	GstElement *src = session_source();
	if (src == NULL) return G_SOURCE_REMOVE;
	guint percent = 100;
	gboolean mute = FALSE;
	g_object_get(G_OBJECT(src), "volume", &percent, "mute", &mute, NULL);
	gst_object_unref(src);
	if (room_volume_is((int) percent, mute)) return G_SOURCE_REMOVE;
	Log_info("snapcast", "Room volume %u %%%s: the session's, to the stream",
		 percent, mute ? " (muted)" : "");
	player_set_volume(gain_of_percent((int) percent), mute);
	sink_quiet_until_ = g_get_monotonic_time() + kSinkQuietUs;
	room_volume_show((int) percent, mute);
	return G_SOURCE_REMOVE;
}

static gboolean sink_volume_changed(gpointer unused);

static gboolean sink_volume_recheck(gpointer unused) {
	sink_recheck_ = 0;
	sink_volume_changed(unused);
	return G_SOURCE_REMOVE;
}

// Main loop: playbin's (the sink's) volume/mute changed, e.g. in pavucontrol.
static gboolean sink_volume_changed(gpointer unused) {
	(void)unused;
	if (!syncing()) return G_SOURCE_REMOVE;
	const gint64 now = g_get_monotonic_time();
	if (now < sink_quiet_until_) {
		// Our own set, still being confirmed: look again afterwards.
		if (sink_recheck_ == 0)
			sink_recheck_ = g_timeout_add(
				(guint) ((sink_quiet_until_ - now) / 1000) + 1,
				sink_volume_recheck, NULL);
		return G_SOURCE_REMOVE;
	}
	gdouble volume = 1.0;
	gboolean mute = FALSE;
	g_object_get(G_OBJECT(player_), "volume", &volume, "mute", &mute, NULL);
	player_volume_ = volume;
	player_mute_ = mute;
	const int percent = percent_of_gain(volume);
	if (room_volume_is(percent, mute)) return G_SOURCE_REMOVE;  // ours, back
	Log_info("snapcast", "Room volume %d %%%s: the stream's, to the session",
		 percent, mute ? " (muted)" : "");
	room_volume_to_server(percent, mute);
	room_volume_show(percent, mute);
	return G_SOURCE_REMOVE;
}

// Any thread: notify::volume / notify::mute.
static void on_server_volume_notify(GObject *o, GParamSpec *p, gpointer u) {
	(void)o; (void)p; (void)u;
	g_idle_add(server_volume_changed, NULL);
}

static void on_sink_volume_notify(GObject *o, GParamSpec *p, gpointer u) {
	(void)o; (void)p; (void)u;
	g_idle_add(sink_volume_changed, NULL);
}

// A session's snapsrc as this room (PoC, gstreamer-snapcast-rs Snapweb for
// DLNA, step 3): its client id from the room's UUID (host-id; several rooms on
// one host would otherwise be <MAC> and <MAC>#2 in the order they connect, and
// swap), and the room's friendly name for controllers (display-name, set when
// the client has no name on the server yet: a rename in Snapweb stays).
static void name_session_source(GstElement *source) {
	const char *name = snapcast_session_room_name();
	const char *id = snapcast_session_room_id();
	GObjectClass *klass = G_OBJECT_GET_CLASS(source);
	if (g_object_class_find_property(klass, "display-name") == NULL) {
		Log_error("snapcast", "This snapsrc has no display-name: Snapweb "
			  "shows the host name for this room (update the plugins)");
		return;
	}
	if (id != NULL && *id)
		g_object_set(G_OBJECT(source), "host-id", id, NULL);
	if (name != NULL && *name)
		g_object_set(G_OBJECT(source), "display-name", name, NULL);
}

// playbin's source-setup: a session's snapsrc gets the room's identity, and
// leaves the volume to the sink if the sink has one.
static void on_source_setup(GstElement *playbin, GstElement *source,
			    gpointer unused) {
	(void)playbin;
	(void)unused;
	if (strcmp(G_OBJECT_TYPE_NAME(source), "GstSnapSrc") != 0)
		return;
	name_session_source(source);
	if (!sink_volume_)
		return;
	if (g_object_class_find_property(G_OBJECT_GET_CLASS(source),
					 "apply-volume") == NULL) {
		Log_error("snapcast", "This snapsrc has no apply-volume: it applies "
			  "the room's volume itself (update the plugins)");
		return;
	}
	g_object_set(G_OBJECT(source), "apply-volume", FALSE, NULL);
	g_signal_connect(source, "notify::volume",
			 G_CALLBACK(on_server_volume_notify), NULL);
	g_signal_connect(source, "notify::mute",
			 G_CALLBACK(on_server_volume_notify), NULL);
	g_atomic_int_set(&session_sync_, 1);
}

static int has_volume_property(GstElement *element) {
	return g_object_class_find_property(G_OBJECT_GET_CLASS(element),
					    "volume") != NULL;
}

static gint lacks_volume(gconstpointer item, gconstpointer unused) {
	(void)unused;
	return has_volume_property(
		GST_ELEMENT(g_value_get_object((const GValue *)item))) ? 0 : 1;
}

// At init: if the audio sink (or an element in its bin) has a volume, sync
// sessions' volumes with it, and watch the sink for each session's start.
static void setup_session_volume(void) {
	GstElement *sink = NULL;
	g_object_get(G_OBJECT(player_), "audio-sink", &sink, NULL);
	if (sink == NULL) {
		Log_info("snapcast", "Session volume: applied by snapsrc "
			 "(playbin's default sink)");
		return;
	}
	GstElement *found = NULL;
	if (has_volume_property(sink)) {
		found = gst_object_ref(sink);
	} else if (GST_IS_BIN(sink)) {
		GValue match = G_VALUE_INIT;
		GstIterator *it = gst_bin_iterate_recurse(GST_BIN(sink));
		if (gst_iterator_find_custom(it, lacks_volume, &match, NULL)) {
			found = GST_ELEMENT(g_value_dup_object(&match));
			g_value_unset(&match);
		}
		gst_iterator_free(it);
	}
	if (found == NULL) {
		Log_info("snapcast", "Session volume: applied by snapsrc "
			 "(the sink has no volume)");
		gst_object_unref(sink);
		return;
	}
	GstPad *pad = gst_element_get_static_pad(sink, "sink");
	if (pad == NULL) {
		Log_error("snapcast", "Session volume: applied by snapsrc "
			  "(no sink pad to watch)");
	} else {
		sink_volume_ = 1;
		gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER,
				  sink_buffer_probe, NULL, NULL);
		gst_object_unref(pad);
		g_signal_connect(G_OBJECT(player_), "notify::volume",
				 G_CALLBACK(on_sink_volume_notify), NULL);
		g_signal_connect(G_OBJECT(player_), "notify::mute",
				 G_CALLBACK(on_sink_volume_notify), NULL);
		Log_info("snapcast", "Session volume: one per room, on %s's "
			 "stream volume", GST_OBJECT_NAME(found));
	}
	gst_object_unref(found);
	gst_object_unref(sink);
}

// Sets playbin's URI (and remembers it, see playing_session()).
static void set_player_uri(const char *uri) {
	free(player_uri_);
	player_uri_ = uri ? strdup(uri) : NULL;
	g_atomic_int_set(&playing_session_atomic_, is_session_uri(player_uri_));
	session_reset();
	g_atomic_int_set(&session_sync_, 0);  // until source-setup says so
	adopt_pending_ = 0;
	g_atomic_int_set(&adopt_armed_, 0);
	room_percent_ = -1;
	if (playing_session() && sink_volume_) {
		// The sink's volume is the room's: keep it, and send it to the
		// session once the stream exists (see "One volume per room").
		adopt_pending_ = 1;
		g_atomic_int_set(&adopt_armed_, 1);
	} else if (playing_session()) {
		// snapsrc applies this room's volume on the server.
		player_set_volume(1.0, 0);
	} else {
		player_set_volume(local_volume_, local_mute_);
	}
	g_object_set(G_OBJECT(player_), "uri", uri, NULL);
}

static GstState get_current_player_state() {
	GstState state = GST_STATE_PLAYING;
	GstState pending = GST_STATE_NULL;
	gst_element_get_state(player_, &state, &pending, 0);
	return state;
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
	if (playing_session() && gsuri_ && strcmp(gsuri_, player_uri_) == 0
	    && get_current_player_state() == GST_STATE_PLAYING) {
		// Resume the (paused) session; playbin is still playing.
		return session_command("play", "");
	}
	if (get_current_player_state() != GST_STATE_PAUSED) {
		if (reset_for_new_track() == GST_STATE_CHANGE_FAILURE) {
			Log_error("gstreamer", "setting play state failed (1)");
			// Error, but continue; can't get worse :)
		}
		set_player_uri(gsuri_);
	}
	if (gst_element_set_state(player_, GST_STATE_PLAYING) ==
	    GST_STATE_CHANGE_FAILURE) {
		Log_error("gstreamer", "setting play state failed (2)");
		return -1;
	}
	if (playing_session()) {
		// The control point's Play: start the session if it isn't playing
		// (snapsrc queues the command until it is connected), and bring
		// this room's volume along: the control point's, or with one
		// volume per room, the stream's, once it plays (adopt_room_volume).
		session_command("play", "");
		if (!g_atomic_int_get(&session_sync_))
			session_set_volume();
	}
	return 0;
}

static int output_gstreamer_stop(void) {
	if (gst_element_set_state(player_, GST_STATE_READY) ==
	    GST_STATE_CHANGE_FAILURE) {
		return -1;
	}
	// This room left the session: forget its state, so that the position
	// isn't extrapolated on while stopped. A Play joins it again.
	if (playing_session())
		session_reset();
	return 0;
}

static int output_gstreamer_pause(void) {
	if (playing_session()) {
		return session_command("pause", "");
	}
	if (gst_element_set_state(player_, GST_STATE_PAUSED) ==
	    GST_STATE_CHANGE_FAILURE) {
		return -1;
	} else {
		return 0;
	}
}

static int output_gstreamer_seek(gint64 position_nanos) {
	if (playing_session()) {
		// JSON needs a decimal point whatever the locale (a German
		// one wrote "20,000", which isn't a number in JSON).
		char number[G_ASCII_DTOSTR_BUF_SIZE];
		g_ascii_formatd(number, sizeof(number), "%.3f",
				position_nanos / 1e9);
		char params[64];
		g_snprintf(params, sizeof(params), "{\"position\":%s}", number);
		return session_command("setPosition", params);
	}
	if (gst_element_seek_simple(player_, GST_FORMAT_TIME, GST_SEEK_FLAG_FLUSH,
								position_nanos)) {
		return 0;
	} else {
		return -1;
	}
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

// The end of a track (EOS, or a session that stopped): the next URI, if any.
static void handle_end_of_stream(void) {
	if (gs_next_uri_ != NULL) {
		// If playbin does not support gapless (old
		// versions didn't), this will trigger.
		free(gsuri_);
		gsuri_ = gs_next_uri_;
		gs_next_uri_ = NULL;
		pw_meta_advance();
		reset_for_new_track();
		set_player_uri(gsuri_);
		gst_element_set_state(player_, GST_STATE_PLAYING);
		if (playing_session()) {
			session_command("play", "");
		}
		if (play_trans_callback_) {
			play_trans_callback_(PLAY_STARTED_NEXT_STREAM);
		}
	} else {
		if (playing_session()) {
			// Leave the stopped session.
			gst_element_set_state(player_, GST_STATE_READY);
		}
		if (play_trans_callback_) {
			play_trans_callback_(PLAY_STOPPED);
		}
	}
}

// The session URI uri (snapcast-tcp://host:port/<stream>?control=...) with
// another stream (g_free()), or NULL if it has no path.
static char *session_uri_with_stream(const char *uri, const char *stream) {
	const char *slash = strchr(uri + strlen(kSessionScheme), '/');
	if (slash == NULL) return NULL;
	const char *query = strchr(slash, '?');
	char *escaped = g_uri_escape_string(stream, NULL, FALSE);
	char *result = g_strdup_printf("%.*s/%s%s", (int)(slash - uri), uri,
				       escaped, query ? query : "");
	g_free(escaped);
	return result;
}

// A Snapcast controller (e.g. Snapweb) moved this room's group to another
// stream, and snapsrc followed it (gstreamer-snapcast-rs
// docs/dlna-snapcast-protocol.md). Play that session from now on (a Stop and
// Play rejoins it), and show its item to the control point.
static void meta_set(const char **field, const char *value) {
	free((char *)*field);
	*field = (value != NULL && *value) ? strdup(value) : NULL;
}

static void session_moved(const GstStructure *s, const char *stream) {
	const char *url = gst_structure_get_string(s, "url");
	Log_info("snapcast", "The room moved to stream %s (%s)", stream,
		 url ? url : "no item URL");
	char *moved = session_uri_with_stream(player_uri_, stream);
	if (moved != NULL) {
		if (gsuri_ && strcmp(gsuri_, player_uri_) == 0) {
			free(gsuri_);
			gsuri_ = strdup(moved);
		}
		free(player_uri_);
		player_uri_ = strdup(moved);
		g_free(moved);
	}
	if (url != NULL && *url && uri_cb_ != NULL) {
		uri_cb_(url);
		// The last tags belong to the old item (the new stream's tags
		// come later, through the pipeline: 0.9 s in host test 25). The
		// message names the new item: show that. Without a title yet,
		// the tags show it when they come (they differ from none).
		SongMetaData_clear(&song_meta_);
		meta_set(&song_meta_.title, gst_structure_get_string(s, "title"));
		meta_set(&song_meta_.artist, gst_structure_get_string(s, "artist"));
		meta_set(&song_meta_.album, gst_structure_get_string(s, "album"));
		if (meta_update_callback_ && song_meta_.title)
			meta_update_callback_(&song_meta_);
	}
}

// snapsrc's "snapcast-session" message: the session's state.
static void handle_session_message(const GstStructure *s) {
	if (!playing_session()) return;
	const char *stream = gst_structure_get_string(s, "stream");
	if (stream != NULL && *stream) {
		if (session_.stream && strcmp(stream, session_.stream) != 0)
			session_moved(s, stream);
		if (!session_.stream || strcmp(stream, session_.stream) != 0) {
			g_free(session_.stream);
			session_.stream = g_strdup(stream);
		}
	}
	const char *playback = gst_structure_get_string(s, "playback-status");
	gdouble position = -1, duration = -1;
	gst_structure_get_double(s, "position", &position);
	gst_structure_get_double(s, "duration", &duration);
	session_.position_s = position;
	session_.position_at_us = g_get_monotonic_time();
	session_.duration_s = duration;
	if (playback == NULL || strcmp(playback, session_.playback) == 0)
		return;
	Log_info("snapcast", "Session %s -> %s",
		 session_.playback[0] ? session_.playback : "(unknown)",
		 playback);
	const int was_playing = strcmp(session_.playback, "playing") == 0;
	const int was_paused = strcmp(session_.playback, "paused") == 0;
	g_strlcpy(session_.playback, playback, sizeof(session_.playback));
	if (strcmp(playback, "playing") == 0) {
		session_.seen_playing = 1;
		if (was_paused && play_trans_callback_)
			play_trans_callback_(PLAY_RESUMED);
	} else if (strcmp(playback, "paused") == 0) {
		if (was_playing && play_trans_callback_)
			play_trans_callback_(PLAY_PAUSED);
	} else if (strcmp(playback, "stopped") == 0 && session_.seen_playing) {
		// The session's track ended: as EOS.
		Log_info("snapcast", "Session ended");
		handle_end_of_stream();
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
		handle_end_of_stream();
		break;

	case GST_MESSAGE_ELEMENT: {
		const GstStructure *s = gst_message_get_structure(msg);
		if (s != NULL && gst_structure_has_name(s, "snapcast-session"))
			handle_session_message(s);
		break;
	}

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
	if (playing_session()) {
		// The session's, extrapolated while it plays (the sender
		// reports whole seconds).
		double pos = session_.position_s;
		if (pos >= 0 && strcmp(session_.playback, "playing") == 0)
			pos += (g_get_monotonic_time()
				- session_.position_at_us) / 1e6;
		if (session_.duration_s >= 0 && pos > session_.duration_s)
			pos = session_.duration_s;
		*track_duration = session_.duration_s >= 0
			? (gint64) (session_.duration_s * 1e9) : 0;
		*track_pos = pos >= 0 ? (gint64) (pos * 1e9) : 0;
		return 0;
	}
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
	Log_info("gstreamer", "Query volume fraction: %f", local_volume_);
	*v = local_volume_;
	return 0;
}
static int output_gstreamer_set_volume(float value) {
	Log_info("gstreamer", "Set volume fraction to %f", value);
	local_volume_ = value;
	if (playing_session()) {
		session_set_volume();  // this room's volume on the server
	} else {
		player_set_volume(value, local_mute_);
	}
	return 0;
}
static int output_gstreamer_get_mute(int *m) {
	*m = local_mute_;
	return 0;
}
static int output_gstreamer_set_mute(int m) {
	Log_info("gstreamer", "Set mute to %s", m ? "on" : "off");
	local_mute_ = m;
	if (playing_session()) {
		session_set_volume();
	} else {
		player_set_volume(local_volume_, m);
	}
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
		set_player_uri(gsuri_);
		if (play_trans_callback_) {
			// TODO(hzeller): can we figure out when we _actually_
			// start playing this ? there are probably a couple
			// of seconds between now and actual start.
			play_trans_callback_(PLAY_STARTED_NEXT_STREAM);
		}
	}
}

static int output_gstreamer_init(void)
{
	GstBus *bus;

	SongMetaData_init(&song_meta_);
	SongMetaData_init(&pw_meta_);
	SongMetaData_init(&pw_next_meta_);
	session_reset();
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
		g_object_set (G_OBJECT (player_), "video-sink", sink, NULL);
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

	setup_session_volume();
	g_signal_connect(G_OBJECT(player_), "source-setup",
			 G_CALLBACK(on_source_setup), NULL);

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
	.set_volume_callback = output_gstreamer_set_volume_callback,
	.set_uri_callback = output_gstreamer_set_uri_callback,
	.controls_are_shared = output_gstreamer_controls_are_shared,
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
};
