# The relay in gmrender-resurrect: implementation and alternatives

The fork's notes on the relay, on branch `aanno/relay`. This file is not meant for
the upstream pull request. The user's documentation of the options is in
[INSTALL.md](INSTALL.md), "--relay, --relay-to and --relay-except". The design, and how
the relay fits the Snapcast DLNA proof of concept, are in `docs/dlna.md` of
gstreamer-snapcast-rs, "Alternative: a relay in gmrender".

Status (2026-12-04): built on upstream master, without any Snapcast code, as a
candidate for upstream. 24 unit tests pass, and it was tested end to end with two
gmrenders in a devcontainer. The host test with BubbleUPnP (gstreamer-snapcast-rs
`docs/testing-host.md`, test 26) and the merge into `aanno/fixes` are next.

## What it does

With `--relay`, this gmrender is the **master**. It passes on what its control point
sends it to the other renderers on the network, the **followers**, as a control point
would. It passes on SetAVTransportURI, SetNextAVTransportURI, Play, Stop, Pause and
Seek. It doesn't pass on volume or mute.

- **Which renderers follow:** all that are discovered, except this one. With
  `--relay-to`, only the named ones; never those named with `--relay-except`. A name is
  a friendly name or a UDN.
- **Join idle rooms, don't take over busy ones.**
  - A follower gets the master's item only if it is idle (`STOPPED`,
    `NO_MEDIA_PRESENT`), or still plays what the master sent it last.
  - A room that plays its own music keeps it, and leaves the group.
  - "What the master sent it" means the same item, even under another address of the
    media server: URLs that differ only in the host (dms's IPv4 and IPv6 address)
    count as the same. Two control points may pick different addresses; BubbleUPnP
    and YAACC did (host test 27, 2026-12-05).
- **A late joiner joins right away.** A follower that is idle while the master plays
  (it came online, or its own music ended) gets the master's item, then Play, then a
  Seek to the master's position.
- **Stop on the master stops every room.** A room stopped by its own control point
  stays stopped until the master's next item.
- **A restarted master takes its rooms back.** The relay marks every item it sends
  (a `<desc>` element with its UDN in the DIDL-Lite metadata). A restarted master
  has forgotten what it sent, but a room that still plays a marked item is its own:
  it follows the master's next item, or right away if the master plays already.
  Without the mark, the master would take the room for busy and leave it alone, so
  the rooms would play different tracks (host test 28, 2026-12-05). As a fallback,
  for renderers that don't keep the metadata, a room that plays the master's
  current item counts as in the group too.
- **Two masters:** the one that started first stays the master. The other stops
  relaying and plays along as a follower, as if it had no `--relay`, and relays
  again once the first one says goodbye. Both log an error. (Until 2026-12-04 they
  left each other out, so neither played along; host test 26 showed that this
  helps nobody.)

## The code

### Layers

```
 control point
      │ SOAP
      ▼
 upnp_transport.c ── struct transport_observer ──►  upnp_relay.c        ◄── output.c
 (AVTransport actions,   (what was sent)             (the rules, one      output_get_position()
  TransportState) ──── variable listener ─────────►   thread per          output_controls_are_shared()
                         (what the master does)       follower)
                                                         │ struct relay_target
                                                         ▼
                                     upnp_relay_target.c        test_relay.c
                                     (SSDP discovery,           (fake renderers,
                                      SOAP to followers)         make check)
```

### Interfaces

C has no traits; the interfaces are structs of function pointers.

| Interface | Where | Who implements it | Who uses it |
|---|---|---|---|
| `struct transport_observer`: `set_uri`, `set_next_uri`, `play`, `stop`, `pause`, `seek` | `upnp_transport.h` | the relay (`relay_observer`) | `upnp_transport.c` calls it after each action it carried out (up to 4 observers) |
| `struct relay_target`: `get_state`, `get_position`, `set_uri`, `set_next_uri`, `play`, `stop`, `pause`, `seek`, `destroy` | `upnp_relay.h` | `upnp_relay_target.c` (UPnP), `test_relay.c` (fake) | `upnp_relay.c` only |
| `output_module.controls_are_shared()` (optional) | `output_module.h` | an output whose Pause and Seek reach every room anyway (a Snapcast session; not upstream) | the relay: then it forwards neither Pause nor Seek, and a late joiner gets no Seek |
| `upnp_relay_target_found()`, `_lost()`, `_has_target()` | `upnp_relay.h` | `upnp_relay.c` | the target implementation reports renderers that come and go |

The rules know nothing about SSDP, SOAP or XML, and the UPnP side makes no decisions.
Each side can change, or be replaced, without touching the other. The third
alternative below relies on that.

### Files

| File | Lines | What |
|---|---|---|
| `src/upnp_relay.h` | 142 | the interfaces and the rules, documented at the top |
| `src/upnp_relay.c` | 730 | the rules: the master's state, one follower per renderer, joining, leaving, late joins, checks |
| `src/upnp_relay_target.c` | 459 | discovery and SOAP |
| `src/test_relay.c` | 605 | 16 GTest cases with fake renderers (`make check`) |
| changes to upstream files | about 160 | below |

**What changes in upstream files:**
- **`upnp_transport.{c,h}`:** the observers, and one call after each action. Stop
  notifies the observers also when already stopped; Play and Pause only when they
  worked. Also a separate fix: Seek accepts fractions of a second (`0:01:15.250`).
- **`output_module.h` and `output.{c,h}`:** `controls_are_shared`, NULL by default.
- **`upnp_device.{c,h}`:** `relay_since`, when this relay started (µs since the
  epoch, 0 without `--relay`). When it is set, the description says
  `<gmr:relay xmlns:gmr="urn:schemas-gmrender-resurrect:relay-1-0">SINCE</gmr:relay>`.
  The element has a prefix because libupnp's parser ignores a default namespace that is
  declared on the element itself.
- **`main.c`:** the three options, `upnp_relay_init()` before the device starts, and
  `upnp_relay_start()` after the transport is up.
- **`Makefile.am`:** the sources and `test_relay`.

### How the rules work

- **The master's state** comes from two places:
  - the observer tells what the control point sent: the URI, the next URI, the
    speed;
  - `TransportState`, through the transport's variable listener, tells what the
    master really does. That is how the relay notices that a track ended by itself.
- **One follower per renderer:** a thread and a `GAsyncQueue` of commands. All calls
  to a renderer are synchronous, but only on its own thread, so a slow or offline
  renderer holds up only itself.
  - Commands are queued under the relay's mutex, together with the master's state
    they bring about.
- **Checks:** when its queue has been empty for 5 s, a follower checks the renderer
  (`GetTransportInfo`, `GetMediaInfo`). A check acts only while nothing is queued,
  because otherwise it would repeat what the queue is about to do.
  - Busy with something of its own → it leaves the group.
  - Not in the group, but playing the master's item → in the group again, without
    a command (a restarted master; then a realignment, if it is off).
  - Not in the group, but playing an item marked by this relay → a late join.
  - Plays the master's item, but more than 2 s off the master's position → Seek to
    the master's position (as in a late join, steps 3–4). That happens when another
    control point sends it the same item (it starts from the beginning) or seeks it.
    At most twice per item, so a renderer that can't seek isn't sent Seek every 5 s.
  - Idle while the master plays, and not stopped by its own control point → a late
    join.
  - Idle in the group while the master plays → its own control point stopped it,
    once that has been seen in two checks in a row. A single check could be the end
    of a track.
- **A late join:**
  1. the master's URI (and next URI), then Play;
  2. wait (up to 5 s) until the renderer really plays: it knows the duration, or its
     position moved. A renderer says `PLAYING` as soon as it accepts Play, and a Seek
     sent before its pipeline runs is lost (seen in the tests);
  3. Seek to the master's position, in milliseconds;
  4. after 1 s, compare the positions: if they are more than 2 s apart, seek once
     more. A renderer that still reports the last track's duration looks as if it
     plays already, so the first Seek can get lost; the retry fixed that in the
     tests.
- **The mark:** `<desc id="relay" nameSpace="urn:gmrender-resurrect:relay">UDN</desc>`,
  added before the item's `</item>` in what SetAVTransportURI and
  SetNextAVTransportURI send. DIDL-Lite allows `desc` for data of other namespaces;
  control points ignore it. Renderers hand the metadata back as `CurrentURIMetaData`
  (GetMediaInfo, which the checks read anyway). gmrender keeps unknown elements also
  when it puts a stream's title into the metadata. Metadata without an item (a
  control point that sends none) can't be marked; the fallback covers it. The check
  is lenient (the namespace and the UDN anywhere in the text), because a renderer may
  write the XML back differently.
