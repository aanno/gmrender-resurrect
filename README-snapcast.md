# Snapcast sessions in gmrender-resurrect (proof of concept)

This fork of gmrender-resurrect can play **synchronized multiroom sessions**: when
the media server offers an item as a [Snapcast](https://github.com/badaix/snapcast)
session, gmrender plays the session instead of the file. Every room that plays the
same item joins the same session and plays in sync. Pause, seek and the end of the
track act on every room in the session.

It is a proof of concept of
[gstreamer-snapcast-rs](https://github.com/aanno/gstreamer-snapcast-rs), which also
has the design (`docs/dlna.md`), the protocol (`docs/dlna-snapcast-protocol.md`)
and the tests (`docs/dlna-tests.md`, `docs/testing-host.md`). The matching media
server is the [dms fork](https://github.com/aanno/dms) (`README-snapcast.md`
there). Control points (e.g. BubbleUPnP) need no changes.

## How it works

1. A control point sets an item's ordinary `http://` URL (`SetAVTransportURI`), as
   always.
2. With `--snapcast-sessions`, gmrender first asks the media server for a session.
   It sends `HEAD` with `Accept: audio/x-snapcast-tcp`, and if the answer has that
   type, sends a `GET`. The answer is the session's URI, e.g.
   `snapcast-tcp://192.168.1.2:1704/dms-2b5de2b3edd9?control=1705`. Any other
   server answers with the media's type, and gmrender plays the URL as before.
3. GStreamer's `playbin` plays the session URI. It picks `snapsrc` (from
   gstreamer-snapcast-rs) by the URI scheme. `snapsrc` joins that Snapcast stream.
4. While a session plays, the UPnP actions go to the session instead of to
   `playbin`:
   - **Pause, Play, Seek** become Snapcast player commands (`Stream.Control`). They
     reach the sender, so every room pauses or seeks together. `playbin` keeps
     playing; while the session is paused, `snapsrc` plays silence.
   - **Position and duration** come from the session, not from `playbin`.
   - **The end of the track** is the session's `stopped`. gmrender then moves to
     the next URI as after an end of stream.
   - **Pause and play from elsewhere** (another room, Snapweb) show in this room's
     transport state (`PAUSED_PLAYBACK`, `PLAYING`).
   - **Stop** leaves the session; this room alone stops.
5. **The volume:** one volume per room. The control point, Snapweb and the
   desktop's mixer (pavucontrol) show and set the same value. See "The volume"
   below.
6. **The room's name:** gmrender gives `snapsrc` its friendly name (`-f`) and its
   UUID (`-u`). Snapweb shows the room by that name, and the room keeps its client
   id, name and volume from session to session.
7. **A room moved in Snapweb** to another session follows it. gmrender shows the
   new item's URL as its transport URI (the title comes from the stream's tags),
   and a Stop and Play rejoins the new session.

Without `--snapcast-sessions`, or without `snapsrc` installed, gmrender behaves
exactly like upstream.

## How gmrender plugs into gstreamer-snapcast-rs

**gmrender doesn't link any code of gstreamer-snapcast-rs.** It uses `snapsrc`
like any other GStreamer element: `playbin` loads it from the installed plugins. The
whole interface is GStreamer's own:

| What | Direction | Used for |
|---|---|---|
| The URI scheme `snapcast-tcp://` | gmrender → `playbin` | `playbin` picks `snapsrc`. At startup, gmrender checks the GStreamer registry for a source of that scheme, and asks media servers only for transports it can play |
| Properties `host-id`, `display-name`, `apply-volume` | set in `playbin`'s `source-setup` | the room's client id and name; `apply-volume=false` for one volume per room |
| Action signal `stream-control(command, params)` | gmrender → `snapsrc` | Play, Pause, Seek (`play`, `pause`, `setPosition` with `{"position": s}`) |
| Action signal `set-server-volume(percent, mute)` | gmrender → `snapsrc` | this room's volume on the Snapcast server |
| Properties `volume`, `mute` (notify) | `snapsrc` → gmrender | the room's volume set elsewhere (Snapweb) |
| Element message `snapcast-session` | `snapsrc` → gmrender (bus) | `playback-status`, `position`, `duration`, `stream`, `url`, … |
| Tags (title, artist, album) | `snapsrc` → gmrender | the track's metadata, as from any other source |

