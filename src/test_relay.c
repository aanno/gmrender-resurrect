/* test_relay.c - the relay's rules, with fake renderers (make check)
 *
 * Copyright (C) 2026 aanno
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

/* upnp_relay.c against fake followers: no network, no libupnp. The master's
 * control point is played by calling the relay's transport observer, and the
 * output (position, shared controls) is stubbed. */

#ifdef HAVE_CONFIG_H
#  include "config.h"
#endif

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <glib.h>

#include "output.h"
#include "upnp_relay.h"
#include "upnp_transport.h"

/* Stubs for what upnp_relay.c uses from the rest of gmrender. */

static const struct transport_observer *observer_ = NULL;
static int shared_controls_ = 0;
static gint64 master_position_ = 0;

static variable_change_listener_t state_listener_ = NULL;

int upnp_transport_add_observer(const struct transport_observer *o) {
	observer_ = o;
	return 0;
}

void upnp_transport_register_variable_listener(variable_change_listener_t cb,
					       void *userdata) {
	(void) userdata;
	state_listener_ = cb;
}

int upnp_relay_discovery_start(void) {
	return 0;
}

int output_controls_are_shared(void) {
	return shared_controls_;
}

int output_get_position(gint64 *duration, gint64 *position) {
	*duration = 300 * (gint64) 1000000000;
	*position = master_position_;
	return 0;
}

/* A fake renderer: it records the calls it gets, and acts on them like a
 * renderer would. */

struct fake {
	struct relay_target base;
	GMutex mutex;
	char *state;
	char *uri;
	char *meta;      // the current URI's metadata, as it was sent
	char *sent_meta; // the metadata of the last set_uri or set_next
	GString *calls;  // "set_uri A; play 1; ..."
	int fail;        // answer every call with an error
	gint64 position;
	int slow_start;  // GetPositionInfo calls before it really plays
	int lose_seeks;  // Seeks it ignores
	int destroyed;
};

static void fake_call(struct fake *f, const char *format, ...) {
	va_list ap;
	va_start(ap, format);
	if (f->calls->len) g_string_append(f->calls, "; ");
	g_string_append_vprintf(f->calls, format, ap);
	va_end(ap);
}

static void fake_set(struct fake *f, const char *state, const char *uri) {
	g_mutex_lock(&f->mutex);
	if (state) { g_free(f->state); f->state = g_strdup(state); }
	if (uri) {
		// Its own control point: its own item, with its own metadata.
		g_free(f->uri); f->uri = g_strdup(uri);
		g_free(f->meta); f->meta = g_strdup("");
	}
	g_mutex_unlock(&f->mutex);
}

// It plays 'uri' with this metadata (e.g. sent by an earlier relay).
static void fake_play_meta(struct fake *f, const char *uri, const char *meta) {
	g_mutex_lock(&f->mutex);
	g_free(f->state); f->state = g_strdup("PLAYING");
	g_free(f->uri); f->uri = g_strdup(uri);
	g_free(f->meta); f->meta = g_strdup(meta);
	g_mutex_unlock(&f->mutex);
}

static char *sent_meta(struct fake *f) {
	g_mutex_lock(&f->mutex);
	char *result = g_strdup(f->sent_meta);
	g_mutex_unlock(&f->mutex);
	return result;
}

static int fake_get_state(struct relay_target *t, char **state, char **uri,
			  char **meta) {
	struct fake *f = t->impl;
	g_mutex_lock(&f->mutex);
	*state = g_strdup(f->state);
	*uri = g_strdup(f->uri);
	*meta = g_strdup(f->meta ? f->meta : "");
	const int fail = f->fail;
	g_mutex_unlock(&f->mutex);
	return fail ? -1 : 0;
}