- **Failures:** after 3 failed calls in a row a follower is dropped. Discovery finds it
  again later.
- **Two relays:** a relay that finds another one compares their start times from
  the description marks (the UDN decides a tie), so both reach the same verdict
  without talking to each other.
  - The later one quits its followers and follows nobody. While it is stepped
    down, discovery asks it about no one.
  - The earlier one treats the later one as an ordinary follower.
  - When the earlier one says goodbye (BYEBYE), the later one relays again; its
    followers are found at the next search (within a minute). A relay that
    vanishes without a goodbye (a crash) leaves the other stepped down until it
    is restarted.
- **Rejected renderers** (filtered out by name) are remembered by UDN, so that
  their descriptions aren't read again on every announcement. A BYEBYE clears the
  entry, because a renderer may come back without `--relay`.
- **Discovery:**
  - `UpnpRegisterClient`, and `UpnpSearchAsync` for `MediaRenderer:1` at the start and
    every 60 s, plus ALIVE and BYEBYE announcements.
  - Descriptions are read with `UpnpDownloadXmlDoc` on a thread pool, the control URL
    is resolved with `UpnpResolveURL2`, and the SOAP calls use `UpnpSendAction`.
  - A libupnp without client support (`UPNP_HAVE_CLIENT`) gets a stub that refuses
    `--relay` with an error.