The fields are described in gstreamer-snapcast-rs, `README.md` (element properties)
and the module docs of `snapsrc` ("Sessions").

**What gmrender itself does,** and so what any GStreamer-based renderer has to do:

1. **Negotiate** before playing a URL (`src/snapcast_session.c`): `HEAD`, then
   `GET` with an `Accept` header that lists the transports some installed element
   can play. The protocol is in `docs/dlna-snapcast-protocol.md`, section 6.
2. **Play the session URI** with `playbin`, and set the room's properties on
   `snapsrc` (`source-setup`).
3. **Route its control actions to the session** while one plays: Pause, Seek,
   position, duration, the end of the track, the volume (`src/output_gstreamer.c`).
4. **Report changes that come from the session** to its control points: paused or
   resumed elsewhere, the volume, and another item after a move. That needed three
   small hooks from the output module to the UPnP services (`src/output.h`).

The Snapcast server and the sender are not gmrender's business: the media server
opens the session (with dms: the daemon `gst-snapcast-daemon` and its helper).

**What has to be done to run it:**

1. In gstreamer-snapcast-rs, run `make install`. It installs `snapsrc` for your user
   (`~/.local/share/gstreamer-1.0/plugins`). Check with `gst-inspect-1.0 snapsrc`.
2. Build this fork (below), and start it with `--snapcast-sessions`. Give every
   room on a machine its own `-f` name and `-u` UUID.
3. Use a media server that offers sessions (the dms fork). Everything else (the
   control point, other renderers) stays as it is.

## Building

In the root of gstreamer-snapcast-rs (this fork is its submodule
`dlna/gmrender-resurrect`), `make dlna-build` builds it out of tree and links
`target/dlna/gmediarender`. By hand, as upstream (`./autogen.sh && ./configure &&
make`). The fork needs GIO in addition (`gio-2.0`, part of GLib).

## Options

| Option | Meaning |
|---|---|
| `--snapcast-sessions` | Ask media servers for Snapcast sessions, and play them instead of the media. Off by default. At startup it logs `Asking servers for Snapcast sessions: Accept: audio/x-snapcast-tcp`, or a warning if no installed element plays a Snapcast transport (then it stays off) |
| `-f`, `-u` | Upstream's friendly name and UUID; in a session also the room's name and client id on the Snapcast server |
| `--gstout-audiopipe 'pulsesink …'` | Upstream's option. `pulsesink` is recommended (it shows the tags, and one volume per room works with it); `client-name="room 1"` names the room's stream in pavucontrol |
| `--gstout-pipewire-titles` | **Stopgap, off by default:** shows the title for a `pipewiresink`, which ignores tags (it goes through the NULL state at each track). Obsolete once a PipeWire release has the tags patch (PipeWire MR 3210, merged 2026-12-02) |

Example, as in gstreamer-snapcast-rs's standard test (`scripts/test-term2-room1-pa.sh`):

```sh
gmediarender -f "room 1" -u 6a1c4e2f-5b3d-4c7a-9e10-2f8b6d4a1c01 \
    --snapcast-sessions --logfile stdout \
    --gstout-audiopipe 'pulsesink client-name="room 1"'
```

## The volume

**One volume per room** (with a sink that has a stream volume, like `pulsesink`).
The room's volume lives in three places: the control point's UPnP volume, the
room's volume on the Snapcast server (Snapweb), and the sink's stream volume
(pavucontrol). gmrender keeps them equal:

