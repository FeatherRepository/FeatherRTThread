# FeatherTalk on-board verification record (PSE84 / KIT_PSE84_EVAL_EPC2)

This file records what was measured on a real board during the on-board
verification session, and what is still open.

## 1. Programming pipeline: three separate root causes

The original "flashing fails" symptom had three different causes stacked on
top of each other. Each one alone is enough to make programming silently
wrong, so all three are fixed in `tools/freather/flash-demo.ps1` plus the new
helper `tools/freather/openocd/feathertalk_program.tcl`.

| Symptom | Root cause | Fix |
|---|---|---|
| `kitprog3: failed to acquire the device` / `Target is not in Test Mode` | The board already runs in `DEVELOPMENT` life cycle, so KitProg3 must not try to acquire it in Test Mode | `kitprog3 acquire_config off` before `init` |
| `Warn : no flash bank found for address 0x60580400`, `wrote 0 bytes` | The CMSIS-flash banks are attached to `cat1d.cm33`, but the current target was still `cat1d.sys`, so OpenOCD found no bank and wrote nothing at all | `targets cat1d.cm33` before writing |
| `Error: Target not halted` | The flash algorithm needs the CPU stopped | `reset_halt cm33` before writing |
| `verify_image` reports every byte different, flash content equals `old AND new` | The Infineon SMIF flash loader only clears bits. `flash write_image` without `erase` programs a sector that still holds the previous image, which yields the bitwise AND of old and new content | `flash write_image erase` |

The last one is the dangerous one: OpenOCD reported `wrote 749568 bytes` and
only the verify step revealed that not a single byte had landed. The board
was running a **stale M33 image** the whole time.

After the fix:

```
wrote 749568 bytes from file .../FeatherTalk_M33/build/rtthread.hex in 6.9s
verified 741216 bytes
wrote 6266880 bytes from file .../FeatherTalk_M55/rtthread.hex in 63.1s
verified 6263024 bytes
```

`tools/freather/flash-feathertalk.ps1` now works end to end for both cores.

## 2. Flash layout used on this board

The PSE84 external QSPI is 16 MiB and the board BSP splits it into three
application areas plus trailers (`cymem_gnu_CM33_0.ld`):

| Area | Address | Content |
|---|---|---|
| `m33s_nvm` | `0x60100000` | CM33 secure firmware (the `secure_fw` project) |
| `m33_nvm` | `0x60340000` | CM33 non-secure product application |
| `m55_nvm` | `0x60580000` | CM55 application (FeatherTalk_M55) |

Each image has a 0x400 byte header, so the vector table of every image sits at
`base + 0x400`. `CY_CM55_APP_BOOT_ADDR` is `0x60580400`, which is where the
CM33 starts the CM55 (`board/board.c`: `Cy_SysEnableCM55(MXCM55,
CY_CM55_APP_BOOT_ADDR, 10)`).

The secure alias `0x70xxxxxx` maps to the same 16 MiB, so the M33 merged image
(`build/rtthread.hex`, `m33s` + `m33`) covers `0x60340400..0x603E026C` and
`0x70100000..0x701150F4` at the same time.

## 3. Host audio into the board (verified)

The board enumerates as a USB Audio Class device:

```
USB Composite Device      USB\VID_FFFF&PID_F502\FTALK-UAC2-0002
Media                     FeatherTalk Bidirectional USB Audio
AudioEndpoint (render)    鎵０鍣?(2- FeatherTalk Bidirectional USB Audio)
                          SWD\MMDEVAPI\{0.0.0.00000000}.{E8B96B2B-C0A1-4424-9517-9C6B91D9DABF}
AudioEndpoint (capture)   楹﹀厠椋?(2- FeatherTalk Bidirectional USB Audio)
```

The render endpoint is the host -> device direction, i.e. exactly what the
`USB UAC 闊抽浼犵粰鏉垮瓙` step needs. A 440 Hz sine WAV was rendered into that
endpoint with a small `winmm` helper (`waveOut` with an explicit device index,
so the machine default audio device is not touched).

Measured on the board (`feather_usb`):

```
before:  UAC2 out: 16000 Hz 16-bit 2-ch stream=0 host->device=0KiB
after :  UAC2 out: 48000 Hz 16-bit 2-ch stream=0 host->device=1874KiB
         UAC2 diag cb=9997 ring=0B read=1912832B wake=19242 open=2 write=467/1912832B
```

So the host audio reaches the CM55, is unpacked by the UAC2 worker and is
handed to the selected audio device.

## 4. sound2 (SPI -> Smart I/O) status

`feather_audio_output sound2` selects the SoC-native route and the UAC worker
follows it, because the UAC writer always uses
`ft_audio_get_output_device_name()`.

Measured while a 20 s host tone was played through the USB UAC endpoint:

```
local output sound2 -> 0
smartio-i2s: ready, 48000 Hz, frames=960511, words=3842044, dropped=0,
              timeouts=0, underruns=0, err=0
smartio-i2s: SCB6 peri=49230769 Hz txfifo=0
UAC2 out: 48000 Hz 16-bit 2-ch stream=0 host->device=3759KiB overruns=0
```

