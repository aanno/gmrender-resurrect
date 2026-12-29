# systemd service and wrapper

This directory contains a systemd service file and a supplementary wrapper,
and a user service for Snapcast sessions (gmediarender-snapcast.service).

The wrapper's job is to be able to configure the daemon at runtime, like the
init.d script does: It calculates the UUID based on the MAC of the first network
device and make a default user-friendly name for the renderer based on the hostname.

The systemd service uses basic hardening provided by DynamicUser=yes

## gmediarender.service

This files should be copied to /etc/systemd/system/.

## gmediarender-wrapper

This file should be copied to /usr/libexec/gmediarender/

It reads the configuration and will start gmediarender

## gmediarender.conf

This file should be copied to /etc/gmediarender/ and
hosts the configuration of the renderer. 

## gmediarender-snapcast.service

A systemd **user** service that plays Snapcast sessions (`--snapcast-sessions`):
rooms that play the same item from a media server with Snapcast sessions (the dms
fork) play it in sync (`README-snapcast.md` in the top directory). It needs the `snapsrc` GStreamer plugin of
[gstreamer-snapcast-rs](https://github.com/aanno/gstreamer-snapcast-rs), installed
for the same user (`make install` there, or its release tarball's `install.sh`). As a
user service it finds that plugin and the user's sound server, which the
`DynamicUser=yes` of gmediarender.service doesn't.

This file should be copied to ~/.config/systemd/user/. Set the name, the UUID and
the audio sink in its `Environment=` lines, or override them with
`systemctl --user edit gmediarender-snapcast`. Then:

    systemctl --user daemon-reload
    systemctl --user enable --now gmediarender-snapcast
    journalctl --user -u gmediarender-snapcast -f

`gst-inspect-1.0 snapsrc` as that user shows whether the plugin is found. Without
it, gmediarender logs an error at startup and exits with status 78 (`EX_CONFIG`),
which the unit doesn't restart (`RestartPreventExitStatus=78`); `systemctl --user
status gmediarender-snapcast` then shows the service as failed. To keep
the renderer running while nobody is logged in: `loginctl enable-linger`.
