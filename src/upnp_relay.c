/* upnp_relay.c - pass this renderer's actions on to other renderers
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

/* The relay's logic: which renderers follow, and what each one is sent.
 * See upnp_relay.h for the rules. The followers are reached only through
 * struct relay_target; finding them is upnp_relay_target.c's job.
 *
 * Threads: the transport calls the observer functions below with its
 * service locked, so they only record the master's state and queue a command
 * for every follower. Each follower has a thread of its own that sends its
 * commands in order, and checks the follower every few seconds when there is
 * nothing to send. A slow or unreachable follower delays only itself. */

#ifdef HAVE_CONFIG_H
#  include "config.h"
#endif

#include "upnp_relay.h"

#include <stdio.h>
#include <string.h>

#include "logging.h"
#include "output.h"
#include "upnp_transport.h"

// A follower that failed this many calls in a row is dropped; discovery
// finds it again when it is back.
#define MAX_FAILURES 3
// How long a late joiner may take to start playing before it is sent the
// master's position.
#define JOIN_PLAY_WAIT_MS 5000
// How long a renderer may take to carry out a Seek, and how far off the
// master's position a late joiner may be after it (GetPositionInfo has a
// resolution of a second).
#define SEEK_SETTLE_MS 1000
#define SEEK_TOLERANCE_NS (2 * (gint64) 1000000000)

enum command_type {
	CMD_SET_URI,   // a: uri, b: meta
	CMD_SET_NEXT,  // a: uri, b: meta
	CMD_PLAY,      // a: speed
	CMD_STOP,
	CMD_PAUSE,
	CMD_SEEK,      // a: unit, b: target
	CMD_FLUSH,     // for tests: report that everything before was handled
	CMD_QUIT,      // the follower is gone
};

struct command {
	enum command_type type;
	char *a;
	char *b;
};

struct follower {
	struct relay_target *target;
	GAsyncQueue *queue;  // of struct command *
	// Only the follower's thread uses these:
	int joined;           // plays the master's items
	int stopped_by_own;   // left the group by its own Stop: wait for
			      // the master's next item
	char *sent_uri;       // the URI it was sent last ...
	char *sent_next_uri;  // ... and the next URI
	int idle_checks;      // checks in a row it was idle while joined
	int failures;
};

enum master_state { MASTER_STOPPED, MASTER_PLAYING, MASTER_PAUSED };

static GMutex mutex_;  // guards everything below
static int enabled_ = 0;
static struct relay_options options_;
static char *own_id_ = NULL;
// When this relay started (µs since the epoch), and the earlier relay it
// steps down for, if any (see "Two relays" in upnp_relay.h).
static gint64 own_since_ = 0;
static char *stepped_down_for_ = NULL;
static GList *followers_ = NULL;  // of struct follower *
// UDNs that don't follow (this renderer, --relay-except, ...): not asked again.
static GHashTable *ignored_ = NULL;
static gint64 check_interval_us_ = 5 * G_USEC_PER_SEC;
// What the master plays, as its control point set it.
static struct {
	enum master_state state;
	char *uri;
	char *meta;
	char *next_uri;
	char *next_meta;
	char *speed;
} master_ = { MASTER_STOPPED, NULL, NULL, NULL, NULL, NULL };
// For upnp_relay_flush().
static GCond flushed_;
static int flush_pending_ = 0;

static void replace(char **field, const char *value) {
	g_free(*field);
	*field = g_strdup(value);
}

static struct command *command_new(enum command_type type,
				   const char *a, const char *b) {
	struct command *c = g_new0(struct command, 1);
	c->type = type;
	c->a = g_strdup(a);
	c->b = g_strdup(b);
	return c;
}

static void command_free(gpointer data) {
	struct command *c = data;
	g_free(c->a);
	g_free(c->b);
	g_free(c);
}

// Queue a command for every follower. Called with mutex_ held.
static void send_to_all(enum command_type type, const char *a, const char *b) {
	for (GList *l = followers_; l != NULL; l = l->next) {
		struct follower *f = l->data;
		g_async_queue_push(f->queue, command_new(type, a, b));
	}
}

/* The transport's observer: what the master's control point sent. */