20 s at 48 kHz is 960000 stereo frames, and 959487 of them went through the
`sound2` device into the SPI serializer with **no dropped frame and no
timeout**. The chain "host USB UAC -> CM55 -> sound2 -> SCB6 SPI serializer"
is therefore complete.

### The SCB6 peripheral clock

The board design does not use SCB6 (it is `UNUSED_SCB_4`), so the generated
peripheral setup never clocks it. Without a peripheral clock the SPI never
shifts a word out, the transmit FIFO stays full and every frame after the
first is dropped - the status output showed `frames=478207, words=62`,
which is exactly that signature.

`applications/smartio_i2s/feathertalk_smartio_i2s.c` now enables SCB6 itself:

* `Cy_SysClk_PeriGroupSlaveInit(CY_MMIO_SCB6_PERI_NR, ...)` - SCB6 occupies
  group 1 slot 11, which is free, and it uses the same group root clock
  (CLK_HF10) as every other SCB of the board, so nothing else is disturbed.
* Peripheral clock group 1 has **no free divider** (8 bit 0..4, 16 bit 0..3,
  16.5 bit 0..1 and 24.5 bit 0 are all taken), so SCB6 takes over the
  fractional 16.5 bit divider 1, which was configured but not assigned to
  any peripheral.
* The two API families matter: `Cy_SysClk_PeriPclkAssignDivider()` names the
  peripheral, while `Cy_SysClk_PeriPclkSet*Divider()` names the peripheral
  clock **group**. The generated code follows the same split.
* The board root clock is 400 MHz. A 48 kHz frame rate needs a 49.152 MHz
  peripheral clock, which the 16.5 bit divider produces with integer part 8
  and fraction part 4 (8.125 -> 49.23 MHz, 0.16 % off 48 kHz). With the
  integer 8 bit divider the rate would be 48.83 kHz, 1.7 % off.

### Three more defects that only show up on the board

1. **The controller kept a stale rate.** The sound2 adapter programmed the
   controller on the first open only. The USB worker closes and reopens the
   device whenever the host negotiates a new rate, and the reconfigure was
   skipped, so the serializer kept running at 16 kHz while the host sent
   48 kHz. The adapter now remembers the rate the controller was programmed
   with and reprograms it on open when it differs.

2. **Switching the output device did not carry the format over.** The audio
   layer now remembers the requested stream format and applies it to a newly
   selected device (`ft_audio_select_output`). Without it a freshly selected
   device starts at its own default rate.

3. **The write path burst the transmit FIFO.** The USB stream arrives in
   chunks that are far bigger than the 64 word FIFO, and the old code simply
   dropped whatever did not fit. The write path now waits for a free FIFO
   slot and counts what is really dropped (`dropped=`, `timeouts=` in
   `ft_smartio_i2s`) instead of counting it as sent.

4. **The two channels shared one I2S slot.** The word select toggles every
   32 SCK, i.e. every two SPI words, so one stereo frame is two 32 bit slots.
   The old code wrote the left and the right sample into the same slot. The
   data now goes out as the official example does it: one 32 bit slot per
   channel, with the 16 bit sample in the upper half (MSB aligned), so a
   codec in 32 bit I2S mode gets the original full scale value. Four SPI
   words per stereo frame, which is also what `words=3842044` shows
   (960511 frames x 4).
## 4b. The FPGA bridge output is compiled out

`FEATHERTALK_USING_FPGA_AUDIO_BRIDGE` is `#if 0`'d in
`projects/FeatherTalk_M55/rtconfig.h`, so the FPGA bridge driver is not
compiled at all and the product only has the two SoC based outputs:

| Output | Route | Status |
|---|---|---|
| `sound0` | SoC TDM0 -> on-board ES8388 -> MD8002 -> speaker | active |
| `sound1` | external SPI-to-I2S FPGA bridge (Tang Nano + PCM5102A) | **not built** |
| `sound2` | SoC SCB6 SPI + port 11 Smart I/O | active |

The FPGA entry is also hidden at compile time in the UI (settings audio page,
USB audio page and the media page), so the output device list only shows
`sound0` and `sound2`. With the bridge gone, CN5 pins 19/21/23/24/26
(SPI9 MOSI/MISO/CLK/SS0/SS1) are free for another peripheral; see
`docs/PSE84_CN5_40PIN_ALLOCATION.md`.

Note: the USB function is a runtime setting. After a board reset the product
can come up as `function=none`; `feather_usb audio` switches the composite
device back to UAC2, and the host then re-enumerates the endpoints.
## 5. The design-time part of the route

The I2S route needs three things that live in the Device Configurator:
the Smart I/O instance, the SCB6 SPI instance and the nets between them.

All of it is now **in the board design**
(`projects/libs/TARGET_APP_KIT_PSE84_EVAL_EPC2/config/design.modus`):

* the `smartio` personality for `ioss[0].port[11].smartio[0]` with the LUT and
  data unit settings of the official example,
* the `spi` personality for `scb[6]`,
* pin personalities for P11.1, P11.5 and P11.7,
* a `tcpwm` personality for group 0 counter 2 (the MCLK counter on this board),
* the seven nets: three chip terminals to SCB6, three I/O terminals to the
  pads and the MCLK output to P11.7.