- `snapsrc` runs with `apply-volume=false`; the sink's stream volume does the work.
- A change in one place goes to the other two. The UPnP side is evented
  (`LastChange`), so control points follow.
- At a session's start, the sink's saved volume wins (the room keeps its volume
  across tracks).
- The sink reports its own changes late. gmrender ignores them for 0.5 s after it
  set a value, so quick steps don't bounce.

Without a stream volume on the sink (e.g. `pipewiresink` before its volume patch),
`snapsrc` applies the server's volume itself, and the control point's volume goes
to the server.

## With the relay

The relay (`--relay`, branch `aanno/relay`, `README-relay.md`): one gmrender, the
master, passes what its control point sends on to the other renderers, so that rooms
play along. It is developed on its own branch, without Snapcast code; the test
branch `aanno/fixes-and-relay` has both (see "Branches" below). The two work
together:

- Each follower gets the master's item URL and asks the media server itself. With
  `--snapcast-sessions` on the follower, it gets the same session as the master, and
  both play in sync through Snapcast.
- While the master plays a session, Pause and Seek are commands to the session,
  which reach every room in it already. The output says so
  (`controls_are_shared()` in `output_gstreamer.c`, a hook of the relay's that
  this branch has too), and the relay then forwards
  neither Pause nor Seek, and sends a late joiner no Seek: a second one would be an
  audible jump. Play, Stop and the items are still forwarded.
- Without a session (the server offers none, or the master plays the file), the
  relay forwards everything, as on upstream's gmrender.
- **Limit:** `controls_are_shared()` speaks for the master only. A follower that
  plays the file instead (no `--snapcast-sessions`, or not a gmrender) gets neither
  Pause nor Seek while the master plays a session, and joins late at the start of
  the track. So run every room with `--snapcast-sessions`. A fix would ask each
  follower whether it plays the session too (not built).

Tested on the host with sessions: gstreamer-snapcast-rs host test 28 (2026-12-05,
passed).

**For relays outside gmrender** (gstreamer-snapcast-rs's `dlna-relay`, a control point
that follows any renderer): the same flag is shown over UPnP. While
`controls_are_shared()`, the AVTransport state variable `PlaybackStorageMedium` (in
`GetMediaInfo` as `PlayMedium`, and evented in `LastChange` with the transport state)
is the vendor-defined value `X-SNAPCAST-SESSION`, else `UNKNOWN` as before. The spec
allows vendor-defined values there; other control points show or ignore it. A relay
that sees it on the master and on a follower sends that follower neither Pause nor
Seek. (Before, `GetMediaInfo` answered `PlayMedium` with `PossibleRecordStorageMedia`,
an upstream bug, fixed on this branch.)

### Branches

- **`aanno/fixes`** (this one): Snapcast sessions. **`aanno/relay`**: the relay, on
  upstream's master, without Snapcast code (the upstream candidate). Fixes and
  features go to one of these two.
- **`aanno/fixes-and-relay`**: a test branch only. It is made again whenever one
  side changes, by a squash merge of `aanno/relay` into `aanno/fixes`; nothing is
  developed on it, and it is force-pushed.

  ```sh
  git switch -C aanno/fixes-and-relay aanno/fixes
  git merge --squash aanno/relay
  git commit -m "Test merge: the relay (aanno/relay, squashed) on the Snapcast PoC"
  ```

  The conflicts are additions side by side: in `src/Makefile.am`, `src/main.c` and
  `src/upnp_transport.c` keep both sides; in `src/output.h` and
  `src/output_module.h` take this branch's version (`git checkout --ours`), which
  has the relay's hook already.
- The integration lives on `aanno/fixes`: the hook `controls_are_shared()` (the same
  commit as on `aanno/relay`), its implementation in `output_gstreamer.c`, and this
  section.

## Code

