# OpenWrt add-on packages for the Sony NCP-HG100

Two OpenWrt packages for the Sony NCP-HG100 (Qualcomm IPQ4019), built and
tested on OpenWrt 25.12.6 (ipq40xx/generic, kernel 6.12) with the stock
kernel and device tree.

| Package | Content |
|---|---|
| `kmod-hg100-audio` | Speaker playback (IPQ4019 I2S0 → RT5628 codec → amplifier) as out-of-tree kernel modules, plus touch button handling (volume up/down, mic button = speaker mute) |
| `hg100-ring` | Command line control of the outer LED ring (board MCU at I2C 1-0x15): colour, brightness, blink, rainbow, the MCU's animated patterns, timed auto-off with fade |

## Layout

```
drivers/kbuild.mk            settings for building the modules directly against the SDK
drivers/hg100-audio/         module sources
package/hg100-audio/         OpenWrt package (kmod-hg100-audio)
package/hg100-ring/          OpenWrt package (hg100-ring)
```

`hg100-clktest.c` is a clock test module used during development. It is
built by the module Makefile but is not part of the package.

## Build

Unpack the OpenWrt 25.12.6 SDK for ipq40xx/generic as `sdk/` in the
repository root (`package/hg100-audio/Makefile` finds the module sources at
`$(TOPDIR)/../drivers/hg100-audio`), then:

```sh
ln -s ../../package/hg100-audio sdk/package/hg100-audio
ln -s ../../package/hg100-ring  sdk/package/hg100-ring
make -C sdk defconfig
make -C sdk package/hg100-audio/compile package/hg100-ring/compile
```

The packages are written to `sdk/bin/`. Install them on the device with
`apk add --allow-untrusted <file>`.

## kmod-hg100-audio

- `/etc/init.d/hg100-audio` loads the modules at the end of boot. If a
  previous load did not finish (for example a kernel crash), loading is
  skipped at the next boot so the device cannot get stuck in a reboot loop.
  Remove `/etc/hg100-audio.loading` and start the service again to retry.
- `/etc/asound.conf` makes the default ALSA device mix stereo into the
  speaker channel.
- Volume buttons change the speaker volume; the mic button mutes/unmutes.

## hg100-ring

```sh
hg100-ring on blue 30          # solid colour at 30 % brightness
hg100-ring blink red
hg100-ring rainbow --period 20
hg100-ring effect circle --color green
hg100-ring on white --duration 60 --fade 3
hg100-ring off
hg100-ring                     # full usage
```

The ring state applied at boot is set in `/etc/config/hg100-ring`
(`option command 'off'` by default). The script never writes the MCU fan
registers (0x02, 0x13) or the bootloader register (0x0F).

## License

GPL-2.0-only. See `LICENSE`.