The blocks are taken verbatim from Infineon's `mtb-example-psoc-edge-smartio-i2s`
for the same KIT_PSE84_EVAL_EPC2 board; see
`docs/PSE84_SMARTIO_I2S_CONFIG_CHANGES.md` for the parameter list.

Because the generated code cannot be produced on this machine (the Device
Configurator needs the private ModusToolbox `hardware-config-server`), the
firmware performs the parts that the generator would have produced:

| Generated code would do | Firmware does it in |
|---|---|
| clock the SCB6, the Smart I/O and the MCLK counter | `ft_sio_clocks_setup()` assigns all three to the same 16.5 bit divider of peripheral clock group 1 (49.23 MHz) |
| drive mode and slew of P11.1 / P11.3 / P11.5 | `ft_sio_pads_configure()` configures them as fast-slew strong GPIO outputs |
| MCLK pad source | `ft_sio_pads_configure()` selects `P11_7_TCPWM0_LINE_COMPL0` in the HSIOM |
| Smart I/O LUT/DU configuration | `ft_smartio_i2s_configure()` (already the case) |

The Smart I/O chip terminals need no register: the high speed IO matrix table
of this package shows that SCB6 is the SCB routed to port 11
(`P11_1_SCB6_SPI_MOSI`, `P11_3_SCB6_SPI_SELECT0`), and the port 11 Smart I/O
observes that SCB's SPI signals - exactly the three nets the official example
declares.

> **This statement was wrong and is retracted - see section 7.** The HSIOM table
> only routes a peripheral signal to a *pad*. Which peripheral signal reaches a
> Smart I/O *chip terminal* is a property of the device configuration, and the
> Smart I/O block itself has no register for it
> (`SMARTIO_PRT_Type` in `cyip_smartio.h` has only `CTL`, `SYNC_CTL`,
> `LUT_SEL`, `LUT_CTL`, `DU_SEL`, `DU_CTL` and `DATA`). Firmware cannot
> substitute for it.

### What is left to do

1. Measure the waveform on the pads (P11.1 SDO, P11.3 WS, P11.5 BCLK,
   P11.7 MCLK) with a logic analyser on the CN5 40-pin header.
2. Optionally regenerate `GeneratedSource/` with a full ModusToolbox
   installation, so the generated files match the updated design.
### How to regenerate the configuration on this machine

`device-configurator-cli` gets further than before:

```
--library <device-db>/props.json,<mtb-device-support-pse8xxgp>/props.json
```

with `device-db` taken from `https://github.com/Infineon/device-db`. The code
generator then fails with `Unable to locate 'hardware-config-server'`, which
is a private ModusToolbox tool and is not part of this repository. The Device
Configurator GUI (or a full ModusToolbox installation) is therefore needed for
the regeneration step.

## 7. Logic analyser measurement: `sound2` does not reach the pins

The DSLogic U2Pro16 was driven from the CLI (`dsview-cli`, see
`DSView/tools/dsview-cli/README.md`), the host played a 48 kHz ramp into the
board and the capture ran at 50 MS/s on four channels:

```
dsview-cli capture --serial U2Pro16 --samplerate 50000000 --duration 2 \
  --threshold 1.65 --channels 0,1,2,3 --channel-names BCLK,WS,SDO,MCLK \
  --output captures/i2s.vcd --raw-output captures/i2s.raw
```

The capture itself is healthy: 100 000 768 samples in two seconds, no loss.
**The four probed pins are static.** The complete 50 MB raw stream contains
nothing but `0x00` and `0xFF` bytes in a perfect 16x`00` + 16x`FF` pattern
(period 32 bytes = one frame of four channels):

```
byte histogram: {0: 25000192, 255: 25000192}
bytes differing from the 16x00+16xFF pattern: 0
```

Under the byte plane layout of the DSLogic this reads as P11.5 = 0,
P11.3 = 0, P11.1 = 1, P11.7 = 1 - i.e. no clock anywhere. While the audio was
playing, the board reported `frames=1159166 words=4636664 dropped=0
timeouts=0`, so the SCB6 SPI master did shift the samples out.

### What that proves