| File | Lines added | What |
|---|---|---|
| `src/snapcast_session.c`, `.h` | about 300 | the negotiation (a small HTTP/1.0 client on GIO), the transports from the GStreamer registry, the room's name and UUID |
| `src/output_gstreamer.c` | about 820 | about 310 the session (state, commands, position, the end of the track, a moved room); about 310 one volume per room; about 150 the `pipewiresink` titles stopgap; the rest is glue |
| `src/output.c`, `output.h`, `output_module.h` | about 75 | the optional hooks from the output to the UPnP layer (volume, URI, paused or resumed, the controller's metadata) |
| `src/upnp_transport.c`, `upnp_control.c` | about 40 | showing those changes to control points |
| `src/main.c`, `configure.ac`, `src/Makefile.am` | about 15 | the option, GIO |

The changes are marked "PoC" in comments.

## Why there is more code here than in dms

The dms fork adds about 700 lines of Go (plus 220 lines of tests). This fork adds
about 1,240 lines of C, without tests. The reasons:

1. **The renderer is in the control path; dms is not.** dms answers one request
   and hands the session to the daemon. Pause, seek, position, the end of the track
   and the volume then go between the renderers, the Snapcast server and the
   helper. On the renderer's side, every UPnP action that `playbin` used to handle
   has to be turned into a session command, and every session change back into
   UPnP state. The sender's side of that (obeying commands, publishing position
   and state) is Rust in gstreamer-snapcast-rs (`gst-snapcast-session`, `snapsink`),
   not in dms.
2. **One volume per room is a three-way sync** (about 310 lines): the control
   point, Snapweb and the desktop's mixer, with echo suppression and a rule for
   who wins at a session's start. dms has no volume at all.
3. **A stopgap that isn't about Snapcast** (about 150 lines plus hooks):
   `--gstout-pipewire-titles`. It goes away with a PipeWire release that has the
   tags patch.
4. **C instead of Go:** an HTTP client by hand (GIO sockets; Go has `net/http`),
   manual memory, GLib main-loop callbacks across threads. And gmrender had no
   hooks from the output back to the UPnP layer; three were added.

Much of points 1 and 2 could move into `snapsrc` (see the next section), so that
any GStreamer player gets it.

## Before a pull request upstream

Not ready for upstream as it is. The goal: small PRs, each useful on its own, with
Snapcast as one extension behind a clear interface. What has to be done:

1. **Ask the maintainers first** (an issue: the idea, the protocol, what it costs).
   Contacted by 2026-12-02, no answer yet.
2. **An extension interface for other transports.** Today the Snapcast code is
   called from fixed places in `output_gstreamer.c` (`if (playing_session())`).
   Instead, a table of function pointers, like the existing `struct
   output_module`:

   ```c
   struct transport_extension {
       const char *name;                            // "snapcast"
       const char *(*accept)(void);                 // MIME types to ask for, or NULL
       char *(*resolve)(const char *content_type,   // the server's answer → a URI
                        const char *body);          //   to play, or NULL
       int (*owns)(const char *uri);                // this URI is ours
       void (*source_setup)(GstElement *source);
       int (*play)(void), (*pause)(void), (*seek)(gint64 nanos);
       int (*get_position)(gint64 *duration, gint64 *position);
       int (*set_volume)(float), (*set_mute)(int);
       void (*on_element_message)(const GstStructure *);
   };
   ```

   gmrender's core does the negotiation (`Accept` from all extensions) and
   dispatches to the extension that owns the current URI. Snapcast becomes one
   extension in its own files (e.g. `src/snapcast_session.c` and
   `src/output_snapcast.c`), built only with `./configure --enable-snapcast`. A
   second extension (e.g. another multiroom protocol) then needs no change in the
   core.