static void on_set_uri(const char *uri, const char *meta) {
	g_mutex_lock(&mutex_);
	replace(&master_.uri, uri);
	replace(&master_.meta, meta);
	replace(&master_.next_uri, NULL);
	replace(&master_.next_meta, NULL);
	send_to_all(CMD_SET_URI, uri, meta);
	g_mutex_unlock(&mutex_);
}

static void on_set_next_uri(const char *uri, const char *meta) {
	g_mutex_lock(&mutex_);
	replace(&master_.next_uri, uri);
	replace(&master_.next_meta, meta);
	send_to_all(CMD_SET_NEXT, uri, meta);
	g_mutex_unlock(&mutex_);
}

static void on_play(const char *speed) {
	g_mutex_lock(&mutex_);
	master_.state = MASTER_PLAYING;
	replace(&master_.speed, speed);
	send_to_all(CMD_PLAY, speed, NULL);
	g_mutex_unlock(&mutex_);
}

static void on_stop(void) {
	g_mutex_lock(&mutex_);
	master_.state = MASTER_STOPPED;
	send_to_all(CMD_STOP, NULL, NULL);
	g_mutex_unlock(&mutex_);
}

static void on_pause(void) {
	g_mutex_lock(&mutex_);
	master_.state = MASTER_PAUSED;
	send_to_all(CMD_PAUSE, NULL, NULL);
	g_mutex_unlock(&mutex_);
}

static void on_seek(const char *unit, const char *target) {
	g_mutex_lock(&mutex_);
	send_to_all(CMD_SEEK, unit, target);
	g_mutex_unlock(&mutex_);
}

// The master's transport state, also when it changes by itself (the end of
// the track): a variable listener of the transport.
static void on_transport_variable(void *userdata, int var_num,
				  const char *var_name, const char *old_value,
				  const char *new_value) {
	(void) userdata;
	(void) var_num;
	(void) old_value;
	if (strcmp(var_name, "TransportState") != 0) return;
	g_mutex_lock(&mutex_);
	if (strcmp(new_value, "PLAYING") == 0)
		master_.state = MASTER_PLAYING;
	else if (strcmp(new_value, "PAUSED_PLAYBACK") == 0)
		master_.state = MASTER_PAUSED;
	else
		master_.state = MASTER_STOPPED;
	g_mutex_unlock(&mutex_);
}

static const struct transport_observer relay_observer = {
	.name = "relay",
	.set_uri = on_set_uri,
	.set_next_uri = on_set_next_uri,
	.play = on_play,
	.stop = on_stop,
	.pause = on_pause,
	.seek = on_seek,
};

/* A follower's thread. */

static int is_idle(const char *state) {
	return strcmp(state, "STOPPED") == 0
		|| strcmp(state, "NO_MEDIA_PRESENT") == 0;
}

// Does the follower play what it was sent last?
static int plays_what_was_sent(const struct follower *f, const char *uri) {
	return (f->sent_uri && strcmp(uri, f->sent_uri) == 0)
		|| (f->sent_next_uri && strcmp(uri, f->sent_next_uri) == 0);
}

// Count a call's result; returns it.
static int counted(struct follower *f, int rc, const char *what) {
	if (rc == 0) {
		f->failures = 0;
	} else {
		f->failures++;
		Log_error("relay", "%s: %s failed (%d in a row)",
			  f->target->name, what, f->failures);
	}
	return rc;
}

static int get_state(struct follower *f, char **state, char **uri) {
	*state = NULL;
	*uri = NULL;
	int rc = f->target->get_state(f->target, state, uri);
	if (rc == 0 && (*state == NULL || *uri == NULL)) rc = -1;
	if (rc != 0) {
		g_free(*state);
		g_free(*uri);
		*state = *uri = NULL;
	}
	return counted(f, rc, "GetTransportInfo/GetMediaInfo");
}

static void join(struct follower *f, const char *uri, const char *meta) {
	if (!f->joined)
		Log_info("relay", "%s joins", f->target->name);
	f->joined = 1;
	f->stopped_by_own = 0;
	f->idle_checks = 0;
	replace(&f->sent_uri, uri);
	replace(&f->sent_next_uri, NULL);
	counted(f, f->target->set_uri(f->target, uri, meta),
		"SetAVTransportURI");
}

