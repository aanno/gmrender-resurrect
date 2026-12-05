/* upnp_relay_target.c - other renderers on the network, for the relay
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

/* The UPnP implementation of struct relay_target (upnp_relay.h): this
 * renderer also acts as a control point. It searches for MediaRenderer
 * devices (SSDP) at the start and every minute, follows their announcements
 * (alive, byebye), reads each one's description (friendly name, UDN, the
 * AVTransport control URL), and drives it with SOAP actions. Which of them
 * follow is upnp_relay.c's decision. */

#ifdef HAVE_CONFIG_H
#  include "config.h"
#endif

#include "upnp_relay.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <upnp.h>
#include <upnptools.h>
#include <ixml.h>

#include "logging.h"
#include "upnp_device.h"
#include "upnp_compat.h"

#define RENDERER_TYPE "urn:schemas-upnp-org:device:MediaRenderer:1"
#define SEARCH_INTERVAL_S 60
#define SEARCH_MX 3  // seconds renderers may take to answer a search

#ifndef UPNP_HAVE_CLIENT

int upnp_relay_discovery_start(void) {
	Log_error("relay", "This libupnp was built without control point "
		  "support (UPNP_HAVE_CLIENT): --relay can't work");
	return -1;
}

#else

static UpnpClient_Handle client_ = -1;
static GThreadPool *fetchers_ = NULL;  // read descriptions
static GMutex mutex_;
static GHashTable *fetching_ = NULL;   // locations being read

struct upnp_target {
	struct relay_target base;
	char *name;
	char *id;
	char *control_url;
	char *service_type;
};

/* SOAP. */

static IXML_Document *new_action(const struct upnp_target *t,
				  const char *action) {
	IXML_Document *doc = NULL;
	UpnpAddToAction(&doc, action, t->service_type, "InstanceID", "0");
	return doc;
}

static void add_arg(IXML_Document **doc, const struct upnp_target *t,
		    const char *action, const char *name, const char *value) {
	UpnpAddToAction(doc, action, t->service_type, name, value);
}

// The text of the first element 'tag' in doc, or NULL (g_free()).
static char *element_text(IXML_Document *doc, const char *tag) {
	IXML_NodeList *nodes = ixmlDocument_getElementsByTagName(doc, tag);
	if (nodes == NULL) return NULL;
	char *result = NULL;
	IXML_Node *element = ixmlNodeList_item(nodes, 0);
	IXML_Node *text = element ? ixmlNode_getFirstChild(element) : NULL;
	if (element != NULL) {
		const char *value = text ? ixmlNode_getNodeValue(text) : "";
		result = g_strdup(value ? value : "");
	}
	ixmlNodeList_free(nodes);
	return result;
}

// Send the action; returns 0 on success. With response != NULL, the
// response document is handed over (ixmlDocument_free()).
static int send_action(const struct upnp_target *t, const char *action,
		       IXML_Document *request, IXML_Document **response) {
	IXML_Document *answer = NULL;
	int rc = UpnpSendAction(client_, t->control_url, t->service_type,
				NULL, request, &answer);
	ixmlDocument_free(request);
	if (rc != UPNP_E_SUCCESS) {
		Log_error("relay", "%s: %s: %s (%d)", t->name, action,
			  rc > 0 ? "error from the renderer"
			  : UpnpGetErrorMessage(rc), rc);
		if (answer) ixmlDocument_free(answer);
		return -1;
	}
	if (response != NULL)
		*response = answer;
	else if (answer)
		ixmlDocument_free(answer);
	return 0;
}

static int simple_action(struct relay_target *base, const char *action) {
	struct upnp_target *t = base->impl;
	return send_action(t, action, new_action(t, action), NULL);
}