### Tests

`make check` runs `test_relay`, which needs no network:
- an idle follower joins, a busy one is left alone, a follower with its own track
  leaves;
- late joiners: the plain case, a slow start, a lost Seek sent again;
- shared controls aren't forwarded;
- a follower's own Stop sticks until the next item;
- the next URI and a gapless switch;
- the end of a track is no own stop;
- an unreachable follower is dropped;
- names select followers;
- a room that played its own music after its own Stop joins when that ends;
- two relays: a later one follows, an earlier one makes us step down (and
  we relay again when it is gone), the UDN decides a tie.

End to end in the devcontainer: two gmrenders, `fakesink sync=true`, a file from an
HTTP server with Range support. Seeks need Range: Python's `http.server` has no Range
support, and seeks failed with it. Late joiners ended within 13 ms of the master.

### Limits

- **Not in sync, only in step:** each room fetches the media and plays it on its own
  clock. Often within tens of milliseconds, but up to a second. With Snapcast sessions
  (the `aanno/fixes` branch), the rooms are in sync.
- **One way:** commands sent to a follower directly aren't relayed.
- **"Idle" is a guess:** a room stopped on purpose a minute ago joins the master's next
  item; `--relay-except` is for rooms that should never join.
- The master must be a gmrender with `--relay`. The third alternative below lifts
  that limit.

## Ways to offer it

