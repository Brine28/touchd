# touchd

`touchd` is a small C userspace gesture daemon for Linux multitouch touchpads.
It preserves normal pointer and multitouch behavior while adding a precise
single-finger scroll strip along the left and right edges of the touchpad.

## What's new in 0.4.0

- Replaces the three-click mode toggle with automatic left and right edge gesture
  detection.
- A one-finger gesture that starts inside the edge strips generates
  high-resolution scroll events.
- A one-finger gesture that starts outside the strip remains normal pointer
  movement.
- Two or more fingers are passed through to the virtual touchpad, including
  pinch/zoom and the desktop's normal multitouch gesture handling.
- If a second finger lands during edge scrolling, touchd hands the complete
  active-contact snapshot to the virtual touchpad and keeps passthrough active
  until all fingers have been lifted.
- A physical pointer-button press in the edge strip hands the contact back to
  normal pointer handling, so clicking/dragging takes precedence over scroll.
- Adds `--edge-width-mm` to tune the edge strips.

## Device detection

Auto-discovery looks for a device with all of the following:

- Type-B multitouch protocol: `ABS_MT_SLOT`, `ABS_MT_TRACKING_ID`,
  `ABS_MT_POSITION_X`, and `ABS_MT_POSITION_Y`.
- Physical touch and click events: `BTN_TOUCH` and `BTN_LEFT`.
- It must not advertise `INPUT_PROP_DIRECT` (touchscreen) or
  `INPUT_PROP_POINTING_STICK`.
- It must advertise a pointer/buttonpad/semi-MT property, or have a name that
  identifies it as a touchpad, trackpad, or clickpad.

Candidates with an explicit touchpad/trackpad/clickpad name and buttonpad
properties receive a higher score. If two candidates have the same score, the
lowest numeric event-node index wins. The event number is discovered at runtime
and is not stored in the configuration. The daemon's own virtual touchpad is
excluded from discovery.

This is a capability-based detector, not a universal detector for every
pointing device. Devices without Type-B multitouch slots or a physical
`BTN_LEFT` event are not currently supported. Touchscreens and ordinary mouse
interfaces are rejected.

## Gesture behavior

The gesture is classified when the first finger touches the pad and remains
locked until all fingers are lifted:

| Gesture | Behavior |
| --- | --- |
| One finger starts outside the edge strips | Normal pointer movement |
| One finger starts inside the edge strips | Vertical high-resolution scrolling |
| A second finger lands during edge scrolling | Hand off all active contacts; normal multitouch passthrough |
| Two or more fingers | Normal multitouch passthrough, including pinch/zoom |
| Physical pointer-button press during edge scrolling | Hand off to normal pointer/click handling |

Each edge strip is 12 mm wide by default. If the device reports an X-axis
resolution, touchd converts millimeters to axis units using that resolution. If
resolution is unavailable, it estimates the strip as the same fraction of the
axis range, assuming a 120 mm-wide pad. The strip is clamped to at most a quarter of the
reported X-axis range.

The gesture type is not changed merely because a finger later crosses the
edge boundary. This prevents pointer motion from suddenly turning into scroll.
A gesture that begins in the center remains a pointer gesture; a gesture that
begins at either side edge remains an edge-scroll gesture unless another finger
or a physical button causes a handoff.

## Architecture

- The physical event node is opened and grabbed with `EVIOCGRAB`.
- A virtual copy of the touchpad is created through `/dev/uinput`.
- Normal pointer and multitouch frames are relayed to the virtual touchpad.
- Edge-scroll frames are withheld from the virtual touchpad and converted to
  `REL_WHEEL_HI_RES` events on a separate virtual wheel device. Legacy
  `REL_WHEEL` detents are also emitted for older consumers.
- The physical event node is released and both virtual devices are destroyed
  when touchd exits.

## Build

No external library is required; this version uses the Linux evdev and uinput
UAPIs directly.

```sh
make
make check
```

Requirements:

- Linux kernel with `uinput` enabled (`CONFIG_INPUT_UINPUT`)
- Linux UAPI headers (`linux/input.h`, `linux/uinput.h`)
- C17 compiler (GCC or Clang)
- Access to the physical `/dev/input/event*` node and `/dev/uinput` (normally run
  as root for the first prototype)

## Inspect and run

List the devices that match touchd's capability checks:

```sh
sudo ./touchd --list-devices
```

Start with automatic discovery:

```sh
sudo modprobe uinput
sudo ./touchd --device auto --debug
```

The daemon scans the current `/dev/input/event*` nodes at startup. The selected
event number can change after reboot or device enumeration changes; touchd does
not depend on a saved event number. To select a specific compatible device:

```sh
sudo ./touchd --device /dev/input/eventN --debug
```

Replace `eventN` with a path shown by `--list-devices`. Press `Ctrl-C` to stop.
The daemon releases its grab and removes both virtual devices.

Scroll tuning:

```sh
sudo ./touchd --scroll-scale 2.0
sudo ./touchd --scroll-scale 4.0 --natural-scroll
sudo ./touchd --edge-width-mm 10
```

`--scroll-scale` accepts values from 0.05 to 50.0. Lower values produce slower
scrolling. `--edge-width-mm` accepts 2 through 30 mm and defaults to 12 mm.
Conventional direction is the default; `--natural-scroll` reverses it.

## Install systemd unit

```sh
sudo modprobe uinput
sudo make install
sudo systemctl daemon-reload
sudo systemctl enable --now touchd.service
```

Inspect logs and stop it with:

```sh
journalctl -u touchd.service -f
sudo systemctl stop touchd.service
```

The supplied systemd service uses `--device auto`, so each service start repeats
the capability scan. Do not run the manual process and systemd service at the
same time. Only one process can hold the `EVIOCGRAB` on the physical touchpad.

## Safety notes

- This is an experimental daemon, not a replacement for libinput. Test it from
  a terminal and keep an external mouse or keyboard available.
- Auto-discovery runs at process startup; it does not dynamically switch
  devices while running. If the selected device disappears, touchd exits and
  systemd's `Restart=on-failure` can start it again and repeat discovery.
- If the program exits unexpectedly, the kernel releases `EVIOCGRAB` when the
  file descriptor closes. The virtual devices are destroyed during normal
  shutdown; after a forced kill, the kernel also destroys them when their
  uinput file descriptors close.
- The first-contact edge classification intentionally stays fixed until all
  contacts end. This avoids sudden changes between pointer and scrolling.
- Keep an external pointing device available while testing a new version.

## License

MIT. See `LICENSE`.
