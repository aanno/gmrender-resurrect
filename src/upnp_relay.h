/* upnp_relay.h - pass this renderer's actions on to other renderers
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

/* The relay: the same music in several rooms.
 *
 * With --relay, this gmrender is the master. It passes what its control
 * point sends (SetAVTransportURI, SetNextAVTransportURI, Play, Stop, Pause,
 * Seek) on to the other renderers on the network, the followers, as a control
 * point would. Volume and mute are not passed on: each room keeps its own.
 * Followers are ordinary renderers.
 *
 * Two relays: a relay says so in its device description, with the time it
 * started. Of two relays, the one that started first stays the master, and
 * the other stops relaying and plays along as a follower, as if it had no
 * --relay (else they would pass every command back and forth). It relays
 * again when the first one says goodbye. Both log an error: --relay
 * belongs on one renderer only.
 *
 * Which renderers follow:
 *  - all renderers that are discovered (SSDP), except this one;
 *  - only those named with --relay-to, if any;
 *  - never those named with --relay-except.
 * A name is a renderer's friendly name or its UDN.
 *
 * Join idle rooms, don't take over busy ones: a follower gets the master's
 * item only if it is idle (STOPPED or NO_MEDIA_PRESENT), or still plays what
 * the master sent it. A room playing its own music keeps it, and leaves the
 * group until it is idle again. A follower that is idle while the master
 * plays (it came online, or its own music ended) joins right away: the
 * master's item, Play, and a Seek to the master's position. A follower that
 * was stopped by its own control point while in the group waits for the
 * master's next item, so that its Stop sticks.
 *
 * Restarts: the relay marks the items it sends (a <desc> element with this
 * renderer's UDN in the DIDL-Lite metadata). A restarted master has forgotten
 * what it sent, but a follower still playing a marked item is recognized as
 * its own and follows the master's next item, or right away if the master
 * plays. As a fallback (a follower that doesn't keep the metadata), a
 * follower that plays the master's current item counts as in the group too.
 *
 * The relay's logic (upnp_relay.c) talks to followers only through
 * struct relay_target. The UPnP implementation (upnp_relay_target.c)
 * discovers renderers and drives them by SOAP; tests use a fake one.
 */

#ifndef _UPNP_RELAY_H
#define _UPNP_RELAY_H

#include <glib.h>

// A renderer that can follow the master. All calls are synchronous and are
// made from the follower's own thread only; each returns 0 on success.
struct relay_target {
	const char *name;  // friendly name
	const char *id;    // UDN, e.g. "uuid:..."
	// 0, or it relays itself: when it started (µs since the epoch). See
	// "Two relays" above.
	gint64 relay_since;

	// The transport state (e.g. "PLAYING", "STOPPED"), the current URI
	// ("" if none) and its metadata (DIDL-Lite, "" if none); all to be
	// g_free()d by the caller.
	int (*get_state)(struct relay_target *t, char **state, char **uri,
			 char **meta);
	// The current track's duration and position in nanoseconds, 0 if
	// unknown. A renderer that has just been told to play may report
	// PLAYING before it really plays; this shows when it does.
	int (*get_position)(struct relay_target *t,
			    gint64 *duration, gint64 *position);
	int (*set_uri)(struct relay_target *t,
		       const char *uri, const char *meta);
	int (*set_next_uri)(struct relay_target *t,
			    const char *uri, const char *meta);
	int (*play)(struct relay_target *t, const char *speed);
	int (*stop)(struct relay_target *t);
	int (*pause)(struct relay_target *t);
	int (*seek)(struct relay_target *t,
		    const char *unit, const char *target);

	// Frees the target; called once, from its thread, when it is gone.
	void (*destroy)(struct relay_target *t);

	void *impl;  // the implementation's data
};

// The relay's settings, from the command line.
struct relay_options {
	gboolean enabled;     // --relay
	gchar **to;           // --relay-to names, NULL-terminated, or NULL
	gchar **except;       // --relay-except names, or NULL
};

// Set up the relay (nothing happens unless options->enabled). own_id is this
// renderer's UDN, which never follows itself. Call before the UPnP device is
// started: it registers the relay as an observer of the transport.
// Returns 0, or -1 on an error (logged).
int upnp_relay_init(const struct relay_options *options, const char *own_id);

// Start relaying: follow the master's transport state, and find followers.
// Call after the UPnP device and the transport are started (libupnp is
// initialized then). Returns 0, or -1 on an error (logged).
int upnp_relay_start(void);

// For the implementation of struct relay_target: start finding renderers
// (upnp_relay_target.c). Returns 0, or -1 on an error (logged).
int upnp_relay_discovery_start(void);

// For implementations of struct relay_target: a renderer was found. The
// relay takes it over if it should follow (and calls destroy() when it is
// gone), or destroys it right away. Returns 1 if taken over, else 0.
int upnp_relay_target_found(struct relay_target *target);

// A renderer said goodbye (UDN). Its follower, if any, ends; if it was
// left out, it is looked at again when it comes back. If it is the relay
// this one stepped down for, this one relays again.
void upnp_relay_target_lost(const char *id);

// For the device description: when this relay started (µs since the
// epoch), or 0 without --relay.
gint64 upnp_relay_since(void);

// Is a target with this UDN followed already, or known not to follow?
// (Saves reading its description again.)
int upnp_relay_has_target(const char *id);

// Do two URLs name the same item: the same but for the host (a media server
// with an IPv4 and an IPv6 address)? Exported for the tests.
int upnp_relay_same_item(const char *a, const char *b);

// The relay's mark (see "Restarts" above): the metadata with a <desc> element
// naming the relay 'id' added to its item (g_free()). Metadata without an
// item, e.g. "", stays as it is. Exported for the tests.
char *upnp_relay_mark(const char *meta, const char *id);
// Does the metadata carry the mark of the relay 'id'?
int upnp_relay_marked_by(const char *meta, const char *id);

// For tests: how often followers are checked (default 5 s), and waiting
// until every follower has handled what was sent to it so far.
void upnp_relay_set_check_interval_ms(int ms);
void upnp_relay_flush(void);

#endif /* _UPNP_RELAY_H */