static int target_get_state(struct relay_target *base,
			    char **state, char **uri, char **meta) {
	struct upnp_target *t = base->impl;
	IXML_Document *answer = NULL;
	if (send_action(t, "GetTransportInfo",
			new_action(t, "GetTransportInfo"), &answer) != 0)
		return -1;
	*state = element_text(answer, "CurrentTransportState");
	ixmlDocument_free(answer);
	answer = NULL;
	if (send_action(t, "GetMediaInfo",
			new_action(t, "GetMediaInfo"), &answer) != 0)
		return -1;
	*uri = element_text(answer, "CurrentURI");
	*meta = element_text(answer, "CurrentURIMetaData");
	ixmlDocument_free(answer);
	if (*uri == NULL) *uri = g_strdup("");
	if (*meta == NULL) *meta = g_strdup("");
	return *state != NULL ? 0 : -1;
}

// "H+:MM:SS[.F+]" (UPnP AVTransport, section 2.2.15) in nanoseconds; 0 for
// anything else, such as "NOT_IMPLEMENTED".
static gint64 parse_time(const char *text) {
	unsigned long h, m;
	double s;
	if (text == NULL || sscanf(text, "%lu:%lu:%lf", &h, &m, &s) != 3
	    || m > 59 || s < 0 || s >= 60)
		return 0;
	return ((gint64) h * 3600 + (gint64) m * 60) * 1000000000
		+ (gint64) (s * 1e9);
}

static int target_get_position(struct relay_target *base,
			       gint64 *duration, gint64 *position) {
	struct upnp_target *t = base->impl;
	IXML_Document *answer = NULL;
	if (send_action(t, "GetPositionInfo",
			new_action(t, "GetPositionInfo"), &answer) != 0)
		return -1;
	char *d = element_text(answer, "TrackDuration");
	char *p = element_text(answer, "RelTime");
	ixmlDocument_free(answer);
	*duration = parse_time(d);
	*position = parse_time(p);
	g_free(d);
	g_free(p);
	return 0;
}

static int uri_action(struct relay_target *base, const char *action,
		      const char *uri_arg, const char *meta_arg,
		      const char *uri, const char *meta) {
	struct upnp_target *t = base->impl;
	IXML_Document *doc = new_action(t, action);
	add_arg(&doc, t, action, uri_arg, uri);
	add_arg(&doc, t, action, meta_arg, meta ? meta : "");
	return send_action(t, action, doc, NULL);
}

static int target_set_uri(struct relay_target *base,
			  const char *uri, const char *meta) {
	return uri_action(base, "SetAVTransportURI", "CurrentURI",
			  "CurrentURIMetaData", uri, meta);
}

static int target_set_next_uri(struct relay_target *base,
			       const char *uri, const char *meta) {
	return uri_action(base, "SetNextAVTransportURI", "NextURI",
			  "NextURIMetaData", uri, meta);
}

static int target_play(struct relay_target *base, const char *speed) {
	struct upnp_target *t = base->impl;
	IXML_Document *doc = new_action(t, "Play");
	add_arg(&doc, t, "Play", "Speed", speed ? speed : "1");
	return send_action(t, "Play", doc, NULL);
}

static int target_stop(struct relay_target *base) {
	return simple_action(base, "Stop");
}

static int target_pause(struct relay_target *base) {
	return simple_action(base, "Pause");
}

static int target_seek(struct relay_target *base,
		       const char *unit, const char *target) {
	struct upnp_target *t = base->impl;
	IXML_Document *doc = new_action(t, "Seek");
	add_arg(&doc, t, "Seek", "Unit", unit);
	add_arg(&doc, t, "Seek", "Target", target);
	return send_action(t, "Seek", doc, NULL);
}

static void target_destroy(struct relay_target *base) {
	struct upnp_target *t = base->impl;
	g_free(t->name);
	g_free(t->id);
	g_free(t->control_url);
	g_free(t->service_type);
	g_free(t);
}

static struct upnp_target *target_new(const char *name, const char *id,
				      const char *control_url,
				      const char *service_type) {
	struct upnp_target *t = g_new0(struct upnp_target, 1);
	t->name = g_strdup(name);
	t->id = g_strdup(id);
	t->control_url = g_strdup(control_url);
	t->service_type = g_strdup(service_type);
	t->base.name = t->name;
	t->base.id = t->id;
	t->base.get_state = target_get_state;
	t->base.get_position = target_get_position;
	t->base.set_uri = target_set_uri;
	t->base.set_next_uri = target_set_next_uri;
	t->base.play = target_play;
	t->base.stop = target_stop;
	t->base.pause = target_pause;
	t->base.seek = target_seek;
	t->base.destroy = target_destroy;
	t->base.impl = t;
	return t;
}