static int fake_get_position(struct relay_target *t, gint64 *duration,
			     gint64 *position) {
	struct fake *f = t->impl;
	g_mutex_lock(&f->mutex);
	*duration = *position = 0;
	if (f->slow_start > 0) {
		f->slow_start--;
	} else if (strcmp(f->state, "STOPPED") != 0
		   && strcmp(f->state, "NO_MEDIA_PRESENT") != 0) {
		*duration = 300 * (gint64) 1000000000;
		*position = f->position;
	}
	const int fail = f->fail;
	g_mutex_unlock(&f->mutex);
	return fail ? -1 : 0;
}

#define FAKE_ACTION(code)				\
	struct fake *f = t->impl;			\
	g_mutex_lock(&f->mutex);			\
	code;						\
	const int fail = f->fail;			\
	g_mutex_unlock(&f->mutex);			\
	return fail ? -1 : 0

static int fake_set_uri(struct relay_target *t, const char *uri,
			const char *meta) {
	FAKE_ACTION(fake_call(f, "set_uri %s", uri);
		    g_free(f->uri); f->uri = g_strdup(uri);
		    g_free(f->meta); f->meta = g_strdup(meta);
		    g_free(f->sent_meta); f->sent_meta = g_strdup(meta);
		    if (strcmp(f->state, "NO_MEDIA_PRESENT") == 0) {
			    g_free(f->state); f->state = g_strdup("STOPPED");
		    });
}

static int fake_set_next_uri(struct relay_target *t, const char *uri,
			     const char *meta) {
	FAKE_ACTION(fake_call(f, "set_next %s", uri);
		    g_free(f->sent_meta); f->sent_meta = g_strdup(meta));
}

static int fake_play(struct relay_target *t, const char *speed) {
	FAKE_ACTION(fake_call(f, "play %s", speed);
		    g_free(f->state); f->state = g_strdup("PLAYING"));
}

static int fake_stop(struct relay_target *t) {
	FAKE_ACTION(fake_call(f, "stop");
		    g_free(f->state); f->state = g_strdup("STOPPED"));
}

static int fake_pause(struct relay_target *t) {
	FAKE_ACTION(fake_call(f, "pause");
		    g_free(f->state); f->state = g_strdup("PAUSED_PLAYBACK"));
}

static int fake_seek(struct relay_target *t, const char *unit,
		     const char *target) {
	unsigned h, m, sec;
	FAKE_ACTION(fake_call(f, "seek %s %s", unit, target);
		    if (f->lose_seeks > 0)
			    f->lose_seeks--;  // lost
		    else if (f->slow_start > 0)
			    ;  // lost: it doesn't play yet
		    else if (sscanf(target, "%u:%u:%u", &h, &m, &sec) == 3)
			    f->position = ((gint64) h * 3600 + m * 60 + sec)
				    * 1000000000);
}

static void fake_destroy(struct relay_target *t) {
	struct fake *f = t->impl;
	g_mutex_lock(&f->mutex);
	f->destroyed = 1;  // the test frees it
	g_mutex_unlock(&f->mutex);
}

static struct fake *fake_new(const char *name, const char *id,
			     const char *state, const char *uri) {
	struct fake *f = g_new0(struct fake, 1);
	g_mutex_init(&f->mutex);
	f->state = g_strdup(state);
	f->uri = g_strdup(uri);
	f->calls = g_string_new("");
	f->base.name = name;
	f->base.id = id;
	f->base.get_state = fake_get_state;
	f->base.get_position = fake_get_position;
	f->base.set_uri = fake_set_uri;
	f->base.set_next_uri = fake_set_next_uri;
	f->base.play = fake_play;
	f->base.stop = fake_stop;
	f->base.pause = fake_pause;
	f->base.seek = fake_seek;
	f->base.destroy = fake_destroy;
	f->base.impl = f;
	return f;
}

// The calls since the last time, then forgotten.
static char *calls(struct fake *f) {
	g_mutex_lock(&f->mutex);
	char *result = g_strdup(f->calls->str);
	g_string_truncate(f->calls, 0);
	g_mutex_unlock(&f->mutex);
	return result;
}

