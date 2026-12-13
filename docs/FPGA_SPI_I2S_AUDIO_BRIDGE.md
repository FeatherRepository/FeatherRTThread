# FPGA SPI to I2S external-DAC bridge

Current integration: `FEATHERTALK_USING_FPGA_AUDIO_BRIDGE` is enabled in
`FeatherTalk_M55/rtconfig.h`. The bridge registers `sound1` alongside the
onboard `sound0`/ES8388 device. `sound0` remains the default after reset; the
user can select `sound1` at runtime in Audio Settings, Media, USB Audio, or MSH.

This document defines the M55-side interface for the Tang Nano 1K SPI to I2S
bridge. The low-level `ft_fpga_audio_bridge_write_s24le()` API remains available
for transport tests. Normal audio clients open `sound1` through the same
RT-Thread device API used for `sound0`; the `sound1` adapter converts logical
16/24-bit, mono/stereo, 16/24/48/96 kHz PCM to the bridge's fixed physical
format and applies software volume.

## E84 to Tang Nano wiring

Use the E84 RPi 40-pin connector (`CN5`).  These signals are already level
translated to 3.3 V on the E84 baseboard.  They are the SDK's SCB9 (`spi1`)
pins, not the ES8388 I2S pins.

| E84 SoC / SDK | E84 CN5 RPi pin | Signal direction | Tang Nano 1K FPGA pin | FPGA signal |
|---|---:|---|---:|---|
| P15.0, SCB9 SPI CLK | 23, SCLK | E84 -> FPGA | package 24 / P1.9 | `spi_sclk` |
| P15.1, SCB9 SPI MOSI | 19, MOSI | E84 -> FPGA | package 22 / P1.7 | `spi_mosi` |
| P15.3, SCB9 SPI SELECT0 | 24, CE0 | E84 -> FPGA | package 23 / P1.8 | `spi_cs_n` |
| P15.2, SCB9 SPI MISO | 21, MISO | FPGA -> E84 | package 18 / P1.6 | `spi_ready` |
| GND | 6, 9, 14, 20, 25, 30, 34 or 39 | common reference | any GND | GND |

Do not connect the E84 5 V rail to the Tang Nano when the Tang board is USB
powered.  The connection needs a common ground; all signal pins above are
3.3 V logic.  `spi_ready` is intentionally wired onto MISO.  It is not an SPI
reply stream; it is a static flow-control input sampled by the M55 driver.

The same nets are also present on `CN8` (PMOD2): pin 3 MOSI, pin 4 SCLK,
pin 1 MISO/READY and pin 9 SS0/CS#.  CN5 is less ambiguous for the initial
wire harness because its standard RPi labels match the driver documentation.

## Tang Nano to PCM5102A module

The supplied module schematic is a PCM5102A board with a 5 V input LDO and a
five-pin I2S header `P3`.  This bridge uses four-wire I2S and drives the
module `SCK` from the FPGA's `i2s_mclk` output.

| Tang Nano FPGA pin | Output | PCM5102A module connector | Module signal |
|---:|---|---:|---|
| package 16 / P1.4 | `i2s_bclk`, 6.144 MHz | P3.3 | BCK |
| package 27 / P1.2 | `i2s_lrck`, 96 kHz | P3.1 | LRCK |
| package 15 / P1.3 | `i2s_sdout`, 24-bit I2S | P3.2 | DIN |
| P1.16 or P1.17 | common reference | P3.5 | DGND |
| package 17 / P1.5 | `i2s_mclk`, 24.576 MHz average | P3.4 | SCK |

Power the PCM5102A module at its `P1.2 = +5 V`, with `P1.1 = GND`; do not
feed its 5 V input from the Tang Nano 3.3 V rail.  Keep the FPGA, E84 and DAC
grounds common.  The digital I2S inputs on this module are powered from its
on-board 3.3 V rail and match Tang Nano I/O levels.