static void leave(struct follower *f, const char *why) {
	if (f->joined)
		Log_info("relay", "%s leaves the group: %s",
			 f->target->name, why);
	f->joined = 0;
}

// The master's item, for a follower that should play it now.
static void handle_set_uri(struct follower *f, const char *uri,
			   const char *meta) {
	char *state, *current;
	if (get_state(f, &state, &current) != 0) return;
	if (is_idle(state)
	    || (f->joined && plays_what_was_sent(f, current))) {
		join(f, uri, meta);
	} else {
		leave(f, "it plays something of its own");
		f->stopped_by_own = 0;  // see check()
		Log_info("relay", "%s is busy (%s), left alone",
			 f->target->name, state);
	}
	g_free(state);
	g_free(current);
}

// "H:MM:SS.mmm", a REL_TIME target (UPnP AVTransport, section 2.2.15).
static void format_time(gint64 nanos, char *buf, size_t len) {
	const gint64 ms = nanos / 1000000;
	const gint64 s = ms / 1000;
	snprintf(buf, len, "%" G_GINT64_FORMAT ":%02d:%02d.%03d",
		 s / 3600, (int) (s / 60 % 60), (int) (s % 60),
		 (int) (ms % 1000));
}

static int get_position(struct follower *f, gint64 *duration,
			gint64 *position) {
	*duration = *position = 0;
	return counted(f, f->target->get_position(f->target, duration,
						  position),
		       "GetPositionInfo");
}

// After Play: does the follower play within JOIN_PLAY_WAIT_MS?
static int wait_until_playing(struct follower *f) {
	const gint64 deadline = g_get_monotonic_time()
		+ JOIN_PLAY_WAIT_MS * (G_USEC_PER_SEC / 1000);
	do {
		char *state, *current;
		if (get_state(f, &state, &current) != 0) return 0;
		const int playing = strcmp(state, "PLAYING") == 0;
		g_free(state);
		g_free(current);
		gint64 duration, position;
		if (playing) {
			if (get_position(f, &duration, &position) != 0)
				return 0;
			if (duration > 0 || position > 0) return 1;
		}
		g_usleep(200 * 1000);
	} while (g_get_monotonic_time() < deadline);
	Log_info("relay", "%s does not play yet; it starts at the beginning",
		 f->target->name);
	return 0;
}

// A follower that is idle while the master plays joins right away: the
// master's item, Play, and (unless Seek reaches it anyway) the master's
// position once it plays.
static void join_late(struct follower *f) {
	g_mutex_lock(&mutex_);
	char *uri = g_strdup(master_.uri);
	char *meta = g_strdup(master_.meta);
	char *next_uri = g_strdup(master_.next_uri);
	char *next_meta = g_strdup(master_.next_meta);
	char *speed = g_strdup(master_.speed ? master_.speed : "1");
	g_mutex_unlock(&mutex_);
	if (uri == NULL || *uri == '\0') goto out;

	Log_info("relay", "%s is idle while the master plays: it joins now",
		 f->target->name);
	join(f, uri, meta ? meta : "");
	if (next_uri && *next_uri
	    && counted(f, f->target->set_next_uri(f->target, next_uri,
						 next_meta ? next_meta : ""),
		       "SetNextAVTransportURI") == 0)
		replace(&f->sent_next_uri, next_uri);
	if (counted(f, f->target->play(f->target, speed), "Play") != 0)
		goto out;
	if (output_controls_are_shared()) goto out;

	// A renderer says PLAYING as soon as it accepted Play, but a Seek
	// before its pipeline really runs may be lost. So wait until it knows
	// the track or its position moves, then seek; check that the Seek
	// took, and send it once more if not.
	if (!wait_until_playing(f)) goto out;
	for (int attempt = 1; attempt <= 2; attempt++) {
		gint64 duration = 0, master = 0, own = 0;
		if (output_get_position(&duration, &master) != 0 || master <= 0)
			break;
		char target[32];
		format_time(master, target, sizeof(target));
		Log_info("relay", "%s: to the master's position %s%s",
			 f->target->name, target,
			 attempt > 1 ? " (again)" : "");
		if (counted(f, f->target->seek(f->target, "REL_TIME", target),
			    "Seek") != 0)
			break;
		g_usleep(SEEK_SETTLE_MS * 1000);
		if (output_get_position(&duration, &master) != 0
		    || get_position(f, &duration, &own) != 0)
			break;
		const gint64 off = own > master ? own - master : master - own;
		if (off <= SEEK_TOLERANCE_NS) break;
		Log_info("relay", "%s is %.1f s off the master",
			 f->target->name, off / 1e9);
	}
out:
	g_free(uri);
	g_free(meta);
	g_free(next_uri);
	g_free(next_meta);
	g_free(speed);
}