#define ASSERT_CALLS(fake, expected)			\
	do {						\
		char *got_ = calls(fake);		\
		g_assert_cmpstr(got_, ==, expected);	\
		g_free(got_);				\
	} while (0)

// Let the followers check themselves a few times.
static void settle(void) {
	g_usleep(150 * 1000);
	upnp_relay_flush();
}

static void lose(struct fake *f) {
	upnp_relay_target_lost(f->base.id);
	for (int i = 0; i < 100; ++i) {
		g_mutex_lock(&f->mutex);
		const int gone = f->destroyed;
		g_mutex_unlock(&f->mutex);
		if (gone) break;
		g_usleep(10 * 1000);
	}
	g_assert_true(f->destroyed);
}

// The master: its transport state changes (as the transport reports them),
// and its control point's actions.
static void master_state(const char *state) {
	state_listener_(NULL, 0, "TransportState", "", state);
}
static void master_stop(void) { master_state("STOPPED"); observer_->stop(); }
static void master_set_uri(const char *uri) { observer_->set_uri(uri, ""); }
static void master_set_uri_meta(const char *uri, const char *meta) {
	observer_->set_uri(uri, meta);
}
static void master_play(void) { master_state("PLAYING"); observer_->play("1"); }

static void reset(void) {
	shared_controls_ = 0;
	master_position_ = 0;
	master_stop();
	upnp_relay_flush();
}

/* The rules (upnp_relay.h). */

static void test_idle_follower_joins(void) {
	reset();
	struct fake *f = fake_new("kitchen", "uuid:k1", "STOPPED", "");
	g_assert_cmpint(upnp_relay_target_found(&f->base), ==, 1);
	settle();
	ASSERT_CALLS(f, "");  // the master plays nothing

	master_set_uri("http://a");
	master_play();
	upnp_relay_flush();
	ASSERT_CALLS(f, "set_uri http://a; play 1");

	observer_->pause();
	observer_->seek("REL_TIME", "0:01:00");
	master_stop();
	upnp_relay_flush();
	ASSERT_CALLS(f, "pause; seek REL_TIME 0:01:00; stop");
	lose(f);
}

static void test_busy_follower_is_left_alone(void) {
	reset();
	struct fake *f = fake_new("tv", "uuid:tv", "PLAYING", "http://own");
	upnp_relay_target_found(&f->base);
	master_set_uri("http://a");
	master_play();
	settle();
	ASSERT_CALLS(f, "");

	// Its own music ends: it joins right away.
	fake_set(f, "STOPPED", NULL);
	settle();
	ASSERT_CALLS(f, "set_uri http://a; play 1");
	lose(f);
}

static void test_follower_with_its_own_track_leaves(void) {
	reset();
	struct fake *f = fake_new("bath", "uuid:b1", "STOPPED", "");
	upnp_relay_target_found(&f->base);
	master_set_uri("http://a");
	master_play();
	upnp_relay_flush();
	ASSERT_CALLS(f, "set_uri http://a; play 1");

	// Its own control point gives it another track.
	fake_set(f, "PLAYING", "http://own");
	settle();
	master_set_uri("http://b");
	master_play();
	settle();
	ASSERT_CALLS(f, "");
	lose(f);
}

static void test_late_joiner_gets_the_position(void) {
	reset();
	master_set_uri("http://a");
	master_play();
	master_position_ = 75 * (gint64) 1000000000;
	struct fake *f = fake_new("study", "uuid:s1", "NO_MEDIA_PRESENT", "");
	upnp_relay_target_found(&f->base);
	settle();
	ASSERT_CALLS(f, "set_uri http://a; play 1; seek REL_TIME 0:01:15.000");
	lose(f);
}