The Tang assignment above is derived from the bundled Tang Nano 1K schematic
(`gowin-tang-nano-audio-bridge/docs/Sipeed_Tang_Nano_1K_Schematic_6100.pdf`,
page 4).  Do not use FPGA package pin 21: it is LCD FPC `DEN`, not a P1/P2
expansion signal.  The selected P1.2..P1.9 pins are on the board's 3.3 V
`VBANK1`; P1.18/P1.19 are 5 V power pins and must not be used as logic I/O.

Set the module's control jumpers before test: `FMT=GND` (P5.3 to P6, I2S),
`FLT=GND` (P5.4 to P6, normal latency), `DEMP=GND` (P5.1 to P6, off), and
`XSMT=DVDD` (P5.2 to P4, unmuted).  Do not leave the straps floating.

The present 1K prototype derives BCK/LRCK from its 27 MHz board oscillator by
fractional division. It is suitable for functional playback and driver
bring-up, not a final low-jitter HiFi clock architecture. A final DAC board
should use an audio XO / clock generator appropriate to the 44.1 kHz and
48 kHz sample-rate families.

## Variant: drive the on-board ES8388 instead of an external DAC

The baseboard already routes the SoC's TDM0 I2S lines to its ES8388 codec
through four series 0 Ω resistors (R1~R4 on the baseboard, per
`docs/board/PSOC-Edge-E84/Edgi-Talk_原理图分析.md` §9):

| SoC pin | Net | ES8388 pin |
|---|---|---|
| P21.1 | I2S_TX_SD | DSDIN |
| P21.2 | I2S_TX_SCK | SCLK |
| P21.3 | I2S_TX_MCK | MCLK |
| P12.3 | I2S_TX_FSYNC | LRCK |

To let the FPGA drive that codec instead of the SoC:

1. Remove R1~R4 on the baseboard.
2. Bridge the same four ES8388 pins to the Tang Nano I2S outputs
   (`i2s_bclk` / `i2s_lrck` / `i2s_sdout` / `i2s_mclk`).
3. The FPGA then becomes the I2S master and the ES8388 its slave. The ES8388
   I2C control bus (P8.0/P8.1) is unaffected, so codec configuration does not
   change.

This reuses the same `sound1` driver and the same UI selection; only the
physical termination differs. The ES8388 must be reconfigured for slave mode
and the expected MCLK/BCLK ratio, so the codec register settings differ from
the TDM0 path. The MD8002 amplifier and speaker need no change.

Note that `sound0` must not be opened while the FPGA drives the codec: the
SoC's TDM0 pins are disconnected from the codec by this change, so TDM0
output goes nowhere, but its clocks still run. See
`docs/PSE84_SPI_TO_I2S_ROUTES.md` for why the SoC cannot perform this
conversion itself.

## Wire protocol and flow control

- SPI master: E84 M55 SCB9 (`spi1`), mode 0, MSB-first, 8-bit words, 12 MHz.
- PCM: fixed 96,000 Hz, stereo, signed 24-bit.
- A frame is 48 bits: `left[23:0]` then `right[23:0]`, each MSB first.
- A transaction has `6 * N` bytes where `1 <= N <= 128`; CS# remains low for
  all frames in the burst, then rises only at a 48-bit frame boundary.
- The M55 public API accepts interleaved packed S24_LE frames and reverses
  bytes within each sample before SPI transmission.
- `READY=1` is a credit, not simply a non-full flag: the FPGA guarantees at
  least 128 FIFO entries are free.  The M55 never starts a burst without it.

This driver requires the companion FPGA RTL whose `async_fifo` exports the
free-running audio-domain `r_ready_burst` credit signal and whose
`spi_pcm_slave` maps that signal to `spi_ready`.
Older FPGA images that drive READY as `!fifo_full` must be rebuilt before
continuous audio is tested, otherwise a multi-frame SPI burst can overrun the
last few FIFO slots.