// Nothing to send for a while: is the follower still with the group, or
// should it join?
static void check(struct follower *f) {
	char *state, *current;
	if (get_state(f, &state, &current) != 0) return;
	// Commands are queued under mutex_, so this sees the master's state
	// and the commands that bring it about together. With commands still
	// queued, they decide (else a late join would repeat them).
	g_mutex_lock(&mutex_);
	const int master_plays = master_.state == MASTER_PLAYING;
	const int pending = g_async_queue_length(f->queue) > 0;
	g_mutex_unlock(&mutex_);
	if (pending) {
		g_free(state);
		g_free(current);
		return;
	}

	if (f->joined) {
		if (plays_what_was_sent(f, current)) {
			// A gapless switch: the next URI is current now.
			if (f->sent_next_uri
			    && strcmp(current, f->sent_next_uri) == 0) {
				replace(&f->sent_uri, f->sent_next_uri);
				replace(&f->sent_next_uri, NULL);
			}
			// Idle while the master plays: stopped by its own
			// control point. Twice in a row, because at the end
			// of a track the follower may be a moment earlier.
			if (is_idle(state) && master_plays) {
				if (++f->idle_checks >= 2) {
					leave(f, "stopped by its own control "
					      "point");
					f->stopped_by_own = 1;
				}
			} else {
				f->idle_checks = 0;
			}
		} else if (!is_idle(state)) {
			leave(f, "it plays something of its own");
		} else if (master_plays) {
			leave(f, "stopped by its own control point");
			f->stopped_by_own = 1;
		}
	} else if (!is_idle(state)) {
		// It plays something of its own now: its earlier Stop no
		// longer matters. When its own music ends (or is stopped),
		// it joins right away.
		f->stopped_by_own = 0;
	} else if (master_plays && !f->stopped_by_own) {
		join_late(f);
	}
	g_free(state);
	g_free(current);
}

static void handle(struct follower *f, const struct command *c) {
	struct relay_target *t = f->target;
	switch (c->type) {
	case CMD_SET_URI:
		handle_set_uri(f, c->a, c->b);
		break;
	case CMD_SET_NEXT:
		if (f->joined
		    && counted(f, t->set_next_uri(t, c->a, c->b),
			       "SetNextAVTransportURI") == 0)
			replace(&f->sent_next_uri, c->a);
		break;
	case CMD_PLAY:
		if (f->joined)
			counted(f, t->play(t, c->a), "Play");
		break;
	case CMD_STOP:
		// Stop on the master stops the whole group.
		if (f->joined)
			counted(f, t->stop(t), "Stop");
		break;
	case CMD_PAUSE:
		if (f->joined && !output_controls_are_shared())
			counted(f, t->pause(t), "Pause");
		break;
	case CMD_SEEK:
		if (f->joined && !output_controls_are_shared())
			counted(f, t->seek(t, c->a, c->b), "Seek");
		break;
	case CMD_FLUSH:
		g_mutex_lock(&mutex_);
		if (--flush_pending_ == 0)
			g_cond_broadcast(&flushed_);
		g_mutex_unlock(&mutex_);
		break;
	case CMD_QUIT:
		break;
	}
}