About 2,140 new lines in a pull request (2026-12-04; this file isn't part of it):
- about 160 change upstream's files;
- about 1,330 are the relay's own files: 975 of code, the rest comments and blank
  lines;
- 605 are the unit test, and 38 the documentation.

Four ways, which can be combined.

### 1. A pull request, split in two

- **First PR: the observers in `upnp_transport`** (about 60 lines). They are a general
  hook ("tell me what the control point sent"), and they are the only part upstream
  has to maintain inside its own code.
- **Second PR: the relay** as an optional module, perhaps behind a configure switch
  (`--enable-relay`), so that it isn't even compiled by default. The tests and
  documentation come with it.

Reviewers see the small part that touches their code first; the rest sits apart.

### 2. A fork with only the relay

Feasible, and cheap to keep:
- **Few conflicts:** they can only come from the ~160 lines in upstream files, which are
  small additions in a few places. Upstream changes rarely (its README says so), so
  merging its `master` into `aanno/relay` now and then will mostly be conflict-free.
  `make check` shows whether the relay still works.
- **`aanno/fixes`** (Snapcast) merges `aanno/relay` the same way: two branches on one
  upstream.
- **The real cost is distribution, not merging:** distributions ship upstream's
  gmrender, so users would have to build the fork, or the fork ships its own
  packages.

### 3. Observers and plugins in gmrender, the relay as a shared library

gmrender would provide the observers and a plugin loader. The relay would be a
shared library loaded at startup (`--plugin=relay` or a plugin directory).

**How:**
- **Loading:** GLib's `GModule` (`g_module_open`, `g_module_symbol`). GLib is already
  a dependency, and `GModule` is portable.
- **Entry point:** each plugin exports one symbol, e.g. `gmr_plugin_init(const struct
  gmr_plugin_api *api, int api_version)`, and returns its own struct: a name, a
  `GOptionGroup` for its options, `start()` and `stop()`.
- **What the relay needs from gmrender:**
  - registering a transport observer and a variable listener;
  - `output_get_position` and `output_controls_are_shared`;
  - logging;
  - the renderer's UDN;
  - a way to add an element to the device description (the two-master mark);
  - the point in startup where libupnp is ready. The plugin then uses libupnp in the
    same process for its own control point.
- **Building:** gmrender installs a header, and perhaps a `gmrender-plugin.pc`, so that
  plugins can be built outside its tree.

**Pros:**
- Upstream keeps only the observers and the loader (estimate: about 250 lines), not
  the relay's rules.
- The relay ships and releases on its own, without a fork of gmrender. A distribution
  can package it as `gmrender-relay`.
- **One mechanism for other extensions too.** The Snapcast extension of `aanno/fixes`
  could become one, but not easily: it lives in `output_gstreamer`'s pipeline.
  - A smaller step would make the existing `struct output_module` loadable: an output
    plugin "gstreamer with Snapcast sessions".
  - Output modules are an interface already, so that fits gmrender's design.
  - The Snapcast extension would still need the output → UPnP hooks (pause, volume
    and URI changed elsewhere), which are a PR candidate of their own.

**Cons:**
- **A stable plugin API is a promise upstream has to keep.** The API grows with each
  plugin's needs (the relay already needs the description hook and the startup
  order). An API version check protects users from crashes, but every break means
  rebuilding the plugins.
- **"A plugin system for one plugin"** can be a harder sell than the relay itself,
  unless a second plugin (Snapcast, MPRIS) shows the need.
- **Plugins run inside gmrender** with the same rights and the same libupnp. A
  crashing plugin takes the renderer down.
- **Still two packages** for users who want the relay.

**Verdict:** a real option, and the better one if upstream wants extensions in
general. For the relay alone, the split PR (1) asks less of upstream. Worth asking the
maintainer which he prefers before building it.

### 4. A standalone relay: any renderer can be the master

A small program of its own: a UPnP control point, not a renderer. It watches one
renderer (the master) and drives the others. gmrender doesn't change at all, and the
master can be any renderer: a TV, a DLNA speaker, an unchanged gmrender.

**How it sees the master:**
- **Events:** it subscribes to the master's AVTransport events (GENA,
  `UpnpSubscribe`). `LastChange` carries:
  - `TransportState`;
  - `AVTransportURI` and its metadata;
  - `NextAVTransportURI`;
  - `CurrentTrackURI`.
  Every UPnP AV renderer has to event these.