static void test_slow_late_joiner_gets_the_position(void) {
	reset();
	master_set_uri("http://a");
	master_play();
	master_position_ = 75 * (gint64) 1000000000;
	struct fake *f = fake_new("cellar", "uuid:c1", "STOPPED", "");
	f->slow_start = 3;  // says PLAYING, but doesn't play yet
	upnp_relay_target_found(&f->base);
	settle();
	ASSERT_CALLS(f, "set_uri http://a; play 1; seek REL_TIME 0:01:15.000");
	lose(f);
}

static void test_lost_seek_is_sent_again(void) {
	reset();
	master_set_uri("http://a");
	master_play();
	master_position_ = 75 * (gint64) 1000000000;
	struct fake *f = fake_new("attic", "uuid:a1", "STOPPED", "");
	f->lose_seeks = 1;
	upnp_relay_target_found(&f->base);
	settle();
	ASSERT_CALLS(f, "set_uri http://a; play 1; seek REL_TIME 0:01:15.000; "
		     "seek REL_TIME 0:01:15.000");
	lose(f);
}

static void test_shared_controls_are_not_forwarded(void) {
	reset();
	shared_controls_ = 1;
	master_set_uri("http://session");
	master_play();
	master_position_ = 75 * (gint64) 1000000000;
	struct fake *f = fake_new("hall", "uuid:h1", "STOPPED", "");
	upnp_relay_target_found(&f->base);
	settle();
	// A late joiner: no Seek, the session knows the position.
	ASSERT_CALLS(f, "set_uri http://session; play 1");

	observer_->pause();
	observer_->seek("REL_TIME", "0:02:00");
	master_play();
	upnp_relay_flush();
	ASSERT_CALLS(f, "play 1");
	lose(f);
}

static void test_own_stop_sticks_until_the_next_item(void) {
	reset();
	struct fake *f = fake_new("garden", "uuid:g1", "STOPPED", "");
	upnp_relay_target_found(&f->base);
	master_set_uri("http://a");
	master_play();
	upnp_relay_flush();
	ASSERT_CALLS(f, "set_uri http://a; play 1");

	// Its own control point stops it: it stays stopped ...
	fake_set(f, "STOPPED", NULL);
	settle();
	settle();
	ASSERT_CALLS(f, "");
	// ... until the master's next item.
	master_set_uri("http://b");
	master_play();
	upnp_relay_flush();
	ASSERT_CALLS(f, "set_uri http://b; play 1");
	lose(f);
}

static void test_own_music_after_own_stop_then_joins(void) {
	reset();
	struct fake *f = fake_new("porch", "uuid:p1", "STOPPED", "");
	upnp_relay_target_found(&f->base);
	master_set_uri("http://a");
	master_play();
	master_position_ = 30 * (gint64) 1000000000;
	upnp_relay_flush();
	ASSERT_CALLS(f, "set_uri http://a; play 1");

	// Its own control point stops it (it stays stopped), then plays
	// something of its own, then stops that.
	fake_set(f, "STOPPED", NULL);
	settle();
	settle();
	fake_set(f, "PLAYING", "http://own");
	settle();
	fake_set(f, "STOPPED", NULL);
	settle();
	// Its own music is over: it joins right away, not at the next item.
	ASSERT_CALLS(f, "set_uri http://a; play 1; seek REL_TIME 0:00:30.000");
	lose(f);
}

static void test_next_uri_and_gapless_switch(void) {
	reset();
	struct fake *f = fake_new("attic", "uuid:a1", "STOPPED", "");
	upnp_relay_target_found(&f->base);
	master_set_uri("http://a");
	observer_->set_next_uri("http://b", "");
	master_play();
	upnp_relay_flush();
	ASSERT_CALLS(f, "set_uri http://a; set_next http://b; play 1");

	// The follower moves on to the next item by itself: still with us.
	fake_set(f, "PLAYING", "http://b");
	settle();
	master_set_uri("http://c");
	upnp_relay_flush();
	ASSERT_CALLS(f, "set_uri http://c");
	lose(f);
}