static gpointer follower_thread(gpointer data) {
	struct follower *f = data;
	check(f);  // a new follower may join right away
	for (;;) {
		g_mutex_lock(&mutex_);
		const gint64 interval = check_interval_us_;
		g_mutex_unlock(&mutex_);
		struct command *c = g_async_queue_timeout_pop(f->queue,
							      interval);
		if (c == NULL) {
			check(f);
		} else {
			const int quit = c->type == CMD_QUIT;
			handle(f, c);
			command_free(c);
			if (quit) break;
		}
		if (f->failures >= MAX_FAILURES) {
			Log_error("relay", "%s doesn't answer: dropped until "
				  "it is found again", f->target->name);
			break;
		}
	}

	g_mutex_lock(&mutex_);
	followers_ = g_list_remove(followers_, f);
	// Commands queued since (a flush included) are dropped with it.
	struct command *c;
	while ((c = g_async_queue_try_pop(f->queue)) != NULL) {
		if (c->type == CMD_FLUSH && --flush_pending_ == 0)
			g_cond_broadcast(&flushed_);
		command_free(c);
	}
	g_mutex_unlock(&mutex_);

	Log_info("relay", "No longer relaying to %s", f->target->name);
	g_async_queue_unref(f->queue);
	f->target->destroy(f->target);
	g_free(f->sent_uri);
	g_free(f->sent_next_uri);
	g_free(f);
	return NULL;
}

/* Which renderers follow. */

static int name_matches(const char *name, const struct relay_target *t) {
	if (g_strcmp0(name, t->name) == 0 || g_strcmp0(name, t->id) == 0)
		return 1;
	// A UDN given without its "uuid:".
	return t->id != NULL && g_str_has_prefix(t->id, "uuid:")
		&& strcmp(name, t->id + 5) == 0;
}

static int any_matches(gchar **names, const struct relay_target *t) {
	for (gchar **n = names; n != NULL && *n != NULL; ++n) {
		if (name_matches(*n, t)) return 1;
	}
	return 0;
}

static struct follower *find(const char *id) {
	for (GList *l = followers_; l != NULL; l = l->next) {
		struct follower *f = l->data;
		if (strcmp(f->target->id, id) == 0) return f;
	}
	return NULL;
}

int upnp_relay_has_target(const char *id) {
	g_mutex_lock(&mutex_);
	// While stepped down, nobody is asked: searches would read every
	// description again. Discovery offers them again once it relays.
	const int found = stepped_down_for_ != NULL || find(id) != NULL
		|| (ignored_ && g_hash_table_contains(ignored_, id));
	g_mutex_unlock(&mutex_);
	return found;
}

// Why the renderer t doesn't follow: NULL if it does, "" if that isn't worth
// a log line (this renderer itself, or one that follows already). Called with
// mutex_ held.
static const char *why_not_follow(const struct relay_target *t) {
	if (!enabled_) return "the relay is off";
	if (own_id_ != NULL && strcmp(t->id, own_id_) == 0) return "";
	if (find(t->id) != NULL) return "";
	if (stepped_down_for_ != NULL) return "";
	if (any_matches(options_.except, t)) return "named in --relay-except";
	if (options_.to != NULL && !any_matches(options_.to, t))
		return "not named in --relay-to";
	return NULL;
}

// Of two relays, the one that started first stays the master; the UDN
// decides a tie. Is t the earlier one?
static int started_before_me(const struct relay_target *t) {
	if (t->relay_since != own_since_)
		return t->relay_since < own_since_;
	return own_id_ != NULL && strcmp(t->id, own_id_) < 0;
}

// Another relay started first: stop relaying, as if without --relay, until
// it is gone. Called with mutex_ held.
static void step_down_for(const struct relay_target *t) {
	stepped_down_for_ = g_strdup(t->id);
	for (GList *l = followers_; l != NULL; l = l->next) {
		struct follower *f = l->data;
		g_async_queue_push(f->queue, command_new(CMD_QUIT, NULL, NULL));
	}
	// Renderers left out so far are looked at again when it relays again.
	g_hash_table_remove_all(ignored_);
}

