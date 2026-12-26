# wl-input-anti-idle
Copyright 2026 Nicholas J. Kain.
See LICENSE for licensing information.

## Introduction

Does it bother you that Wayland compositors ignore controller input
when determining whether to activate a screensaver or put an output to
sleep?  wl-input-anti-idle exists to solve that issue.  It will
auto-detect gamepad / joystick input devices and will monitor them for
inputs.  It is intelligent enough to detect and filter out jitter
inputs from analog sticks, and it also only periodically samples
inputs once it has detected that a device is in use in order to
minimize context switches -- so it burns minimal CPU time.

Note that reliably suppressing screensaver/idle activation on Wayland
varies by compositor -- there is no reliable standard protocol to use.
In practice, the wlr-layer-shell-unstable-v1 protocol that
wl-input-anti-idle uses should work on all major compositors except
for GNOME's mutter.  I use it on a wlroots-based compositor (sway),
but I also occasionally test on KDE plasma.

## Requirements

- Linux kernel
- GCC or Clang
- wayland-protocol for building
- A Wayland compositor that supports wlr-layer-shell-unstable-v1 (sway or wlroots compositors, KDE plasma, hyprland)

## Standard Usage

Compile and install wl-input-anti-idle.
* `make generate`
* `make release`
* Install the wl-input-anti-idle executable
  `./b/release/wl-input-anti-idle` in a normal place.  I suggest
  `~/bin` or `/usr/local/bin`.

Run it as your user within a Wayland session: `wl-input-anti-idle -v`

Make sure that it detects your controller devices.  It will tell you
if it is inhibiting idle because of recent input activity on those
devices, too.  Once you are satisfied that it is working, then you may
remove the `-v` flag so that it does not print unnecessary output.

Note that wl-input-anti-idle assumes that your screensaver takes at
least 90 seconds before it activates by default.  If this is not true,
then use the `-t SECONDS` flag to adjust the timeout downwards.  I
suggest that it should be less than or equal to 1/3 of your
screensaver activation time.  Unnecessarily low values will cause
wl-input-anti-idle to burn more idle CPU than is necessary but will
have no other ill effects.

If it works well for you and you are using sway, then I suggest adding
`exec wl-input-anti-idle` to your `~/.config/sway/config` so that it
is run as a subprocess of sway on startup.

## Device Compatibility

Pure dpad controllers and arcade sticks should just work.  Controllers
that assign analog axes similarly to the DS4 should also just work.
All of my controllers I have tested to just work, so the
out-of-the-box compatability should be decent.

Some of the details may vary depending on what actual controller
devices you are using.  Not all devices map to the `EV_ABS` axes that I
have chosen -- but they are correct for the controllers that I use.
If things don't work properly for you, the place to check first in the
source code are the `filter_()` and `accept_event()` functions,
particularly the parts that handle particular `ABS_` axes.

`filter_()` have the responsbility of making the kernel filter
out events before they reach userspace.  `accept_event()` is
where the userspace notification events are processed and
deadzone ranges are applied.

I am open to making the details here configurable at either
compile or run-time, but would require that no allocation be
performed after initialization for any changes that would
possibly be merged.

I guess the ideal would be to detect the proper settings per
device-id, but I am not motivated enough to do that -- what I
have works for me!

## Credits

I originally tried to use David Rosca's wljoywake, but I found that
the xdg-toplevel surfaces it used for idle-inhibit meant that it could
not reliably suppress idle events with fullscreen programs.  That is
not a fault of the program -- it is just a limitation of the Wayland
protocols themselves.

I also found that with multiple controller devices attached, I was
getting significant CPU consumption when the program should have been
idle.  Not an issue for anyone that only connects controllers as
needed, but I tend to leave mine attached.

Fixing these issues (and handling dynamic output destruction and
creation) required a rewrite, but I am still very grateful for
wljoywake giving me an idea of the Wayland interfaces that could be
used to solve this issue.

## Downloads

* [GitHub](https://github.com/niklata/wl-input-anti-idle)
* [Codeberg](https://codeberg.org/niklata/wl-input-anti-idle)
* [GitLab](https://gitlab.com/niklata/wl-input-anti-idle)
* [BitBucket](https://bitbucket.com/niklata/wl-input-anti-idle)

## Portability

Quite a lot of Linux APIs are used such as timerfd, memfd, evdev, and
netlink/udev.  But this is rather typical for any program that
supports Wayland.