static void test_end_of_track_is_no_own_stop(void) {
	reset();
	struct fake *f = fake_new("porch", "uuid:p1", "STOPPED", "");
	upnp_relay_target_found(&f->base);
	master_set_uri("http://a");
	master_play();
	upnp_relay_flush();
	ASSERT_CALLS(f, "set_uri http://a; play 1");

	// The track ends: the follower a moment before the master.
	fake_set(f, "STOPPED", NULL);
	g_usleep(25 * 1000);  // about one check
	master_state("STOPPED");
	settle();
	// No late join while the master doesn't play ...
	ASSERT_CALLS(f, "");
	// ... and the next item from the master's control point comes along.
	master_set_uri("http://b");
	master_play();
	upnp_relay_flush();
	ASSERT_CALLS(f, "set_uri http://b; play 1");
	lose(f);
}

static void test_unreachable_follower_is_dropped(void) {
	reset();
	struct fake *f = fake_new("away", "uuid:w1", "STOPPED", "");
	upnp_relay_target_found(&f->base);
	g_mutex_lock(&f->mutex);
	f->fail = 1;
	g_mutex_unlock(&f->mutex);
	for (int i = 0; i < 50 && !f->destroyed; ++i)
		g_usleep(20 * 1000);
	g_assert_true(f->destroyed);
	// Discovery may offer it again.
	g_assert_false(upnp_relay_has_target("uuid:w1"));
}

static void test_names_select_followers(void) {
	reset();
	gchar *to[] = { (gchar *) "kitchen", (gchar *) "6a1c-2", NULL };
	gchar *except[] = { (gchar *) "tv", NULL };
	struct relay_options options = { TRUE, to, except };
	upnp_relay_init(&options, "uuid:master");

	struct fake *self = fake_new("master", "uuid:master", "STOPPED", "");
	struct fake *tv = fake_new("tv", "uuid:tv2", "STOPPED", "");
	struct fake *other = fake_new("bath", "uuid:b2", "STOPPED", "");
	struct fake *kitchen = fake_new("kitchen", "uuid:k2", "STOPPED", "");
	struct fake *by_udn = fake_new("room 2", "uuid:6a1c-2", "STOPPED", "");
	g_assert_cmpint(upnp_relay_target_found(&self->base), ==, 0);
	g_assert_cmpint(upnp_relay_target_found(&tv->base), ==, 0);
	g_assert_cmpint(upnp_relay_target_found(&other->base), ==, 0);
	g_assert_cmpint(upnp_relay_target_found(&kitchen->base), ==, 1);
	g_assert_cmpint(upnp_relay_target_found(&by_udn->base), ==, 1);
	// Rejected ones aren't offered again.
	g_assert_true(upnp_relay_has_target("uuid:tv2"));
	g_assert_true(self->destroyed && tv->destroyed && other->destroyed);
	lose(kitchen);
	lose(by_udn);
	struct relay_options defaults = { TRUE, NULL, NULL };
	upnp_relay_init(&defaults, "uuid:master");
}

static void test_a_later_relay_follows(void) {
	reset();
	struct fake *f = fake_new("den", "uuid:d1", "STOPPED", "");
	f->base.relay_since = upnp_relay_since() + 1;  // started after us
	g_assert_cmpint(upnp_relay_target_found(&f->base), ==, 1);
	master_set_uri("http://a");
	master_play();
	upnp_relay_flush();
	ASSERT_CALLS(f, "set_uri http://a; play 1");
	lose(f);
}