/* Descriptions. */

// The text of the first descendant 'tag' of element, or NULL (g_free()).
// A device's own elements come before its embedded devices (deviceList),
// so the first one found is its own.
static char *child_text(IXML_Element *element, const char *tag) {
	IXML_NodeList *nodes = ixmlElement_getElementsByTagName(element, tag);
	if (nodes == NULL) return NULL;
	char *result = NULL;
	IXML_Node *node = ixmlNodeList_item(nodes, 0);
	IXML_Node *text = node ? ixmlNode_getFirstChild(node) : NULL;
	const char *value = text ? ixmlNode_getNodeValue(text) : NULL;
	if (value != NULL) result = g_strstrip(g_strdup(value));
	ixmlNodeList_free(nodes);
	return result;
}

// The AVTransport service of a device: its control URL (absolute) and type.
// Does the device say that it relays itself (UPNP_RELAY_ELEMENT)? Since
// when (µs since the epoch), or 0.
static gint64 relay_since(IXML_Element *device) {
	IXML_NodeList *nodes = ixmlElement_getElementsByTagNameNS(
		device, UPNP_RELAY_NAMESPACE, UPNP_RELAY_ELEMENT);
	if (nodes == NULL) return 0;
	IXML_Node *node = ixmlNodeList_item(nodes, 0);
	IXML_Node *text = node ? ixmlNode_getFirstChild(node) : NULL;
	const char *value = text ? ixmlNode_getNodeValue(text) : NULL;
	gint64 result = 0;
	if (value != NULL) {
		result = g_ascii_strtoll(value, NULL, 10);
		if (result <= 0) result = 1;  // a relay, since an unknown time
	}
	ixmlNodeList_free(nodes);
	return result;
}

static int find_avtransport(IXML_Element *device, const char *base,
			    char **control_url, char **service_type) {
	IXML_NodeList *services =
		ixmlElement_getElementsByTagName(device, "service");
	if (services == NULL) return -1;
	int rc = -1;
	const unsigned long n = ixmlNodeList_length(services);
	for (unsigned long i = 0; i < n && rc != 0; ++i) {
		IXML_Element *service =
			(IXML_Element *) ixmlNodeList_item(services, i);
		char *type = child_text(service, "serviceType");
		char *control = child_text(service, "controlURL");
		if (type && control && strstr(type, ":AVTransport:")) {
			char *absolute = NULL;
			if (UpnpResolveURL2(base, control, &absolute)
			    == UPNP_E_SUCCESS) {
				*control_url = g_strdup(absolute);
				*service_type = g_strdup(type);
				free(absolute);
				rc = 0;
			}
		}
		g_free(type);
		g_free(control);
	}
	ixmlNodeList_free(services);
	return rc;
}

// Read the description at location, and offer every MediaRenderer in it
// (usually the root device) to the relay.
static void fetch_description(gpointer data, gpointer unused) {
	(void) unused;
	char *location = data;
	IXML_Document *doc = NULL;
	int rc = UpnpDownloadXmlDoc(location, &doc);
	if (rc != UPNP_E_SUCCESS) {
		Log_info("relay", "Can't read the description %s: %s",
			 location, UpnpGetErrorMessage(rc));
	} else {
		char *url_base = element_text(doc, "URLBase");
		const char *base = (url_base && *url_base) ? url_base : location;
		IXML_NodeList *devices =
			ixmlDocument_getElementsByTagName(doc, "device");
		const unsigned long n = devices ? ixmlNodeList_length(devices) : 0;
		for (unsigned long i = 0; i < n; ++i) {
			IXML_Element *device =
				(IXML_Element *) ixmlNodeList_item(devices, i);
			char *type = child_text(device, "deviceType");
			char *id = child_text(device, "UDN");
			char *name = child_text(device, "friendlyName");
			char *control_url = NULL, *service_type = NULL;
			if (type && id && strstr(type, ":MediaRenderer:")
			    && !upnp_relay_has_target(id)
			    && find_avtransport(device, base, &control_url,
						&service_type) == 0) {
				struct upnp_target *t = target_new(
					name ? name : id, id,
					control_url, service_type);
				t->base.relay_since = relay_since(device);
				upnp_relay_target_found(&t->base);
			}
			g_free(type);
			g_free(id);
			g_free(name);
			g_free(control_url);
			g_free(service_type);
		}
		if (devices) ixmlNodeList_free(devices);
		g_free(url_base);
		ixmlDocument_free(doc);
	}
	g_mutex_lock(&mutex_);
	g_hash_table_remove(fetching_, location);  // frees location
	g_mutex_unlock(&mutex_);
}