- **The position** isn't evented (by the spec, `RelativeTimePosition` stays out of
  `LastChange`): it polls `GetPositionInfo`, e.g. once a second while the master
  plays.

**From what it sees to commands:**

| The master shows | The relay sends the followers |
|---|---|
| a new `AVTransportURI` | SetAVTransportURI |
| a new `NextAVTransportURI` | SetNextAVTransportURI |
| `PLAYING` | Play |
| `PAUSED_PLAYBACK` | Pause |
| `STOPPED`, before the end of the track | Stop |
| `STOPPED` at the end of the track (position near the duration) | nothing; the followers end by themselves |
| a position jump beyond the time that passed | Seek |

**Reuse:** the separation pays off here. `upnp_relay.c` (the rules) and
`upnp_relay_target.c` (the followers) can stay almost unchanged:
- the observer callbacks are fed from the event parser instead of gmrender's action
  handlers;
- `TransportState` comes from the events;
- `output_get_position` becomes the master's `GetPositionInfo`;
- `controls_are_shared` becomes an option, on with Snapcast sessions.
- The two-relay check turns into: a master must not also be one of its own
  followers.

**Pros:**
- **Any renderer can be the master,** and no renderer needs to change. That's the
  widest reach, and it fits DLNA's idea best: plain devices that work together.
- **Nothing to upstream:** no PR and no fork. The tool is the product.
- **Its own language, if wanted:** keeping the C files saves the most work. It could
  also be Rust in gstreamer-snapcast-rs; it needs no GStreamer, so it could even live
  in the shared server daemon, which knows the sessions already.
- **One relay for several groups** is easy: master A with followers B and C, master D
  with E.

**Cons:**
- **Commands are inferred, not seen:**
  - **Seek:** a seek shows up only as a position jump, up to one poll interval late;
    a short seek (a few seconds) is hard to tell from jitter.
  - **Stop:** a Stop and the end of a track both show as `STOPPED`; the position near
    the duration tells them apart, mostly.
  - **Play on the same item:** a Play after Stop on the same item shows only as
    `PLAYING`, and the relay has to remember whether its followers stopped.
- **Later:** an event arrives after the master acted. The spec allows at most one
  `LastChange` event per 0.2 s, and renderers vary. In the gmrender relay, followers
  get the command right after the master carried it out.
- **One more program** to install and run (a service), and it must find the master by
  name or UDN.
- **Depends on the master's eventing:** a renderer with flaky GENA (some TVs drop
  subscriptions) needs renewals and a fallback to polling.

**Verdict:** the widest reach for the least upstream work, and the user likes it
(2026-12-04). Precision is the price: Pause, Play, Stop and new items follow
reliably; Seek and "stop vs end of track" are guesses. For rooms that can't hear each
other, that is likely good enough. With Snapcast sessions, Pause and Seek go through
the session anyway, so there the guesses matter less still.

#### Which language for the standalone relay? (2026-12-04)

Whatever the language, the program needs the same parts:
- discovery (SSDP);
- SOAP calls to the followers and to the master (`GetPositionInfo`);
- an event subscription to the master: GENA `SUBSCRIBE` and its renewal, a small
  HTTP server for the `NOTIFY` callbacks, and parsing `LastChange`;
- the inference (the table above), and the rules.

The rules and their 16 test cases exist in C. In any other language, the C tests serve
as the specification to port.