**`sound2` does not work.** The earlier conclusion ("960511 frames, 3837948
words, zero drops") only proved that the SPI master consumed the transmit
FIFO; it never proved that a single bit reached a pad. The controller
counters are incremented by the firmware, not by the hardware.

### Root cause

The route needs the port 11 Smart I/O to observe the SCB6 SPI signals on its
chip terminals. That mapping is part of the **device configuration**:

* `projects/FeatherTalk_M55/libs/TARGET_APP_KIT_PSE84_EVAL_EPC2/config/GeneratedSource`
  contains no `cycfg_smartio.c` and no Smart I/O entry in `cycfg_routing.h`,
  because the design change was never regenerated into code;
* the Smart I/O block has no register to select the chip terminal source
  (`cyip_smartio.h`), so firmware cannot route SCB6 to chip0/1/3 by itself;
* `design.modus` already carries the personality (see
  `docs/PSE84_SMARTIO_I2S_CONFIG_CHANGES.md`), so the change only has to be
  regenerated once a Device Configurator with the PSE84 device database is
  available.

The pads therefore keep the GPIO state the firmware set (`outVal = 1`), the
Smart I/O fabric has no clock input, and the TCPWM line output of the MCLK
counter is not enabled in the device configuration either.

### Getting the device configuration generated

**This now works on this machine.** The Device Configurator CLI in
`tools/device-configurator` needs three things:

* the Infineon device database - a checkout of
  <https://github.com/Infineon/device-db> is enough, it already contains
  `PSE846GPS2DBZC4A`, the `CYW55513IUBG` Bluetooth/Wi-Fi companion and the
  `S70KS1283` QSPI flash of this board. A sparse checkout of those three
  folders is in `official-resources/sdk/device-db`;
* the ModusToolbox base tools - `hardware-config-server` and `mtbquery`. They
  are part of the "ModusToolbox Tools Package" and are installed with
  `/VERYSILENT /DIR=<path>`; a copy now lives in
  `C:\Users\uan-gpd\ModusToolbox\tools_3.9`;
* the device support library with the personalities. The copy in
  `official-resources/sdk/mtb-dsl-pse8xxgp` (1.6.0.1310) works; the older
  1.1.1.824 copy in `libraries/components/` rejects a `Route Control` value
  that the design still uses.

`tools/device-configurator/generate-config.ps1` runs the whole thing:

```powershell
$env:MTB_TOOLS_DIR = 'C:\Users\uan-gpd\ModusToolbox\tools_3.9'
.\tools\device-configurator\generate-config.ps1
```

### What the design still needed

The hand written design patch only added the personalities and the signal
nets. The generator rejected it with five precise errors, all of which are
fixed now:

| Error | Fix |
|---|---|
| `The 'Clock' / 'Clock Signal' / 'Clock Divider' parameter must not be empty` | the SCB6, the Smart I/O and the TCPWM counter need a peripheral clock - one net from `peri[0].group[1].div_24_5[0]` (the only unused divider of the group) to all three |
| `Fractional divider must be 0 for SPI interface` | the same divider must be an integer one for the SCB: `intDivider=8`, `fracDivider=0` |
| `P11.7 must not be connected to cnt[2].line_compl[0]` | P11.7's pad function is `TCPWM0_LINE_COMPL0`, i.e. only counter 0 can drive it, and counter 0 is the board's general purpose timer. The MCLK moved to **TCPWM group 0 counter 3** and **P10.5 (CN5 pin 18)**, whose pad function is `TCPWM0_LINE_COMPL3` |
| `Block 'P10[5]' must be enabled` | P10.5 had no pin personality, so the pin was disabled |
| one net per divider | the three clock consumers have to share one net |

With those fixes the generator produces the complete Smart I/O configuration
(`CYBSP_SMART_IO_11_config` with all six LUTs, the data unit and the bypass
mask) in `cycfg_pins.c`, and `GeneratedSource/` has been refreshed with it.

### Checking the capture layout

`tools/logic/i2s_analyze.py` decodes the raw stream. `--frames N` prints the
raw frames instead of decoding them, which is how the layout of the capture is
checked:

```
python tools/logic/i2s_analyze.py captures/i2s.raw --samplerate 50000000 \
  --channels 4 --frames 3
```

With CH0 on a static low pin, CH1 on 3.3 V and CH2/CH3 on GND, the byte plane
layout must print `0000000000000000 | ffffffffffffffff | 0000... | 0000...`
for every frame; a per sample packed layout would print one identical byte
per sample instead.

### Alternatives that need no Device Configurator

1. **TDM1** - the HiFi audio route the project already plans for
   (`docs/Edgi-Talk_Core_拓展载板_接口分配方案.md`): TX_SCK = P11.0,
   TX_FSYNC = P11.1, TX_SD = P11.2, TX_MCK = P11.7. A hardware I2S
   transmitter, so no Smart I/O is needed, but P11.0 and P11.2 are not on CN5
   (they are BT_REG_ON / WL_DEV_WAKE), so the probe wiring changes.
2. **Smart I/O with the chip terminals fed from the pads** - SCB6 SCLK to
   P11.0 and MOSI to P11.2 through the HSIOM and the Smart I/O bypass
   channels. Keeps the CN5 pinout but depends on the bypass semantics of the
   PSE84 Smart I/O and needs the phase relationship between the SCB clock and
   the Smart I/O clock worked out.

## 6. Serial console cheat sheet

* **COM17** - KitProg3 USB-UART = the CM55 console (`RT_CONSOLE_DEVICE_NAME
  "uart2"`). Send a command, do not just listen: RT-Thread prints nothing
  while it is idle.
* **COM28** - CP210x = the CM33 product console. It was locked by an
  unrelated `remote_bridge` agent during this session.

```
feather_audio_status          # all three outputs and the input
feather_audio_output sound0|fpga|smartio
feather_usb                   # UAC2 counters
ft_smartio_i2s                # Smart I/O controller counters
feather_m55_status            # CM33 IPC link state
```

## 8. sound2 rebuild: the serializer works, the Smart I/O does not

After the device configuration could be regenerated (section 7) the firmware was
aligned with it and flashed again. Two independent problems showed up.

### 8.1 The SCB6 serializer now runs

`
smartio-i2s: ready, 48000 Hz, frames=855039, words=3420156,
              dropped=0, timeouts=0, underruns=0, err=0
smartio-i2s: SCB6 peri=12307692 Hz txfifo=0
`

The SPI master shifts every word out, the FIFO never fills and nothing is
dropped. The peripheral clock is 12.3077 MHz (100 MHz root / 8.125), so the bit
clock is 3.077 MHz for a 48 kHz frame rate with 32 bit slots.

Getting there needed one change: the MTB HAL's mtb_hal_spi_set_frequency()
programs the peripheral clock divider but left the SCB without a running clock,
so the transmit FIFO stayed full and every frame after the first was dropped.
The firmware now programs the divider itself
(Cy_SysClk_PeriPclkSetFracDivider / ...EnableDivider) and only uses the
PDL for the SPI registers.

### 8.2 The Smart I/O fabric: the clock was not the missing piece

The three pads that the Smart I/O drives stay static:

| Pad | CN5 | Expected | Measured |
|---|---|---|---|
| P11.5 | 13 | BCLK, 3.077 MHz square wave | constant high |
| P11.3 | 11 | WS, 48 kHz | constant low |
| P11.1 | 7 | SDO, serial data | constant high |

The registers as they were read at the time:

`
sio: smartio ctl=0x020010d4 enabled=0 clk_src=16
sio: smartio du=63 -> 63 (fabric clock STUCK)
`

* ctl held the value Cy_SmartIO_Init() wrote (ENABLED = 0), so the
  Cy_SmartIO_Enable() write did not stick;
* the data unit counter was frozen at its wrap value 63, so the fabric never
  counted a single SCK cycle.

The first conclusion drawn from this was that the generated configuration had no
clock assignment for the Smart I/O. **That was wrong**: the assignment is
generated, in `cycfg_pins.c`:

`
Cy_SysClk_PeriGroupSlaveInit(CY_MMIO_SMARTIO_PERI_NR, CY_MMIO_SMARTIO_GROUP_NR, CY_MMIO_SMARTIO_SLAVE_NR, CY_MMIO_SMARTIO_CLK_HF_NR);
Cy_SysClk_PeriPclkAssignDivider(PCLK_IOSS_CLOCK_SMARTIO_PCLK_POS_EN11, CY_SYSCLK_DIV_24_5_BIT, 0U);
`

It had simply been searched in the wrong file (`cycfg_peripheral_clocks.c`).

## 9. design.modus corrected, and what the board says afterwards

### 9.1 What was wrong in design.modus

1. **The clock net was broken.** The SCB6 and the MCLK counter were connected to
   `peri[0].group[7].div_16_5[0].clk[0]`, a port that does not exist on this
   device, so the generator rejected the whole design ("The current personality
   does not support the following connection(s)"). The TCPWM counter that the
   board uses (`tcpwm[0].group[1].cnt[6]`) had also been moved off
   `peri[0].group[1].div_16_5[1].clk[0]`.
2. **The three blocks need three clock sources but group 1 has only one free
   divider.** Peripheral clock group 1 of PSE84 holds 8 bit dividers 0..4, 16 bit
   dividers 0..3, 16.5 bit dividers 0..1 and one 24.5 bit divider; all of them
   are used by the board except `peri[0].group[1].div_24_5[0]`
   (CYBSP_SMART_IO_CLK_DIV). SCB6, the Smart I/O fabric and the MCLK counter
   therefore have to share it, which means one single net:

`
<Net>
<Port name="peri[0].group[1].div_24_5[0].clk[0]"/>
<Port name="ioss[0].port[11].smartio[0].clock[0]"/>
<Port name="scb[6].clock_scb_en[0]"/>
<Port name="tcpwm[0].group[0].cnt[3].clock_counter_en[0]"/>
</Net>
`

   The official BSP for this board uses exactly the same net for the Smart I/O
   clock, so this matches the reference design.

With that, the generator succeeds (exit code 0) and the generated code contains
all three assignments:

`
cycfg_peripherals.c: Cy_SysClk_PeriPclkAssignDivider(PCLK_SCB6_CLOCK_SCB_EN, CY_SYSCLK_DIV_24_5_BIT, 0U);
cycfg_peripherals.c: Cy_SysClk_PeriPclkAssignDivider(PCLK_TCPWM0_CLOCK_COUNTER_EN3, CY_SYSCLK_DIV_24_5_BIT, 0U);
cycfg_pins.c:        Cy_SysClk_PeriPclkAssignDivider(PCLK_IOSS_CLOCK_SMARTIO_PCLK_POS_EN11, CY_SYSCLK_DIV_24_5_BIT, 0U);
`

### 9.2 The real reason the fabric was dead: a 198 Hz peripheral clock

With the design fixed and the firmware no longer re-initialising the peripheral
groups, the new `ft_sio_reg` diagnostics show the actual state:

`
sio: smartio ctl=0x800010d4 enabled=1 clk_src=16
sio: div24_5 gr1#0=0x00000701  clkctl sio=0x00000300 scb6=0x00000300 mclk=0x00000300
sio: assigned sio=768 scb6=768  peri clock 12500000 Hz
sio: smartio du=63 -> 63 (fabric clock STUCK)
smartio-i2s: ready, 48000 Hz, frames=1176574, words=4706296, dropped=0, timeouts=0, underruns=0, err=0
`

Two facts fall out of this:

* `INT24_DIV` is 505049 in the raw register, i.e. a divide by 505050 and a
  peripheral clock of **198 Hz**. That is the value of the board's original
  design (`intDivider 505050`), and it is written by the **other core**, which
  still runs the old generated configuration. A 198 Hz clock cannot shift SPI
  words, and it is far too slow for the Smart I/O fabric. The firmware now
  re-asserts the divider (INT24_DIV = 7, divide by 8, 12.5 MHz) when the audio
  path starts, which is why the SPI now streams with `dropped=0, timeouts=0`.
* `enabled=1`: the Smart I/O is enabled, the fabric clock is running. The data
  unit is still frozen because **the chip terminals carry no signal** - the
  fabric has nothing to count.

### 9.3 The chip terminals of port 11 cannot see the SCB6

The Device Configurator is authoritative about which signals may drive a chip
terminal, and it rejects every SCB6 SPI output:

| Net in design.modus | Generator result |
|---|---|
| `chip_out[0]` <- `scb[6].spi_clk[0]` | not supported |
| `chip_out[1]` <- `scb[6].spi_mosi[0]` | not supported |
| `chip_out[2]` <- `scb[6].spi_miso[0]` | not supported |
| `chip_out[3]` <- `scb[6].spi_select0[0]` | not supported |
| `chip_out[4]` <- `scb[6].spi_select1[0]` | not supported |
| `chip_out[3]` <- `tcpwm[0].group[1].cnt[6].line_compl[0]` | **accepted** (this is what the official BSP uses) |
| `chip_out[0..2,4]` <- `tcpwm[0].group[1].cnt[3..5,7].line_compl[0]` | accepted (counter has to be enabled) |

So the chip bus of Smart I/O port 11 on PSE84 is fed by the **TCPWM group 1
counters** only; the SCB6 SPI outputs are not on it.

The other way in - the I/O terminals - is closed as well: `io_in[N]` is only
accepted when the matching `ioMode[N]` is `INPUT`, and then `io_out[N]` is
hidden for the same channel, so one channel cannot observe a pad and drive a
pad at the same time. The crossing would need a second Smart I/O port.

### 9.4 The MCLK path works: P10.5 / CN5 pin 18

The MCLK pad was static as well, for two reasons that had nothing to do with the
clock tree:

* `Cy_TCPWM_Counter_Init()` only configures the counter itself. The output
  lines of a TCPWM counter are configured by the **PWM** API, so the
  `line_compl` output stayed unconfigured and the pad never toggled. The
  firmware now uses `Cy_TCPWM_PWM_Init()` with the configuration the Device
  Configurator generated for the MCLK timer (`CYBSP_MCLK_TIMER_config`).
* A TCPWM counter does not start by itself when the start trigger is disabled
  (as it is in this design). The board's own PWM driver calls
  `Cy_TCPWM_TriggerStart_Single()` after `Cy_TCPWM_PWM_Enable()`; the firmware
  does the same now.

After that, with the probe on CN5 pin 18:

`
sio: div24_5 gr1#0=0x00000701  clkctl sio=0x00000300 scb6=0x00000300 mclk=0x00000300
sio: assigned sio=768 scb6=768  peri clock 12500000 Hz  mclk 6250000 Hz
smartio-i2s: ready, 48000 Hz, frames=475135, words=1900540, dropped=0, timeouts=0, underruns=0, err=0
`

`
CH3: ones=100044/200000 changes=49999
MCLK: transitions up=24999 down=25000 (samples=200000)
MCLK: period median=8.00 samples min=7 max=9
MCLK: high time median=4.00 samples duty=50.0%
`

8 samples at 50 MS/s = **6.25 MHz, 50 % duty** on P10.5 / CN5 pin 18, and the
SPI keeps up (`dropped=0, timeouts=0`).

6.25 MHz is 128 x 48.828 kHz, not the 256 x Fs that most codecs ask for. The
bit clock is 3.125 MHz (12.5 MHz peripheral clock / 4), so the frame rate is
48.828 kHz and a matching master clock would be 12.5 MHz - the counter clock
itself. The TCPWM can only divide, and a 50 % duty needs twice the frequency,
so a codec accurate MCLK needs a peripheral clock of about 25 MHz for this
counter. Peripheral clock group 1 has no free divider for that (see 9.1), so
this is a separate item to solve.

### 9.5 Correction: the SCB6 *can* drive the Smart I/O chip terminals - and all four I2S signals now work

The earlier claim in 9.3 that "PSE84 does not route the SCB6 outputs to the
Smart I/O chip terminals" was **wrong**. Infineon's official
`mtb-example-psoc-edge-smartio-i2s` example (cloned into
`official-resources/examples/mtb-example-psoc-edge-smartio-i2s/`) uses the
exact same connections as our design:

* `chip_inout[0]` <- `scb[6].spi_clk[0]`
* `chip_inout[1]` <- `scb[6].spi_mosi[0]`
* `chip_inout[3]` <- `scb[6].spi_select0[0]`
* `io_out[1/3/5]` -> `ioss[0].port[11].pin[1/3/5].digital_out[0]`

Its Smart I/O personality (chipMode / ioMode / LUTs / DU) is identical to ours,
and the generated `cycfg_routing.h` / `cycfg_pins.h` / `CYBSP_SMART_IO_11_config`
are identical too. In the TRM, the "chip" terminals of the Smart I/O are the
peripheral side of the HSIOM (`chip_data`), so the SCB6 signals reach them
through the HSIOM setting of P11.0 / P11.1 / P11.3 (`P11_0_SCB6_SPI_CLK`,
`P11_1_SCB6_SPI_MOSI`, `P11_3_SCB6_SPI_SELECT0`). The generator only rejects
`chip_out[N]` because `chip_out` is a different port name on this device; the
port is `chip_inout[N]`.

The actual reason the fabric stayed dead was that **the HSIOM of P11.0, P11.1
and P11.3 was still 0 (GPIO) at runtime**. Reading `Cy_GPIO_GetHSIOM()` on the
board showed `P11.0=0 P11.1=0 P11.3=0 P11.5=0 P10.5=9` even though the
generated configuration selected the SCB6 functions (the other core / board
pin setup overrode them). Selecting the SCB6 function on those three pads when
the audio path starts brings the fabric up immediately.

With all four signals working, the 50 MS/s logic capture
(`DSView/captures/i2s_final2.raw`) shows:

| Signal | Pad | CN5 | Measured | Expected |
|---|---|---|---|---|
| BCLK (CH0) | P11.5 | 13 | 3.125 MHz, 50.0 % duty (period 16 samples) | 3.125 MHz |
| WS (CH1) | P11.3 | 11 | 48.828 kHz (period 1024 samples) | 48.828 kHz (3.125 MHz / 64) |
| SDO (CH2) | P11.1 | 7 | I2S 32 bit slots, left = ramp, right = 0 | ramp wave |
| MCLK (CH3) | P10.5 | 18 | 6.25 MHz, 50.0 % duty (period 8 samples) | 6.25 MHz (128 x Fs) |

Status registers at the same time:

`
sio: smartio ctl=0x800010d4 enabled=1 clk_src=16
sio: hsiom P11.0=18 P11.1=18 P11.3=18 P11.5=0 P10.5=9
smartio-i2s: ready, 48000 Hz, frames=... dropped=0, timeouts=0, underruns=0, err=0
`

(`smartio du=63 -> 63` is expected once the stream stops, because the DU is
clocked from the SCK edge.)

### 9.6 Exact 48 kHz frame clock and 256 x Fs MCLK

The 100 MHz root clock of peripheral clock group 1 cannot produce an exact
audio clock with a 5-bit fractional divider. As in the official example,
`design.modus` now sources **CLK_HF10 from PLL1 (`pll250m[1]`)**, which the
board already configures to **49.152 MHz** (no HF10 divider). The group-1
dividers were rebalanced so every other peripheral keeps working:

| Divider | Consumers | Divide | Frequency | Notes |
|---|---|---|---|---|
| `div_24_5[0]` | SCB6 + Smart I/O 11 | /4 | **12.288 MHz** | BCLK = 3.072 MHz, WS = 48.000 kHz |
| `div_8[2]` | TCPWM grp0 cnt3 (MCLK) | /2 | **24.576 MHz** | PWM /2 -> **MCLK = 12.288 MHz (256 x Fs)** |
| `div_8[3]` | TCPWM grp0 cnt1 (emUSB OS timer) | /1 | 49.152 MHz | USB tick ~2.03 ms (was 2 ms) |
| `div_8[0]`, `div_16[1]` | Debug UARTs (M33 + M55) | /43 | 1.14307 MHz | 114.3 kbaud (-0.77 %), both cores match |
| `div_16_5[0]` | BT UART | /53.34375 | 0.92138 MHz | -0.03 % |
| `div_16[0]`, `div_8[1]` | I2C0 / SPI9 + SCB7 | /5 | 9.8304 MHz | HAL adapts SCL / SCLK |
| `div_16[2]` | General purpose timer (cnt0) | /4915 | 10.0004 kHz | |
| `div_16[3]` | LED / PWM counters | /123 | 399.6 kHz | |
| `div_16_5[1]`, `div_8[4]` | SmartIO PWM / CANFD (unused) | /2458, /3 | 20.0 kHz, 16.384 MHz | |

**Important flashing note:** M55 and M33 are programmed as **two separate
images** (`tools/freather/flash-feathertalk.ps1`). Programming only
`FeatherTalk_M55/rtthread.hex` leaves the old CM33 image in flash, which
re-configures CLK_HF10 back to 100 MHz on boot. After changing
`design.modus`, rebuild **both** `FeatherTalk_M33` and `FeatherTalk_M55` and
flash both (`flash-feathertalk.ps1`, or `flash-demo.ps1` with
`FeatherTalk_M33\build\rtthread.hex` after the M55 image).

Verified on the board (`DSView/captures/i2s_48k3.raw`, 50 MS/s):

`
sio: hfclk=49152000 Hz  HF10 mux=1 div=0 sel_reg=0x80000001
BCLK: period median=16.00 samples  duty=50.0%   -> 3.072 MHz
WS  : period median=1042.00 samples (47984.6 Hz) -> 48.000 kHz (1041.67 samples ideal)
MCLK: period median=4.00  samples  duty=50.0%   -> 12.288 MHz (256 x Fs)
`

The 115200 debug console, the CM33<->CM55 IPC (`err=0`) and USB audio
(`UAC-PCM out rms 57.3%`) all continue to work.

### 9.7 I2S slot timing check

With a 48 kHz stereo test stream, the 50 MS/s capture confirms standard
Philips I2S timing: WS changes on the BCLK falling edge, and SDO is stable
80 ns (half a bit clock) before the BCLK rising edge where a slave codec
samples it. The 16-bit sample occupies the upper half of each 32-bit slot.

## 10. End-to-end UAC -> Smart I/O I2S playback on an external codec (verified)

Status: **working**. Music played on the PC through the board's UAC2 device is
audible on headphones connected to an external I2S codec wired to CN5.

### 10.1 Default configuration and switching outputs

With `FEATHERTALK_USING_SMARTIO_I2S` enabled (`rtconfig.h`):

* the local audio output defaults to the **onboard codec (`sound0`, ES8388 +
  MD8002 speaker)** (`s_output_device` and the UI preference defaults both
  select `FT_AUDIO_OUTPUT_ONBOARD`);
* the USB device stack **autostarts as a UAC2 audio device**
  (`ft_usb_uac_autostart` in `feathertalk_usb.c`), so PC audio plays through
  the onboard speaker by default;
* to route UAC audio to the external codec on CN5, tap **SoC I2S** in the
  Media playback output row (or run `feather_audio_output sound2` in the
  shell). The selection is persisted in the UI preference store
  (`ft_preferences_sync_audio_output_device`) and survives reboot; tap
  **Speaker** (or `feather_audio_output sound0`) to switch back;
* switching outputs while the UAC worker owns the output device returns
  busy - pause/stop playback before switching.

### 10.2 External codec wiring (CN5 40-pin header)

Wire by **physical pin number** (the board's silkscreen GPIO numbers do not
match the nets). CN5 I/O is 3.3 V via the TXS0108E level shifter:

| Signal | CN5 pin | SoC pad | Level / rate | Codec pin |
|---|---:|---|---|---|
| BCLK | **13** | P11.5 | 3.072 MHz | BCK / SCLK |
| WS (LRCK) | **11** | P11.3 | 48.000 kHz | LRCK / WS |
| SDO (data) | **7** | P11.1 | 32-bit slots, 16-bit MSB-aligned | DIN / SD |
| MCLK | **18** | P10.5 | **12.288 MHz (256 x Fs)** | MCLK / SCKI |
| GND | 6 / 9 / 14 / 20 | - | 0 V | GND |
| 3.3 V (optional) | 1 / 17 | - | 3.3 V | VCC / 3V3 |

The codec must be an **I2S slave** with **32-bit slots** and 256 x Fs MCLK.
Keep jumpers short (TXS0108E drive is weak); series 22-33 ohm resistors near
the codec are recommended on MCLK/BCLK. Note that CN5 pin 38 is the same pad
as pin 18 (P10.5).

### 10.3 Verified runtime state

`
local output: sound2 (onboard=sound0, fpga=sound1, smartio=sound2)
USB role=device function=audio active=1 connected=1 configured=1 error=0
smartio-i2s: ready, 48000 Hz, frames=955390, words=3821560,
             dropped=0, timeouts=0, underruns=0, err=0
sio: hfclk=49152000 Hz  HF10 mux=1 div=0 sel_reg=0x80000001
sio: assigned sio=768 scb6=768  peri clock 12288000 Hz  mclk 12288000 Hz
`

### 10.4 Rebuild / reflash checklist

1. Regenerate configuration if `design.modus` changed:
   `tools/device-configurator/generate-config.ps1` (needs ModusToolbox 3.9
   tools + `official-resources/sdk/device-db` + DSL 1.6.0.1310).
2. Rebuild **both** cores (`FeatherTalk_M33` and `FeatherTalk_M55`) - they
   share the same `GeneratedSource`.
3. Flash **both** images with `tools/freather/flash-feathertalk.ps1` (or run
   `flash-demo.ps1` for `FeatherTalk_M55\rtthread.hex` followed by
   `flash-demo.ps1 -Project FeatherTalk_M33` with
   `FeatherTalk_M33\build\rtthread.hex`). Flashing only the M55 image leaves
   the old CM33 clock setup in flash.

### 10.5 What is still open

1. **44.1 kHz family rates.** Would need a second audio PLL setting
   (e.g. 45.1584 MHz on a spare PLL) or runtime PLL reconfiguration.
2. **USB OS timer rate.** On the 49.152 MHz root the emUSB timer tick is
   ~2.03 ms instead of 2.00 ms (harmless for USB; can be made exact by
   adjusting the timer period if `usbCounter` exposes it).



