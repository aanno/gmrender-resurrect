# Snapcast sessions in gmrender-resurrect (proof of concept)

This fork of gmrender-resurrect can play **synchronized multiroom sessions**: when
the media server offers an item as a [Snapcast](https://github.com/badaix/snapcast)
session, gmrender plays the session instead of the file. Every room that plays the
same item joins the same session and plays in sync. Pause, Seek and the end of the
track act on every room in the session.

It is a proof of concept of
[gstreamer-snapcast-rs](https://github.com/aanno/gstreamer-snapcast-rs), which also
has the design (`docs/dlna/dlna-design.md`), the protocol
(`docs/dlna/dlna-snapcast-protocol.md`), the GStreamer conventions for multiroom
sources (`docs/snapsrc-session-control.md`) and the tests (`docs/dlna/dlna-tests.md`,
`docs/testing-host.md`). The matching media server is the
[dms fork](https://github.com/aanno/dms) (`README-snapcast.md` there). Control
points (e.g. BubbleUPnP) need no changes.

This file describes the branch `aanno/snapcast-on-representation`. The earlier
proof of concept, `aanno/fixes`, had about 870 lines of Snapcast code in the
GStreamer output; it is frozen (2026-12-14).

## How it works

**gmrender has no Snapcast code.** It has two general mechanisms, and `snapsrc`
(gstreamer-snapcast-rs's GStreamer source) does the Snapcast part:

1. **Representations** (`--representation`, upstream draft PR
   [#303](https://github.com/hzeller/gmrender-resurrect/pull/303)): before it plays
   an item's `http://` URL, gmrender asks the media server for another form of it.
   It sends `HEAD` with `Accept: audio/x-snapcast-tcp`; if the answer has that type,
   a `GET` returns the session's URI, e.g.
   `snapcast-tcp://192.168.1.2:1704/dms-2b5de2b3edd9?control=1705`. Any other
   answer, or a URI no installed GStreamer source plays, and gmrender plays the URL
   as before. `--snapcast-sessions` is short for
   `--representation audio/x-snapcast-tcp`. Details: `INSTALL.md`,
   `src/representation.h`.
2. **GStreamer's conventions for multiroom sources**
   (`docs/snapsrc-session-control.md` in gstreamer-snapcast-rs): `playbin` picks
   `snapsrc` by the URI scheme, and `snapsrc` acts for the whole group through
   ordinary GStreamer means. gmrender follows them as it would for any source:

| # | Convention | What `snapsrc` does | What gmrender does |
|---|---|---|---|
| 1, 2 | State changes and seeks act on the group | the room's Pause and Play pause and resume the session; a seek event seeks it | nothing new: it sets playbin's state and seeks, as always |
| 3 | Position and duration | answers the queries from the session | nothing new |
| 4 | Paused or resumed elsewhere | posts `request-state` (PAUSED, PLAYING) | follows it and shows `PAUSED_PLAYBACK` or `PLAYING` (`bff3766`) |
| 5 | Shared controls | posts the element message `transport-controls` (`shared`, `playback-medium`) | reports `PlaybackStorageMedium` `X-SNAPCAST-SESSION` while shared, else `UNKNOWN` (`d862662`) |
| 6 | The room's identity | asks for the `renderer-identity` context | answers with its friendly name (`-f`) and UUID (`-u`) (`5f02cf9`); Snapweb shows the room by that name, and the room keeps its client id and volume from session to session |
| 7 | Tags | posts the item's title, artist and album | shows them, as upstream does |
| 8 | A room moved in Snapweb | posts `GST_MESSAGE_REDIRECT` with the new item's URL | follows it like a new item from the control point (`075d670`) |
| 9 | One volume per room | keeps the server's volume and the sink's stream volume in step | shows playbin's own volume and mute changes in `RenderingControl` (`3e24c85`) |
| 10 | The end of the track | EOS after the group's track has played | nothing new: the next URI, or STOPPED |

Each gmrender change is useful without Snapcast: any element may ask for a state,
post a redirect, or change playbin's volume (a desktop mixer does).

Two more changes on the branch: a seek that comes before the stream has started is
kept and tried again for up to 3 s (`a0d4bd6`; BubbleUPnP seeks 75 ms after Play,
before a live source is linked), and `--gstout-pipewire-titles`, a stopgap (below).

Without `--snapcast-sessions`, gmrender behaves like upstream. With it but without
`snapsrc`, it exits at startup (see "Troubleshooting").

## What has to be done to run it

1. In gstreamer-snapcast-rs, run `make install`. It installs `snapsrc` for your user
   (`~/.local/share/gstreamer-1.0/plugins`). Check with `gst-inspect-1.0 snapsrc`.
2. Build this fork (below), and start it with `--snapcast-sessions`. Give every
   room its own `-f` name and `-u` UUID; upstream's default UUID is the same on
   every machine.
3. Use a media server that offers sessions (the dms fork with `-snapcastStream`).
   Everything else (the control point, other renderers) stays as it is.

As a systemd user service: `scripts/systemd/gmediarender-snapcast.service`, with
`scripts/systemd/README.md`. A user service, because the system service
`gmediarender.service` (`DynamicUser=yes`) finds neither the user's `snapsrc` nor
the user's sound server.

## Building

In the root of gstreamer-snapcast-rs (this fork is its submodule
`dlna/gmrender-resurrect`), `make dlna-build` builds it out of tree and links
`target/dlna/gmediarender`. By hand, as upstream (`./autogen.sh && ./configure &&
make && make check`). The fork needs GIO in addition (`gio-2.0` from GLib 2.66,
for the representation's HTTP requests).

## Options

| Option | Meaning |
|---|---|
| `--snapcast-sessions` | Ask media servers for Snapcast sessions, and play them instead of the media. Off by default. Short for `--representation audio/x-snapcast-tcp`. At startup it logs `Asking media servers for representations: Accept: audio/x-snapcast-tcp`; without `snapsrc` it logs an error and exits with status 78 (`EX_CONFIG`) |
| `--representation MIME-TYPE` | The general form (PR #303): ask for this representation; repeatable, with `;q=` |
| `-f`, `-u` | Upstream's friendly name and UUID; in a session also the room's name and client id on the Snapcast server |
| `--gstout-audiopipe 'pulsesink …'` | Upstream's option. `pulsesink` is recommended (it shows the tags, and its stream volume is the room's volume); `client-name="room 1"` names the room's stream in pavucontrol |
| `--gstout-pipewire-titles` | **Stopgap, fork only, off by default:** shows the title for a `pipewiresink`, which ignores tags. The pipeline goes through NULL at each track. Obsolete once a PipeWire release has the tags patch (PipeWire MR 3210, merged 2026-12-02) |

Example, as in gstreamer-snapcast-rs's standard test (`scripts/test-term2-room1-pa.sh`):

```sh
gmediarender -f "room 1" -u 6a1c4e2f-5b3d-4c7a-9e10-2f8b6d4a1c01 \
    --snapcast-sessions --logfile stdout \
    --gstout-audiopipe 'pulsesink client-name="room 1"'
```

## The volume

**One volume per room,** done by `snapsrc` (convention 9): the control point's UPnP
volume, the room's volume on the Snapcast server (Snapweb) and the sink's stream
volume (pavucontrol) show the same value.

- `snapsrc` keeps the server's volume and the first element downstream with a
  stream volume in step: `pulsesink`'s, or the `volume` element `playbin` inserts
  for other sinks. At a session's start the element's volume wins, so the room
  keeps its volume across tracks.
- gmrender shows playbin's volume changes to its control points (`LastChange`).
  Its UPnP level is on a dB scale, so the numbers differ from Snapweb's: level 50 is
  −20 dB, 46 % in Snapweb.

## With a relay

`dlna-relay` (gstreamer-snapcast-rs, `crates/dlna-relay`) is a control point that
makes other renderers play what one master renderer plays. With sessions, every room
plays in sync through Snapcast. It reads the master's and each follower's
`PlaybackStorageMedium` (in `GetMediaInfo` as `PlayMedium`, and evented in
`LastChange`): while both report `X-SNAPCAST-SESSION`, Pause and Seek already reach
the follower through the session, and the relay doesn't forward them (a second Seek
would move the group again). The AVTransport spec allows vendor-defined values
there; other control points show or ignore it.

gmrender's own relay (`--relay`, branch `aanno/relay`) is frozen; `dlna-relay`
replaced it.

## Branches

- **`aanno/representation`:** the representations alone, upstream draft PR #303.
- **`aanno/snapcast-on-representation`** (this one): on top of it, the general
  changes for multiroom sources, `--snapcast-sessions`, the stopgap, and this file.
  Rebased whenever `aanno/representation` changes.
- **`aanno/fixes`**, **`aanno/fixes-and-relay`**, **`aanno/relay`:** the earlier
  proof of concept and the relay, frozen.

## Code

Compared with upstream's master, without tests:

| Commit | Lines added | What | For upstream |
|---|---|---|---|
| `cdbe3c3`, `ab73a07` | about 450 | the representations (`src/representation.c`, `.h`, `INSTALL.md`, the man page) | PR #303 |
| `5f02cf9` | about 45 | the renderer's identity as a GstContext | yes |
| `bff3766` | about 35 | `request-state` | yes |
| `d862662` | about 95 | shared controls as `PlaybackStorageMedium` | yes |
| `075d670` | about 60 | redirects | yes |
| `3e24c85` | about 65 | the output's own volume changes; levels rounded (also PR #304) | yes |
| `a0d4bd6` | about 65 | a seek before the stream has started | yes |
| `14488fb`, `3ec5749` | about 55 | `--snapcast-sessions` and its startup check | fork only |
| `7d4af47` | about 210 | `--gstout-pipewire-titles` | fork only, a stopgap |
| `cb3e043` | about 55 | the systemd user service | maybe |

## Before pull requests upstream

1. **PR #303 first.** If the maintainer changes the representations, this branch
   is rebased onto it.
2. **Then one PR per general change** (the table's "yes" rows), each with a test
   where gmrender's test framework allows it. Each is explained without Snapcast:
   any source may ask for a state, post a redirect, or share its controls.
3. **Stays in the fork:** `--snapcast-sessions` (upstream has
   `--representation`), the startup check, and the pipewire titles stopgap. The
   check could become general: for each `--representation`, whether the output plays
   the scheme the media type implies; but a media type doesn't name a scheme.
4. **Where users get `snapsrc`:** upstream will ask. Today only `make install` or
   the tarball (`make dist`) of gstreamer-snapcast-rs; distribution packages would
   help.
5. **The conventions as a stable contract:** sections 1–3 of
   `docs/snapsrc-session-control.md` become a versioned document of their own, for
   authors of other sources and players.

## Logs

With `--logfile stdout`:

- `representation`: `Asking media servers for representations: Accept: …` at
  startup; `Playing snapcast-tcp://… for http://…` when the server offered a session;
  `HEAD host:port: <error>` and `… playing the media` when the negotiation failed or
  the output can't play the URI (the room plays the file);
- `gstreamer`: `Renderer identity for sources: '<name>', <uuid>`;
  `snapsrc0: transport controls shared, …` (or `not shared`); `snapsrc0 requests
  state PAUSED` (a pause elsewhere); `snapsrc0 redirects to http://…` (a moved room);
  `The kept seek to …` (a seek before the stream started);
- `main`: `Snapcast sessions are on, but the output can't play snapcast-tcp://
  URIs …`, then the exit.

`snapsrc`'s own log is GStreamer's: `GST_DEBUG=snapsrc:4` (session state, commands,
the volume).

## Troubleshooting

| Symptom | Cause | Fix |
|---|---|---|
| gmrender exits at startup with `Snapcast sessions are on, but the output can't play snapcast-tcp:// URIs` (status 78) | `snapsrc` isn't installed, or this user's GStreamer doesn't find it | `make install` in gstreamer-snapcast-rs; `gst-inspect-1.0 snapsrc` as the same user |
| No `Playing snapcast-tcp://…` line; the room plays the file | The media server offers no session (not the dms fork, dms without `-snapcastStream`, or its key misspelled in dms's config file), or it took longer than 15 s | dms's log (`snapcast session …`) |
| Both rooms show the same name in Snapweb, and share a volume | Both run with the same `-u`, or with upstream's default UUID | give each room its own `-u` |
| The control point shows Paused at the end of each track | An old `snapsrc` (before convention 10) | `make install` in gstreamer-snapcast-rs |
| Each room should play on its own output, but they share one | WirePlumber restores saved targets | gstreamer-snapcast-rs `docs/testing-host.md`, the standard DLNA test (`node.stream.restore-target`) |

## Status

Proof of concept, on the branch `aanno/snapcast-on-representation`. Tested on a
Fedora host with BubbleUPnP, two rooms and dms's sessions: gstreamer-snapcast-rs host
test 31 (run 5 passed, 2026-12-14).
