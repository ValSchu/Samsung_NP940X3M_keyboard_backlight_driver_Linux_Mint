# Samsung NP940X3M keyboard backlight

An experimental, out-of-tree Linux driver for the white keyboard backlight on
the Samsung NP940X3M-K03US. It is intentionally restricted to the tested
hardware and firmware:

- Product: `940X3M`
- Board: `NP940X3M-K03US`
- BIOS: `P04AGE.048.170731.PS`

The driver uses the firmware's WMI method `WM00` through GUID
`C16C47BA-50E3-444A-AF3A-B1C348380001` and the SABI-v3 keyboard-backlight
commands verified on this machine. It uses the ACPI/WMI-mediated interface,
not direct firmware-memory access. Do not broaden the DMI match or use these
commands on another model/BIOS without independently verifying the interface.

## Controls

The backlight appears as `/sys/class/leds/samsung::kbd_backlight`:

- Brightness: `0` (off) through `3` (maximum)
- Fn+F9 cycles through off, levels 1–3, then off again

```sh
cat /sys/class/leds/samsung::kbd_backlight/brightness
echo 0 | sudo tee /sys/class/leds/samsung::kbd_backlight/brightness
echo 3 | sudo tee /sys/class/leds/samsung::kbd_backlight/brightness
```

## Install with DKMS

Install the matching kernel headers and DKMS, then run these commands from the
cloned repository:

```sh
sudo apt install dkms linux-headers-$(uname -r)
sudo install -d /usr/src/np940x3m-kbd-backlight-0.1
sudo install -m 0644 np940x3m_kbd_backlight.c Makefile dkms.conf \
  /usr/src/np940x3m-kbd-backlight-0.1/
sudo dkms add -m np940x3m-kbd-backlight -v 0.1
sudo dkms install -m np940x3m-kbd-backlight -v 0.1
sudo install -D -m 0644 np940x3m-kbd-backlight.modules-load \
  /etc/modules-load.d/np940x3m-kbd-backlight.conf
sudo modprobe np940x3m_kbd_backlight
```

Check the result:

```sh
dkms status np940x3m-kbd-backlight/0.1
cat /sys/class/leds/samsung::kbd_backlight/brightness
```

## Remove

```sh
sudo modprobe -r np940x3m_kbd_backlight
sudo dkms remove -m np940x3m-kbd-backlight -v 0.1 --all
sudo rm /etc/modules-load.d/np940x3m-kbd-backlight.conf
sudo depmod -a
```

The in-tree `samsung-laptop` module is not force-loaded. The driver was
successfully tested on Linux Mint 21.3 with kernel `5.15.0-204-generic`;
reboot and suspend/resume behavior still need testing.

## Extending support

Samsung firmware interfaces vary across models and BIOS versions. For another
device, first identify its WMI/ACPI method and verify the protocol and
brightness readback on that exact hardware. Then add a narrowly scoped DMI
match only after testing; do not assume that a matching Samsung WMI GUID means
the same commands are safe or supported.

For general Linux support, the long-term route is to prepare and submit an
in-tree Linux kernel driver patch to the relevant subsystem maintainers. The
kernel contribution process is documented in the
[Linux kernel patch submission guide](https://docs.kernel.org/process/submitting-patches.html).
Linux Mint's normal releases use Ubuntu as their package base, so acceptance
upstream is the right first step; Ubuntu integration or backporting is a
separate downstream step.