| | Reuse | Libraries | Fits | Effort (estimate) |
|---|---|---|---|---|
| **C** | `upnp_relay.c` and `upnp_relay_target.c` almost unchanged (about 1,200 lines and the tests) | libupnp (control point, `UpnpSubscribe`, events), GLib | gmrender: the same code, the same dependencies; could even be a second program in the gmrender tree | about a day: new are the subscription, `LastChange` parsing, the inference and `main` (about 500 lines) |
| **Rust** | none; port the rules and tests | `rupnp` 3.0: discovery, actions, and subscriptions behind its `subscribe` feature, with renewal; tokio | this repo: its language, its runtime, its test style; GStreamer-free, so it could live in the shared server daemon later | about two days |
| **Go** | none; port the rules and tests | `huin/goupnp`: discovery and generated AVTransport clients; eventing not confirmed, possibly a SUBSCRIBE/NOTIFY of our own (small in Go) | dms, our other fork: one static binary, easy to build for ARM (a Raspberry Pi) | about two days |
| **Python** (prototype) | none | `async_upnp_client`, the library behind Home Assistant's DLNA integration: discovery, actions, events, and a DLNA renderer abstraction | nothing here; another runtime to ship | half a day for a prototype |

**C** is the fastest way to a working tool, and the rules are proven code. What speaks
against it: it is the only C component that isn't part of a renderer. Also, a
long-running service that parses XML from any device on the LAN is where C's memory
safety hurts most.

**Rust** costs the port, but has two advantages:
- **The project's language:** the relay is maintained like the rest of
  gstreamer-snapcast-rs, with the same tooling, `make check` and conventions.
- **A path into the daemon:** the daemon knows the Snapcast sessions, and it serves
  Snapweb. A relay inside it could take its groups from Snapweb ("these rooms play
  together") instead of the command line. With a session as the master, it needs no
  inference at all. That is the "group set at run time" from `docs/dlna.md`, which no
  other option gives.

  **Not pursued (the user, 2026-12-05):** it would help only with Snapcast sessions,
  and the relay is meant for all renderers. The standalone relay is being built as a
  proof of concept in Rust in gstreamer-snapcast-rs (`docs/dlna-relay.md` there), on
  `rupnp` (forked where its subscriptions need fixes, which go upstream).

**Go** suits a standalone tool for everyone (one binary, any platform), and dms
shows we can maintain Go. But it adds the relay to a code base that has nothing to do
with relaying, and the daemon path isn't open.

**Python with `async_upnp_client`** is not for shipping here. It is the quickest way to
test the inference against real renderers, though: TVs, speakers, BubbleUPnP as the
control point. Home Assistant has already met many renderers' quirks (flaky
subscriptions, missing events), and the library handles them.

**Recommendation:**
1. **Rust in this repo**, as a GStreamer-free crate (a library and a small binary),
   if the standalone relay is to become part of the project, and especially if
   Snapweb groups should drive it later.
2. **C**, reusing the gmrender code, if a working tool for plain DLNA is wanted
   quickly and the daemon path doesn't matter.
3. Either way, first check the inference against real renderers. A short prototype
   (Python, or the C code) answers what can't be learned from gmrender alone: how
   quickly other renderers send `LastChange`, and whether a Seek and the end of a
   track can be told apart reliably.

Library facts, to confirm before choosing:
- `rupnp`'s subscription API (feature `subscribe`, `subscribe()` with a timeout,
  `renew()`): [docs.rs, rupnp](https://docs.rs/rupnp),
  [its subscribe example](https://docs.rs/crate/rupnp/latest/source/examples/subscribe.rs).
- `async_upnp_client`'s DLNA profile and event handler:
  [PyPI](https://pypi.org/project/async-upnp-client),
  [dlna.py](https://sources.debian.org/src/async-upnp-client/0.45.0-2/async_upnp_client/profiles/dlna.py).
- `goupnp`'s eventing support: not found, to check in its repository.

### Summary

| | Upstream must take | Master | Precision | Distribution |
|---|---|---|---|---|
| 1. Split PR | ~60 lines, then the relay module | gmrender | exact (sees the commands) | with gmrender |
| 2. Fork | nothing | the fork's gmrender | exact | own builds or packages |
| 3. Plugins | observers and loader (~250), a stable API | gmrender | exact | a plugin package |
| 4. Standalone | nothing | any renderer | inferred (Seek, Stop vs end of track) | a tool of its own |

1 and 4 don't exclude each other. The gmrender relay is exact where gmrender is the
master. The standalone relay covers every other master, reusing the same rules and
follower code.
