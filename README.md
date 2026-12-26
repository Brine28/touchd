# touchd

`touchd` is a small C userspace daemon for the Synaptics `06cb:ce7d` touchpad
seen on the target laptop. A physical three-click sequence toggles a mode in
which one-finger vertical motion generates high-resolution wheel events.

## Current behavior (0.2.0)

- Finds the `06cb:ce7d` device whose name contains `Touchpad`, or accepts an
  explicit event-node path.
- Creates a virtual copy of the physical touchpad using `/dev/uinput`.
- Grabs the physical event node with `EVIOCGRAB` and relays the original event
  frames to the virtual touchpad in normal mode.
- Three short physical left-button clicks toggle single-finger scroll mode.
- In scroll mode, touch/motion events are withheld from the virtual touchpad;
  one active finger's vertical motion generates `REL_WHEEL_HI_RES` events,
  plus legacy `REL_WHEEL` compatibility events at detent boundaries, on a
  separate virtual wheel device. Physical
  pointer-button events continue to work.
- Stopping the daemon destroys the virtual devices and releases the physical
  device grab.

In scroll mode the touchpad is intentionally an exclusive scrolling surface:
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
```

Requirements:

- Linux kernel with `uinput` enabled (`CONFIG_INPUT_UINPUT`)
- Linux UAPI headers (`linux/input.h`, `linux/uinput.h`)
- C17 compiler (GCC or Clang)
- Access to the physical `/dev/input/event*` node and `/dev/uinput` (normally run
  as root for the first prototype)

## Run manually

First stop any previous touchd instance. Then:

```sh
sudo modprobe uinput
sudo ./touchd --device auto --debug
```

The program auto-detects the Synaptics `06cb:ce7d` Touchpad interface. To use a
specific node:

```sh
sudo ./touchd --device /dev/input/event15 --debug
```

Press the physical touchpad button three times to toggle the mode. Press
`Ctrl-C` to stop. The daemon releases its grab and removes both virtual devices.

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

Do not run the manual process and systemd service at the same time. Only one
process can hold the `EVIOCGRAB` on the physical touchpad.

## Safety notes

- This is an experimental first daemon, not a polished replacement for
  libinput. Test it from a terminal and keep a keyboard or external mouse
  available.
- If the program exits unexpectedly, the kernel releases `EVIOCGRAB` when the
  file descriptor closes. The virtual devices are destroyed during normal
  shutdown; after a forced kill, the kernel also destroys them when their
  uinput file descriptors close.
- On this target device, `/dev/input/event15` was the Touchpad interface and
  `/dev/input/event14` was the companion Mouse interface. Auto-discovery checks
  the name and vendor/product ID so it does not select the Mouse interface.
- Multi-finger gestures are not passed through while single-finger scroll mode
  is on. Toggle back to normal mode with another three-click sequence.

## License

MIT. See `LICENSE`.