static void test_an_earlier_relay_makes_us_step_down(void) {
	reset();
	struct fake *f = fake_new("hall", "uuid:h3", "STOPPED", "");
	g_assert_cmpint(upnp_relay_target_found(&f->base), ==, 1);

	// Another relay, started before us: we stop relaying ...
	struct fake *first = fake_new("loft", "uuid:l1", "STOPPED", "");
	first->base.relay_since = upnp_relay_since() - 1;
	g_assert_cmpint(upnp_relay_target_found(&first->base), ==, 0);
	g_assert_true(first->destroyed);
	lose(f);  // its follower ends (lose() waits for that)
	// ... and follow nobody, as if without --relay.
	struct fake *g = fake_new("hall", "uuid:h3", "STOPPED", "");
	g_assert_true(upnp_relay_has_target("uuid:h3"));
	g_assert_cmpint(upnp_relay_target_found(&g->base), ==, 0);
	g_assert_true(g->destroyed);
	master_set_uri("http://a");
	master_play();
	upnp_relay_flush();
	ASSERT_CALLS(g, "");

	// The earlier relay says goodbye: we relay again.
	upnp_relay_target_lost("uuid:l1");
	g_assert_false(upnp_relay_has_target("uuid:h3"));
	struct fake *h = fake_new("hall", "uuid:h3", "STOPPED", "");
	g_assert_cmpint(upnp_relay_target_found(&h->base), ==, 1);
	lose(h);
}

static void test_same_start_the_udn_decides(void) {
	reset();
	// Our UDN is "uuid:master": "uuid:a..." sorts before it, "uuid:z..."
	// after.
	struct fake *later = fake_new("z", "uuid:z1", "STOPPED", "");
	later->base.relay_since = upnp_relay_since();
	g_assert_cmpint(upnp_relay_target_found(&later->base), ==, 1);
	lose(later);
	struct fake *first = fake_new("a", "uuid:a1", "STOPPED", "");
	first->base.relay_since = upnp_relay_since();
	g_assert_cmpint(upnp_relay_target_found(&first->base), ==, 0);
	upnp_relay_target_lost("uuid:a1");  // relay again, for later tests
}

// The same item under another address of the media server (BubbleUPnP took
// dms's IPv6 address, YAACC its IPv4 address; host test 27).
static void test_same_item_other_host(void) {
	const char *v6 = "http://[fd0d:45dc::1b9f]:1338/res?path=01.flac";
	const char *v4 = "http://192.168.10.139:1338/res?path=01.flac";
	g_assert_true(upnp_relay_same_item(v6, v4));
	g_assert_true(upnp_relay_same_item(v4, v4));
	g_assert_true(upnp_relay_same_item("http://a/x", "HTTP://b:80/x"));
	g_assert_true(upnp_relay_same_item("http://a", "http://a"));
	g_assert_true(upnp_relay_same_item("https://a/x", "https://b:443/x"));
	g_assert_false(upnp_relay_same_item(v4,
		"http://192.168.10.139:1338/res?path=02.flac"));
	g_assert_false(upnp_relay_same_item(v4,
		"http://192.168.10.139:1339/res?path=01.flac"));
	g_assert_false(upnp_relay_same_item("http://a/x", "https://a/x"));
	g_assert_false(upnp_relay_same_item("http://a/x", "own"));
	g_assert_false(upnp_relay_same_item("http://a", "http://b"));
	g_assert_false(upnp_relay_same_item("http://a/", "http://b/"));
	g_assert_false(upnp_relay_same_item("http://[::1/x", "http://[::1/x/"));
}

// Another control point sends a follower the master's item under another
// address, and Play: it starts from the beginning. It stays in the group,
// is sent the master's position, and still follows the master's Pause.
static void test_same_item_from_another_control_point_stays(void) {
	reset();
	struct fake *f = fake_new("kitchen", "uuid:k1", "STOPPED", "");
	upnp_relay_target_found(&f->base);
	master_set_uri("http://[fd0d::1]:1338/res?path=01.flac");
	master_play();
	settle();
	ASSERT_CALLS(f, "set_uri http://[fd0d::1]:1338/res?path=01.flac; "
		     "play 1");

	master_position_ = 75 * (gint64) 1000000000;
	fake_set(f, "PLAYING", "http://192.168.1.2:1338/res?path=01.flac");
	settle();
	ASSERT_CALLS(f, "seek REL_TIME 0:01:15.000");

	observer_->pause();
	upnp_relay_flush();
	ASSERT_CALLS(f, "pause");
	lose(f);
}