/* Discovery. */

static void found(const char *id, const char *type, const char *location) {
	if (id == NULL || location == NULL || *location == '\0') return;
	// Announcements come for every device and service of a renderer;
	// searches answer with the renderer type. Others are no renderers.
	if (type != NULL && *type && strstr(type, ":MediaRenderer:") == NULL)
		return;
	// The UDN part of the id ("uuid:...::urn:...").
	char *udn = g_strdup(id);
	char *sep = strstr(udn, "::");
	if (sep) *sep = '\0';
	const int known = upnp_relay_has_target(udn);
	g_free(udn);
	if (known) return;

	g_mutex_lock(&mutex_);
	const int new_location = !g_hash_table_contains(fetching_, location);
	if (new_location) {
		char *copy = g_strdup(location);
		g_hash_table_add(fetching_, copy);
		g_thread_pool_push(fetchers_, copy, NULL);
	}
	g_mutex_unlock(&mutex_);
}

static UPNP_CALLBACK(on_client_event, type, event, cookie) {
	(void) cookie;
	switch (type) {
	case UPNP_DISCOVERY_SEARCH_RESULT:
	case UPNP_DISCOVERY_ADVERTISEMENT_ALIVE:
	case UPNP_DISCOVERY_ADVERTISEMENT_BYEBYE: {
#if UPNP_VERSION < 10800
		const struct Upnp_Discovery *d = event;
		const char *id = d->DeviceId;
		const char *device_type = d->DeviceType;
		const char *location = d->Location;
		const int error = d->ErrCode;
#else
		const UpnpDiscovery *d = event;
		const char *id = UpnpDiscovery_get_DeviceID_cstr(d);
		const char *device_type = UpnpDiscovery_get_DeviceType_cstr(d);
		const char *location = UpnpDiscovery_get_Location_cstr(d);
		const int error = UpnpDiscovery_get_ErrCode(d);
#endif
		if (error != UPNP_E_SUCCESS) break;
		if (type == UPNP_DISCOVERY_ADVERTISEMENT_BYEBYE) {
			if (id && strstr(id, "::") == NULL)
				upnp_relay_target_lost(id);
		} else {
			found(id, device_type, location);
		}
		break;
	}
	default:
		break;
	}
	return 0;
}

static gpointer search_thread(gpointer unused) {
	(void) unused;
	for (;;) {
		int rc = UpnpSearchAsync(client_, SEARCH_MX, RENDERER_TYPE,
					 NULL);
		if (rc != UPNP_E_SUCCESS)
			Log_error("relay", "Searching renderers: %s",
				  UpnpGetErrorMessage(rc));
		g_usleep(SEARCH_INTERVAL_S * G_USEC_PER_SEC);
	}
	return NULL;
}

int upnp_relay_discovery_start(void) {
	fetching_ = g_hash_table_new_full(g_str_hash, g_str_equal,
					  g_free, NULL);
	fetchers_ = g_thread_pool_new(fetch_description, NULL, 2, FALSE, NULL);
	int rc = UpnpRegisterClient(on_client_event, NULL, &client_);
	if (rc != UPNP_E_SUCCESS) {
		Log_error("relay", "Can't act as a control point: %s",
			  UpnpGetErrorMessage(rc));
		return -1;
	}
	g_thread_unref(g_thread_new("relay-search", search_thread, NULL));
	Log_info("relay", "Searching renderers to relay to");
	return 0;
}

#endif /* UPNP_HAVE_CLIENT */
