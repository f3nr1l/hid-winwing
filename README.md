# hid-winwing (URSA MINOR fork)

A friendly fork of the mainline Linux `hid-winwing` driver that adds backlight
(LED) and force feedback (rumble) support for the **WinWing URSA MINOR** sticks
and **URSA MINOR Combat** throttle.

## Credit

The original `hid-winwing` driver was written by **Ivan Gorinov** and is part of
the mainline Linux kernel (submitted through the `linux-input` list). It brings
up the WinWing Orion 2 throttle and its LEDs. This repository is a fork built on
top of that work; all upstream credit belongs to its author. The goal is to
feed these additions back upstream.

## What this fork adds

On top of the upstream Orion 2 support, the driver now handles the URSA MINOR
sticks (USB `4098:bc29` and `4098:bc2a`) and URSA MINOR Combat throttle
(USB `4098:b940`) through standard kernel interfaces:

- **Backlight** exposed through the `leds` class. Each stick has a single
  monochrome backlight, registered as `…::backlight`, controllable through
  `/sys/class/leds/*/brightness`. Not applicable to throttle (no backlight).
- **Force feedback** exposed through the kernel force-feedback API
  (`FF_RUMBLE`). The single rumble motor is driven from the standard `evdev`
  path, so any application using the FF API can play rumble effects. The
  throttle has a motor in each lever, we operate both together.

Both features use the vendor report already reverse-engineered by the upstream
driver; no proprietary firmware or userspace daemon is required.

URSA MINOR Combat throttle protocol details published in an open issue for
[Alphonsvds joystick-mapper](https://github.com/Alphonsvds/joystick-mapper/issues/62)
by Github user [wWw-minnchi](https://github.com/wWw-minnchi).

## Building and installing (DKMS)

The module is packaged for DKMS so it rebuilds automatically against new
kernels.

```sh
# Copy the sources under the DKMS tree (name/version come from dkms.conf)
sudo cp -r . /usr/src/hid-winwing-4.0.1

# Register, build and install
sudo dkms add     -m hid-winwing -v 4.0.1
sudo dkms build   -m hid-winwing -v 4.0.1
sudo dkms install -m hid-winwing -v 4.0.1

# Load it (or replace an already-loaded copy)
sudo modprobe -r hid_winwing 2>/dev/null || true
sudo modprobe hid_winwing
```

Building requires the kernel headers for your running kernel: the
`linux-headers-$(uname -r)` package on Debian/Ubuntu, or the matching
`kernel-devel` package on RPM-based distributions.

To build out-of-tree without DKMS:

```sh
make -C /lib/modules/$(uname -r)/build M=$(pwd) modules
```

## Unprivileged LED access (optional)

Force feedback works for the logged-in user out of the box. The `leds` class,
however, creates its brightness attribute as `root:root`, so adjusting the
backlight would otherwise require `sudo`. The included udev rule aligns the LED
with the stick's input device (group `input`, group-writable), scoped strictly
to this driver:

```sh
sudo cp udev/99-winwing-leds.rules /etc/udev/rules.d/
sudo udevadm control --reload
sudo udevadm trigger --subsystem-match=leds
```

## License

GPL-2.0, matching the upstream driver it derives from. See `LICENSE`.

## Trademarks and affiliation

WinWing and URSA MINOR are trademarks of their respective owners. This project
is an independent, unofficial driver and is **not affiliated with, endorsed by,
or supported by** the hardware manufacturer.