int upnp_relay_target_found(struct relay_target *t) {
	g_mutex_lock(&mutex_);
	if (enabled_ && t->relay_since != 0 && stepped_down_for_ == NULL
	    && (own_id_ == NULL || strcmp(t->id, own_id_) != 0)) {
		if (started_before_me(t)) {
			step_down_for(t);
			g_mutex_unlock(&mutex_);
			Log_error("relay", "%s (%s) relays too, and started "
				  "first. This renderer stops relaying and "
				  "plays along as a follower, until %s is "
				  "gone. Use --relay on one renderer only.",
				  t->name, t->id, t->name);
			t->destroy(t);
			return 0;
		}
		Log_error("relay", "%s (%s) relays too, but started later: "
			  "it stops relaying, and follows this renderer. "
			  "Use --relay on one renderer only.", t->name, t->id);
	}
	const char *why_not = why_not_follow(t);
	if (why_not != NULL) {
		if (enabled_ && find(t->id) == NULL && stepped_down_for_ == NULL)
			g_hash_table_add(ignored_, g_strdup(t->id));
		g_mutex_unlock(&mutex_);
		if (*why_not)
			Log_info("relay", "Not relaying to %s (%s): %s",
				 t->name, t->id, why_not);
		t->destroy(t);
		return 0;
	}
	struct follower *f = g_new0(struct follower, 1);
	f->target = t;
	f->queue = g_async_queue_new();
	followers_ = g_list_append(followers_, f);
	g_mutex_unlock(&mutex_);

	Log_info("relay", "Relaying to %s (%s)", t->name, t->id);
	g_thread_unref(g_thread_new("relay", follower_thread, f));
	return 1;
}

void upnp_relay_target_lost(const char *id) {
	g_mutex_lock(&mutex_);
	struct follower *f = find(id);
	if (f != NULL)
		g_async_queue_push(f->queue, command_new(CMD_QUIT, NULL, NULL));
	if (ignored_ != NULL)
		g_hash_table_remove(ignored_, id);
	const int resume = stepped_down_for_ != NULL
		&& strcmp(stepped_down_for_, id) == 0;
	if (resume) {
		g_free(stepped_down_for_);
		stepped_down_for_ = NULL;
	}
	g_mutex_unlock(&mutex_);
	if (resume)
		Log_info("relay", "The relay %s said goodbye: this renderer "
			 "relays again", id);
}

gint64 upnp_relay_since(void) {
	g_mutex_lock(&mutex_);
	const gint64 since = enabled_ ? own_since_ : 0;
	g_mutex_unlock(&mutex_);
	return since;
}

/* Setup, and helpers for tests. */

int upnp_relay_init(const struct relay_options *options, const char *own_id) {
	if (!options->enabled) {
		if (options->to || options->except)
			Log_error("relay", "--relay-to and --relay-except "
				  "need --relay; not relaying");
		return 0;
	}
	g_mutex_lock(&mutex_);
	enabled_ = 1;
	options_.enabled = TRUE;
	const int again = ignored_ != NULL;  // tests set other options
	g_strfreev(options_.to);
	g_strfreev(options_.except);
	g_free(own_id_);
	options_.to = g_strdupv(options->to);
	options_.except = g_strdupv(options->except);
	own_id_ = g_strdup(own_id);
	own_since_ = g_get_real_time();
	g_free(stepped_down_for_);
	stepped_down_for_ = NULL;
	if (again)
		g_hash_table_remove_all(ignored_);
	else
		ignored_ = g_hash_table_new_full(g_str_hash, g_str_equal,
						 g_free, NULL);
	g_mutex_unlock(&mutex_);
	if (!again && upnp_transport_add_observer(&relay_observer) != 0)
		return -1;
	Log_info("relay", "This renderer relays to %s",
		 options->to ? "the renderers named with --relay-to"
		 : "all other renderers");
	return 0;
}

int upnp_relay_start(void) {
	if (!enabled_) return 0;
	upnp_transport_register_variable_listener(on_transport_variable, NULL);
	return upnp_relay_discovery_start();
}

void upnp_relay_set_check_interval_ms(int ms) {
	g_mutex_lock(&mutex_);
	check_interval_us_ = (gint64) ms * (G_USEC_PER_SEC / 1000);
	g_mutex_unlock(&mutex_);
}

void upnp_relay_flush(void) {
	g_mutex_lock(&mutex_);
	for (GList *l = followers_; l != NULL; l = l->next) {
		struct follower *f = l->data;
		flush_pending_++;
		g_async_queue_push(f->queue, command_new(CMD_FLUSH, NULL, NULL));
	}
	while (flush_pending_ > 0)
		g_cond_wait(&flushed_, &mutex_);
	g_mutex_unlock(&mutex_);
}
