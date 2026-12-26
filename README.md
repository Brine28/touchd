# touchd

`touchd` is a small C userspace gesture daemon for Linux multitouch touchpads.
A physical three-click sequence toggles a mode in which one-finger vertical
motion generates high-resolution wheel events.

## What's new in 0.3.0

- Generic device discovery: no fixed vendor/product ID and no fixed
  `/dev/input/eventN` number.
- Scans `/dev/input/event*` and identifies compatible touchpads from their
  evdev capabilities and input properties.
- `--list-devices` shows every compatible device and which one auto-discovery
  would select.
- Explicit `--device /dev/input/eventN` paths are also checked by capabilities,
  not by a particular vendor/product ID.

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
lowest numeric event-node index wins. The number itself is discovered at
runtime and is not stored in the configuration. The daemon's own virtual
`touchd virtual touchpad` device is excluded from discovery.

This is deliberately a capability-based detector, not a universal detector
for every pointing device. A device must expose the Type-B slot protocol and a
physical `BTN_LEFT` click because touchd uses those events for gesture tracking
and the three-click toggle. Touchscreens and ordinary mouse interfaces are
rejected.

## Current behavior (0.3.0)

- Finds the best compatible multitouch touchpad under `/dev/input`, or accepts
  an explicit compatible event-node path.
- Creates a virtual copy of the physical touchpad using `/dev/uinput`.
- Grabs the physical event node with `EVIOCGRAB` and relays the original event
  frames to the virtual touchpad in normal mode.
- Three short physical left-button clicks toggle single-finger scroll mode.
- In scroll mode, touch/motion events are withheld from the virtual touchpad;
  one active finger's vertical motion generates `REL_WHEEL_HI_RES` events,
  plus legacy `REL_WHEEL` compatibility events at detent boundaries, on a
  separate virtual wheel device. Physical pointer-button events continue to
  work.
- Stopping the daemon destroys the virtual devices and releases the physical
  device grab.

In scroll mode the pad is intentionally an exclusive scrolling surface:
normal pointer movement and multi-finger gestures are suspended until the mode
is toggled off. The three physical clicks are still forwarded to the desktop;
they may therefore also be interpreted as a triple-click by the focused app.
This avoids adding hundreds of milliseconds of latency to every ordinary
physical click. A future version can offer optional click buffering/consumption.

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

Replace `eventN` with a path shown by `--list-devices`. Press the physical
touchpad button three times to toggle the mode. Press `Ctrl-C` to stop. The
daemon releases its grab and removes both virtual devices.

Scroll tuning:

```sh
sudo ./touchd --scroll-scale 2.0
sudo ./touchd --scroll-scale 4.0 --natural-scroll
```

`--scroll-scale` accepts values from 0.05 to 50.0. Lower values produce slower
scrolling. Conventional direction is the default; `--natural-scroll` reverses
it.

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

- This is an experimental first daemon, not a polished replacement for
  libinput. Test it from a terminal and keep an external mouse or keyboard
  available.
- Auto-discovery runs at process startup; it does not dynamically switch
  devices while running. If the selected device disappears, touchd exits and
  systemd's `Restart=on-failure` can start it again and repeat discovery.
- If the program exits unexpectedly, the kernel releases `EVIOCGRAB` when the
  file descriptor closes. The virtual devices are destroyed during normal
  shutdown; after a forced kill, the kernel also destroys them when their
  uinput file descriptors close.
- Devices without Type-B multitouch slots or a physical `BTN_LEFT` event are
  not currently supported by the gesture detector.
- Multi-finger gestures are not passed through while single-finger scroll mode
  is on. Toggle back to normal mode with another three-click sequence.

## License

MIT. See `LICENSE`.