/* Restarts: the mark, and a restarted master taking its followers back. */

#define DIDL "<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\">" \
	"<item id=\"1\"><dc:title>T</dc:title></item></DIDL-Lite>"

static void test_mark(void) {
	char *marked = upnp_relay_mark(DIDL, "uuid:master");
	g_assert_cmpstr(marked, ==,
		"<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\">"
		"<item id=\"1\"><dc:title>T</dc:title>"
		"<desc id=\"relay\" nameSpace=\"urn:gmrender-resurrect:relay\">"
		"uuid:master</desc></item></DIDL-Lite>");
	g_assert_true(upnp_relay_marked_by(marked, "uuid:master"));
	g_assert_false(upnp_relay_marked_by(marked, "uuid:other"));
	g_assert_false(upnp_relay_marked_by(DIDL, "uuid:master"));
	// Marked once only.
	char *again = upnp_relay_mark(marked, "uuid:master");
	g_assert_cmpstr(again, ==, marked);
	// Nothing to mark without an item.
	char *empty = upnp_relay_mark("", "uuid:master");
	g_assert_cmpstr(empty, ==, "");
	g_assert_false(upnp_relay_marked_by("", "uuid:master"));
	g_free(marked);
	g_free(again);
	g_free(empty);
}

static void test_followers_get_marked_items(void) {
	reset();
	struct fake *f = fake_new("kitchen", "uuid:k1", "STOPPED", "");
	upnp_relay_target_found(&f->base);
	master_set_uri_meta("http://a", DIDL);
	master_play();
	upnp_relay_flush();
	ASSERT_CALLS(f, "set_uri http://a; play 1");
	char *meta = sent_meta(f);
	g_assert_true(upnp_relay_marked_by(meta, "uuid:master"));
	g_free(meta);
	lose(f);
}

static void test_restarted_master_takes_back_its_follower(void) {
	reset();
	// What this relay sent before its restart: still playing.
	char *old = upnp_relay_mark(DIDL, "uuid:master");
	struct fake *f = fake_new("kitchen", "uuid:k1", "STOPPED", "");
	fake_play_meta(f, "http://old", old);
	upnp_relay_target_found(&f->base);
	settle();
	ASSERT_CALLS(f, "");  // the master plays nothing yet

	// The master's control point gives it another item.
	master_set_uri_meta("http://new", DIDL);
	master_play();
	upnp_relay_flush();
	ASSERT_CALLS(f, "set_uri http://new; play 1");
	observer_->pause();
	upnp_relay_flush();
	ASSERT_CALLS(f, "pause");
	g_free(old);
	lose(f);
}

static void test_restarted_master_takes_it_back_while_playing(void) {
	reset();
	master_set_uri_meta("http://new", DIDL);
	master_play();
	char *old = upnp_relay_mark(DIDL, "uuid:master");
	struct fake *f = fake_new("kitchen", "uuid:k1", "STOPPED", "");
	fake_play_meta(f, "http://old", old);
	upnp_relay_target_found(&f->base);
	settle();
	ASSERT_CALLS(f, "set_uri http://new; play 1");
	g_free(old);
	lose(f);
}

static void test_another_relays_music_is_left_alone(void) {
	reset();
	char *other = upnp_relay_mark(DIDL, "uuid:another-relay");
	struct fake *f = fake_new("kitchen", "uuid:k1", "STOPPED", "");
	fake_play_meta(f, "http://old", other);
	upnp_relay_target_found(&f->base);
	master_set_uri_meta("http://new", DIDL);
	master_play();
	settle();
	ASSERT_CALLS(f, "");
	g_free(other);
	lose(f);
}