3. **Move logic into `snapsrc`** (gstreamer-snapcast-rs), so the extension gets
   small. Candidates, not decided:
   - `snapsrc` answers position and duration queries from the session, so
     gmrender's position code goes;
   - one volume per room inside `snapsrc` (it syncs the server's volume with the
     downstream sink's stream volume), so gmrender only sets its UPnP volume;
   - a seek event or a pause on `snapsrc` as session commands. This needs care:
     pausing one room's pipeline is not pausing the session.
4. **Split into PRs,** rebased on upstream's current master:
   1. the output → UPnP hooks (paused or resumed elsewhere, the volume, the URI).
      Useful without Snapcast: any output whose state changes from outside;
   2. the extension interface with the negotiation (off by default, no Snapcast
      words in the core);
   3. the Snapcast extension, only if upstream wants it. Otherwise it stays here;
   4. separately: the relay (`--relay`, branch `aanno/relay`, `README-relay.md`),
      the first PR candidate because it is useful for classic DLNA too. Its hook
      `controls_are_shared()` is the only part the Snapcast extension implements.
5. **Drop the PoC-only parts:** `--gstout-pipewire-titles` and its metadata hooks
   (`set_uri_meta`), once PipeWire's tags patch is in a release.
6. **Where users get `snapsrc`:** upstream will ask. Today only `make install` or
   the tarball (`make dist`) of gstreamer-snapcast-rs; distribution packages would
   help.
7. **Tests:** gmrender has no test framework. A written manual test (SOAP requests
   with `curl`, a fake media server that answers the negotiation, `snapsrc`
   against `make dlna-session`), as in gstreamer-snapcast-rs's `docs/dlna-tests.md`.
8. **Upstream's style** (tabs, `Log_*` categories, GPL-2.0-or-later headers in new
   files), and a section in upstream's `README.md` instead of this file.
9. **The protocol as a stable contract:** `docs/dlna-snapcast-protocol.md` with a
   version, and the MIME type `audio/x-snapcast-tcp` named as a convention (it is
   not registered).

## Logs

With `--logfile stdout`, the Snapcast lines have the category `snapcast`:

- `Asking servers for Snapcast sessions: Accept: audio/x-snapcast-tcp`: at startup;
- `HEAD host:port: <error>`, `HEAD request: <error>`: the negotiation failed (the
  room plays the media);
- `Session snapcast-tcp://… for http://…`: the server offered a session;
- `Session command pause` (`play`, `setPosition {…}`): an action sent to the session;
- `Session playing -> paused` (and so on), `Session ended`: the session's state;
- `Session volume: one per room, on pulsesink0's stream volume` (or `applied by
  snapsrc`): the volume mode chosen at the session's start;
- `Room volume 40 %: the stream's, to the session` (and the other directions);
- `The room moved to stream dms-… (http://…)`: a controller moved the room.

## Troubleshooting

| Symptom | Cause | Fix |
|---|---|---|
| `Warning: --snapcast-sessions is on, but no GStreamer source handles a Snapcast URI scheme` at startup | `snapsrc` isn't installed, or GStreamer doesn't find it | `make install` in gstreamer-snapcast-rs; `gst-inspect-1.0 snapsrc` |
| No `Session snapcast-tcp://…` line; the room plays the file | The media server offers no session (not the dms fork, or dms without `-snapcastStream`), or it took longer than 15 s | dms's log (`snapcast session …`) |
| Both rooms show the same name in Snapweb | Both run with the same `-u`, or with upstream's default UUID | give each room its own `-u` |
| `This snapsrc has no display-name` / `no apply-volume` | An old `snapsrc` | `make install` in gstreamer-snapcast-rs |
| The volume jumps back at the next track | A sink without a stream volume (`pipewiresink`) | `pulsesink` (`--gstout-audiopipe`) |
| Each room should play on its own output, but they share one | WirePlumber restores saved targets | gstreamer-snapcast-rs `docs/testing-host.md`, the standard DLNA test (`node.stream.restore-target`) |

## Status

Proof of concept, on the branch `aanno/fixes`; with the relay on the test branch
`aanno/fixes-and-relay` ("Branches" above). Tested on a Fedora host with
BubbleUPnP and two rooms (gstreamer-snapcast-rs: DLNA tests 10–13, host tests
15–23; 24 and 25 are open).