## SDK integration and playback

`projects/FeatherTalk_M55/rtconfig.h` enables `RT_USING_SPI`, `BSP_USING_SPI`,
`BSP_USING_SPI1` and `FEATHERTALK_USING_FPGA_AUDIO_BRIDGE`. The driver lives
under `applications/fpga_audio_bridge/`, attaches `fpgai2s` to `spi1`, and
registers the standard output device `sound1` at boot.

The two local outputs are peers:

| Device | Physical path | Logical PCM interface | Default |
|---|---|---|---|
| `sound0` | SoC I2S/TDM -> ES8388 -> MD8002 | 16/24-bit, mono/stereo, 16/24/48/96 kHz | Yes |
| `sound1` | SoC SPI1 -> FPGA -> I2S -> PCM5102A | Same logical interface; converted to 96 kHz/24-bit stereo | No |

The system output owner arbitrates streaming clients as before. Local WAV/MP3,
USB UAC, A2DP Sink, LE Audio, AirPlay2 and KWS playback all resolve the selected
output at stream open instead of hard-coding `sound0`. Switching an active local
media track closes the old stream before selecting the other device. Other
clients must be stopped before changing the system output.

### UI playback

- **Settings > Audio**: select either `Onboard speaker` or
  `SPI-to-I2S external DAC`, then open its properties. The FPGA page shows the
  logical input format, software volume and fixed physical output format.
- **Media**: choose `Speaker`, `FPGA DAC`, or `Bluetooth`, then play a WAV/MP3.
  The FPGA selection is persistent through the UI preference store.
- **Settings > USB > USB Audio**: select `sound1` before starting host playback.
  UAC exposes 16/24/48/96 kHz, 16-bit stereo input to the device; `sound1`
  resamples and expands that stream to 96 kHz/24-bit stereo. The UAC capture
  terminal remains the independent `mic0` path at 16 kHz/16-bit stereo.

### MSH playback and transport test

After loading the matching FPGA image and connecting the wires:

```text
msh /> ft_fpga_audio status
msh /> ft_fpga_audio tone 3
msh /> feather_audio_output fpga
msh /> feather_audio_status
msh /> feather_player scan
msh /> feather_player list
msh /> feather_player output fpga
msh /> feather_player play 0
msh /> feather_player status
```

Use `feather_audio_output onboard` or `feather_player output speaker` to return
to ES8388. `feather_player output bt` still selects the independent Bluetooth
A2DP Source route. `ft_fpga_audio tone 3` bypasses the system selector and sends
a three-second 1 kHz S24_LE test tone directly through the bridge; it is a
transport/DAC test, not a mixer or default-output operation.

`ft_fpga_audio status` should show `READY=high` while idle. During playback its
frame and burst counters must increase. `feather_audio_status` reports both the
selected logical device and the FPGA transport state. For USB playback,
`feather_usb status` reports the negotiated UAC input format; the host-to-device
byte counter and FPGA frame counter must both advance.

## 2026-09-05 FPGA-UAC bring-up image

These are historical notes for the former compile-time direct-UAC prototype,
not the current runtime-selectable `sound1` integration.

- M55 was rebuilt successfully after enabling the direct UAC output path.
  The programmed `projects/FeatherTalk_M55/rtthread.hex` SHA-256 is
  `DE4F1C19DD68FFCBF599F520B47EB2B2F6113742D87BA8A88C7C0E5233C7A521`.
- Infineon OpenOCD/KitProg3 erased and wrote the M55 SMIF XIP image, then
  completed its command normally. M33 secure firmware was intentionally not
  rewritten: the change is wholly in the M55 application image.
- The current Windows host did not have a `VID_FFFF&PID_F502` USB device
  present after programming, so host enumeration and audio playback remain a
  hardware validation item. The KitProg3 debug USB connection is not the E84
  USB device data connection.