static void test_restarted_master_adopts_its_item_unmarked(void) {
	reset();
	master_set_uri("http://192.168.10.139:1338/res?path=07.flac");
	master_play();
	// The same item, but unmarked (a renderer that drops metadata), and
	// at the server's IPv6 address.
	struct fake *f = fake_new("kitchen", "uuid:k1", "STOPPED", "");
	fake_play_meta(f, "http://[fd0d::1]:1338/res?path=07.flac", "");
	upnp_relay_target_found(&f->base);
	settle();
	ASSERT_CALLS(f, "");  // in the group, nothing to send
	observer_->pause();
	upnp_relay_flush();
	ASSERT_CALLS(f, "pause");
	lose(f);
}

int main(int argc, char **argv) {
	g_test_init(&argc, &argv, NULL);
	struct relay_options options = { TRUE, NULL, NULL };
	upnp_relay_init(&options, "uuid:master");
	upnp_relay_start();
	upnp_relay_set_check_interval_ms(20);
	g_assert_nonnull(observer_);
	g_assert_nonnull(state_listener_);

	g_test_add_func("/relay/idle-follower-joins", test_idle_follower_joins);
	g_test_add_func("/relay/mark", test_mark);
	g_test_add_func("/relay/followers-get-marked-items",
			test_followers_get_marked_items);
	g_test_add_func("/relay/restarted-master-takes-back-its-follower",
			test_restarted_master_takes_back_its_follower);
	g_test_add_func("/relay/restarted-master-takes-it-back-while-playing",
			test_restarted_master_takes_it_back_while_playing);
	g_test_add_func("/relay/another-relays-music-is-left-alone",
			test_another_relays_music_is_left_alone);
	g_test_add_func("/relay/restarted-master-adopts-its-item-unmarked",
			test_restarted_master_adopts_its_item_unmarked);
	g_test_add_func("/relay/busy-follower-is-left-alone",
			test_busy_follower_is_left_alone);
	g_test_add_func("/relay/follower-with-its-own-track-leaves",
			test_follower_with_its_own_track_leaves);
	g_test_add_func("/relay/late-joiner-gets-the-position",
			test_late_joiner_gets_the_position);
	g_test_add_func("/relay/slow-late-joiner-gets-the-position",
			test_slow_late_joiner_gets_the_position);
	g_test_add_func("/relay/lost-seek-is-sent-again",
			test_lost_seek_is_sent_again);
	g_test_add_func("/relay/shared-controls-are-not-forwarded",
			test_shared_controls_are_not_forwarded);
	g_test_add_func("/relay/own-stop-sticks-until-the-next-item",
			test_own_stop_sticks_until_the_next_item);
	g_test_add_func("/relay/own-music-after-own-stop-then-joins",
			test_own_music_after_own_stop_then_joins);
	g_test_add_func("/relay/next-uri-and-gapless-switch",
			test_next_uri_and_gapless_switch);
	g_test_add_func("/relay/end-of-track-is-no-own-stop",
			test_end_of_track_is_no_own_stop);
	g_test_add_func("/relay/same-item-other-host",
			test_same_item_other_host);
	g_test_add_func("/relay/same-item-from-another-control-point-stays",
			test_same_item_from_another_control_point_stays);
	g_test_add_func("/relay/unreachable-follower-is-dropped",
			test_unreachable_follower_is_dropped);
	// Last: it changes the options.
	g_test_add_func("/relay/names-select-followers",
			test_names_select_followers);
	g_test_add_func("/relay/a-later-relay-follows",
			test_a_later_relay_follows);
	g_test_add_func("/relay/an-earlier-relay-makes-us-step-down",
			test_an_earlier_relay_makes_us_step_down);
	g_test_add_func("/relay/same-start-the-udn-decides",
			test_same_start_the_udn_decides);
	return g_test_run();
}
