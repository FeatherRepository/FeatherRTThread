# Device Configurator changes for the SoC-native SPI-to-I2S route (`sound2`)

The firmware side of the Smart I/O I2S route is implemented and built
(`FEATHERTALK_USING_SMARTIO_I2S`, `sound2`). Two parts of it are **design-time
connections** that the Device Configurator owns, and this file lists exactly
what has to be applied and verified in the GUI.

The design file is
`projects/libs/TARGET_APP_KIT_PSE84_EVAL_EPC2/config/design.modus`.

> **Status: the change is already applied to `design.modus`.** The blocks below
> were inserted into
> `projects/libs/TARGET_APP_KIT_PSE84_EVAL_EPC2/config/design.modus`, using the
> reference values of Infineon's own `mtb-example-psoc-edge-smartio-i2s` for the
> same KIT_PSE84_EVAL_EPC2 board (Appendix A).
>
> The generated code could not be regenerated on this machine: the code
> generator needs the private ModusToolbox tool `hardware-config-server`, and
> the Device Configurator GUI cannot even open the design without the
> ModusToolbox base tools directory ("Could not find the base tools
> directory"). Until somebody regenerates `GeneratedSource/` with a full
> ModusToolbox installation, the firmware performs the parts the generator
> would have produced: the peripheral clocks of SCB6, the Smart I/O and the
> MCLK counter, the drive modes of P11.1/P11.3/P11.5 and the HSIOM source of
> the MCLK pad. See `docs/FeatherTalk_ONBOARD_VERIFY.md` section 5.
>
> **Correction (measured with a logic analyser):** the firmware cannot make
> up for the missing chip terminal routing. The port 11 Smart I/O block has
> no register that selects the source of its chip terminals
> (`SMARTIO_PRT_Type` in `cyip_smartio.h`), so the SCB6 -> chip0/1/3 mapping
> only exists in the device configuration. Until `GeneratedSource/` is
> regenerated, the `sound2` pins stay static and the output does not work.
> See `docs/FeatherTalk_ONBOARD_VERIFY.md` section 7.

## Why the changes are needed

Smart I/O is a per-port fabric. The instance on port 11 has eight *chip
terminals* that observe peripheral signals, and eight *I/O terminals* that
drive pins. The I2S data path needs both directions wired:

```
SCB6 (SPI master, serializer)
   SCLK ──┐
   MOSI ──┼──► port 11 Smart I/O chip terminals ──► LUT/DU ──► port 11 I/O terminals
   SS   ──┘                                                      │
                                                                 ├─► P11.1  TX_SDO
                                                                 ├─► P11.3  TX_WS
                                                                 ├─► P11.5  TX_BCLK
TCPWM0 group0 counter2 ──► line_compl ────────────────────────────┴─► P11.7  MCLK
```

The SCB must reach the Smart I/O chip terminals **without occupying any GPIO**,
exactly as in Infineon's `mtb-example-psoc-edge-smartio-i2s` for
`KIT_PSE84_EVAL_EPC2`.

## Change 1: enable the port 11 Smart I/O instance

The design currently contains only an empty placeholder block
`ioss[0].port[11].smartio[0]` with the alias `CYBSP_SMART_IO_11`. There is no
`smartio` personality and no net attached to the chip or I/O terminals.

In the Device Configurator:

1. Open the **Peripherals** tab.
2. Add a **Smart I/O** instance on **port 11** (`ioss[0].port[11].smartio[0]`).
   Set the instance alias to `CYBSP_SMART_IO_11`.
3. Configure the routing so that:
   - chip terminal 0 = `SCB6.spi_clk`
   - chip terminal 1 = `SCB6.spi_mosi`
   - chip terminal 3 = `SCB6.spi_select0`
   - I/O terminal 1 → P11.1 (TX_SDO)
   - I/O terminal 3 → P11.3 (TX_WS)
   - I/O terminal 5 → P11.5 (TX_BCLK)
4. Leave chip terminal 2 and I/O terminals 2/4/6/7 in bypass.

The firmware supplies the LUT and Data Unit settings itself
(`feathertalk_smartio_i2s.c`), so the clock source should be set to the
**peripheral clock divider (Active)** to match `CY_SMARTIO_CLK_DIVACT`.

## Change 2: configure SCB6 as the I2S serializer

`SCB6` is currently `UNUSED_SCB_4` in the design, so it is free.

In the Device Configurator:

1. Enable **Serial Communication Block (SCB) 6** and set its type to **SPI**.
2. Configure it as a master with these settings:

| Parameter | Value |
|---|---|
| Mode / Sub mode | Master / Motorola |
| SCLK mode | CPHA 0, CPOL 1 |
| Oversample | 4 |
| TX/RX data width | 16 bit |
| Bit order | MSB first |
| Data rate | 1024 kbit/s (16 kHz frame rate) |

3. Do **not** assign SCB6 to any GPIO pins. Its SCLK/MOSI/SS must go to the
   port 11 Smart I/O chip terminals only.

The firmware re-initializes SCB6 with the same parameters at run time and
adjusts the clock per sample rate, so the configured data rate mainly has to
match the 16 kHz default.

## Change 3: drive MCLK from a TCPWM counter

MCLK is not produced by Smart I/O. In the official example it comes from
`tcpwm[0].group[0].cnt[0].line_compl[0]` and lands on P11.7.

On this board `tcpwm[0].group[0].cnt[0]` is already the general purpose timer
(`CYBSP_GENERAL_PURPOSE_TIMER`) and `cnt[1]` is the USB OS timer, so the
firmware uses **group 0 counter 2**:

| Parameter | Value |
|---|---|
| Counter | `tcpwm[0].group[0].cnt[2]` |
| Mode | Compare, continuous |
| Output | `line_compl[0]` → P11.7 |

Set the compare value so the counter runs at 256 × the frame rate
(4.096 MHz for 16 kHz). The firmware programs the period at run time for the
selected sample rate.

## Pins involved

| Signal | SoC pin | Board role | Availability |
|---|---|---|---|
| TX_SDO | P11.1 | GPIO_11 | Free, level shifted to 3.3 V on U4, present on the CN5 RPi header |
| TX_WS | P11.3 | GPIO_10 | Free. Currently aliased `CYBSP_SMART_IO_OUTPUT`, which the new Smart I/O instance replaces |
| TX_BCLK | P11.5 | GPIO_9 | Free, on the CN5 RPi header |
| MCLK | P11.7 | GPIO_8 | Free, on the CN5 RPi header |

P11.0/P11.2/P11.4/P11.6 carry the WiFi/BT control signals and are **not**
touched by this route.

## Verification after regeneration

1. Rebuild: `tools/freather/build-demo.ps1 -Project FeatherTalk_M55`.
2. Check the generated `cycfg_peripherals.c` contains a `CYBSP_SMART_IO_11_config`
   struct with the LUT/DU settings, and that `cycfg_pins.c` initialises P11.1,
   P11.3, P11.5 and P11.7 with the right HSIOM for the Smart I/O and TCPWM
   outputs.
3. On the board: `ft_smartio_i2s` must report `ready`, and `feather_audio_status`
   must list `sound2` as a selectable output.

## Hardware wiring (40-pin RPi header, jumper wires)

The I2S signals leave the SoC on port 11 and the baseboard carries them to
the **CN5 40-pin RPi header** through U4 (TXS0108E, 1.8 V -> 3.3 V).

| Signal | SoC pin | Board net | Direction | Value at 48 kHz |
|---|---|---|---|---|
| TX_SDO | P11.1 | GPIO_11 | SoC -> codec | I2S data, 3.072 Mbit/s |
| TX_WS | P11.3 | GPIO_10 | SoC -> codec | 48 kHz word select |
| TX_BCLK | P11.5 | GPIO_9 | SoC -> codec | 3.072 MHz bit clock |
| MCLK | P11.7 | GPIO_8 | SoC -> codec | 12.288 MHz (256 x Fs) |

| CN5 physical pin | Signal to the codec |
|---|---|
| 7 | TX_SDO -> DIN / SD |
| 11 | TX_WS -> LRCK / WS |
| 13 | TX_BCLK -> BCK |
| 15 | MCLK -> SCK |
| 6, 9, 14, 20, 25, 30, 34 or 39 | common ground |

The full CN5 map is in `docs/PSE84_CN5_40PIN_ALLOCATION.md`. Note that the
silkscreen GPIO names on CN5 do not match the net that is routed to the pin
(pin 7 is silkscreened `GPIO7` but carries `RPI_GPIO_11`), so wire by the
**physical pin number**. These four pins do not collide with SPI9 (19/21/23/24)
or with the touch panel I2C (27/28).

**Level caveat.** U4 is a TXS0108E, an auto-direction shifter with a weak
drive. BCLK (3.072 MHz), WS (48 kHz) and the data line are comfortable;
**MCLK at 12.288 MHz is the one to watch**. Keep the jumper short, add a
22-33 ohm series resistor at the codec end, and prefer a codec that can run
from BCLK or that tolerates a slower MCLK edge.

## Codec configuration

* The codec has to be an **I2S slave**; the SoC is the master and produces
  BCLK, WS and MCLK.
* Data format: **standard I2S**, MSB first, **32 bit channel slots**. The
  16 bit sample is placed in the upper half of the slot, so a codec in
  "32 bit I2S" mode receives the original full scale value.
* MCLK should be 256 x Fs (12.288 MHz at 48 kHz). Codecs that accept 128 x or
  64 x Fs work as well.
* The codec control bus (I2C) is independent of the audio data path. The
  on-board ES8388 is controlled by the 1.8 V I2C on P8.0/P8.1; an external
  codec needs its own I2C - CN5 pins 3/5 (RPI_SDA/RPI_SCL) are a free 3.3 V
  I2C bus.

## Checking the route without a codec

A logic analyser on CN5 is enough:

* BCLK must be 3.072 MHz,
* WS must toggle every 32 BCLK (48 kHz),
* the data must change one BCLK after the WS edge, with the left channel in
  the first 32 bit slot and the right channel in the second one.

To close the loop with the on-board ES8388 instead of an external codec,
remove R1~R4 on the baseboard and bridge the ES8388 I2S inputs (DSDIN, SCLK,
MCLK, LRCK) to the **1.8 V side** of U4 (the P11.x nets). Do not connect the
3.3 V CN5 signals to the ES8388 directly: its digital input supply is
Audio_VDD_1V8.
The board's on-board ES8388 stays connected to TDM0 (`sound0`) and is untouched
by this route. The Smart I/O route is a parallel output, so `sound0`, `sound1`
(external DAC over the FPGA SPI bridge) and `sound2` can each be selected at
run time.

## Appendix A: reference XML from the official example

Taken verbatim from the Infineon example mtb-example-psoc-edge-smartio-i2s,
file templates/TARGET_KIT_PSE84_EVAL_EPC2/config/design.modus, which targets the
same board as this repository. Use it as ground truth when the Device
Configurator asks for values.

### A.1 Smart I/O personality on port 11

```xml
                <Personality template="smartio" version="4.0" instance="H_8WdIVWBZE">
                    <Block location="ioss[0].port[11].smartio[0]" locked="true">
                        <Aliases>
                            <Alias value="CYBSP_SMART_IO_11"/>
                        </Aliases>
                    </Block>
                    <Parameters>
                        <Param id="chipMode0" value="CY_SMARTIO_ASYNC_INPUT"/>
                        <Param id="chipMode1" value="CY_SMARTIO_ASYNC_INPUT"/>
                        <Param id="chipMode2" value="CY_SMARTIO_BYPASS"/>
                        <Param id="chipMode3" value="CY_SMARTIO_ASYNC_INPUT"/>
                        <Param id="chipMode4" value="CY_SMARTIO_BYPASS"/>
                        <Param id="chipMode5" value="CY_SMARTIO_NONE"/>
                        <Param id="chipMode6" value="CY_SMARTIO_BYPASS"/>
                        <Param id="chipMode7" value="CY_SMARTIO_BYPASS"/>
                        <Param id="clkSrc" value="CY_SMARTIO_CLK_DIVACT"/>
                        <Param id="duData0" value="CY_SMARTIO_DUDATA_ZERO"/>
                        <Param id="duData1" value="CY_SMARTIO_DUDATA_DATAREG"/>
                        <Param id="duDataReg" value="63"/>
                        <Param id="duEn" value="true"/>
                        <Param id="duOpcode" value="CY_SMARTIO_DUOPC_INCR_WRAP"/>
                        <Param id="duSize" value="CY_SMARTIO_DUSIZE_8"/>
                        <Param id="duTr0" value="CY_SMARTIO_DUTR_LUT2_OUT"/>
                        <Param id="duTr1" value="CY_SMARTIO_DUTR_LUT0_OUT"/>
                        <Param id="duTr2" value="CY_SMARTIO_DUTR_DU_OUT"/>
                        <Param id="hldOvr" value="false"/>
                        <Param id="inFlash" value="true"/>
                        <Param id="ioMode0" value="CY_SMARTIO_NONE"/>
                        <Param id="ioMode1" value="CY_SMARTIO_OUTPUT"/>
                        <Param id="ioMode2" value="CY_SMARTIO_BYPASS"/>
                        <Param id="ioMode3" value="CY_SMARTIO_OUTPUT"/>
                        <Param id="ioMode4" value="CY_SMARTIO_BYPASS"/>
                        <Param id="ioMode5" value="CY_SMARTIO_OUTPUT"/>
                        <Param id="ioMode6" value="CY_SMARTIO_BYPASS"/>
                        <Param id="ioMode7" value="CY_SMARTIO_BYPASS"/>
                        <Param id="lut0Map" value="128"/>
                        <Param id="lut0Notes" value=""/>
                        <Param id="lut0Opcode" value="CY_SMARTIO_LUTOPC_GATED_OUT"/>
                        <Param id="lut0Tr0" value="CY_SMARTIO_LUTTR_CHIP0"/>
                        <Param id="lut0Tr1" value="CY_SMARTIO_LUTTR_CHIP0"/>
                        <Param id="lut0Tr2" value="CY_SMARTIO_LUTTR_CHIP0"/>
                        <Param id="lut1Map" value="128"/>
                        <Param id="lut1Notes" value=""/>
                        <Param id="lut1Opcode" value="CY_SMARTIO_LUTOPC_COMB"/>
                        <Param id="lut1Tr0" value="CY_SMARTIO_LUTTR_CHIP1"/>
                        <Param id="lut1Tr1" value="CY_SMARTIO_LUTTR_CHIP1"/>
                        <Param id="lut1Tr2" value="CY_SMARTIO_LUTTR_CHIP1"/>
                        <Param id="lut2Map" value="128"/>
                        <Param id="lut2Notes" value=""/>
                        <Param id="lut2Opcode" value="CY_SMARTIO_LUTOPC_COMB"/>
                        <Param id="lut2Tr0" value="CY_SMARTIO_LUTTR_CHIP3"/>
                        <Param id="lut2Tr1" value="CY_SMARTIO_LUTTR_CHIP3"/>
                        <Param id="lut2Tr2" value="CY_SMARTIO_LUTTR_CHIP3"/>
                        <Param id="lut3Map" value="90"/>
                        <Param id="lut3Notes" value=""/>
                        <Param id="lut3Opcode" value="CY_SMARTIO_LUTOPC_GATED_OUT"/>
                        <Param id="lut3Tr0" value="CY_SMARTIO_LUTTR_DU_OUT"/>
                        <Param id="lut3Tr1" value="CY_SMARTIO_LUTTR_LUT3_OUT"/>
                        <Param id="lut3Tr2" value="CY_SMARTIO_LUTTR_LUT3_OUT"/>
                        <Param id="lut4Map" value="0"/>
                        <Param id="lut4Notes" value=""/>
                        <Param id="lut4Opcode" value="CY_SMARTIO_LUTOPC_COMB"/>
                        <Param id="lut4Tr0" value="CY_SMARTIO_LUTTR_INVALID"/>
                        <Param id="lut4Tr1" value="CY_SMARTIO_LUTTR_INVALID"/>
                        <Param id="lut4Tr2" value="CY_SMARTIO_LUTTR_INVALID"/>
                        <Param id="lut5Map" value="192"/>
                        <Param id="lut5Notes" value=""/>
                        <Param id="lut5Opcode" value="CY_SMARTIO_LUTOPC_COMB"/>
                        <Param id="lut5Tr0" value="CY_SMARTIO_LUTTR_LUT5_OUT"/>
                        <Param id="lut5Tr1" value="CY_SMARTIO_LUTTR_LUT0_OUT"/>
                        <Param id="lut5Tr2" value="CY_SMARTIO_LUTTR_LUT0_OUT"/>
                        <Param id="lut6Map" value="0"/>
                        <Param id="lut6Notes" value=""/>
                        <Param id="lut6Opcode" value="CY_SMARTIO_LUTOPC_COMB"/>
                        <Param id="lut6Tr0" value="CY_SMARTIO_LUTTR_INVALID"/>
                        <Param id="lut6Tr1" value="CY_SMARTIO_LUTTR_INVALID"/>
                        <Param id="lut6Tr2" value="CY_SMARTIO_LUTTR_INVALID"/>
                        <Param id="lut7Map" value="0"/>
                        <Param id="lut7Notes" value=""/>
                        <Param id="lut7Opcode" value="CY_SMARTIO_LUTOPC_COMB"/>
                        <Param id="lut7Tr0" value="CY_SMARTIO_LUTTR_INVALID"/>
                        <Param id="lut7Tr1" value="CY_SMARTIO_LUTTR_INVALID"/>
                        <Param id="lut7Tr2" value="CY_SMARTIO_LUTTR_INVALID"/>
                        <Param id="lutEn0" value="true"/>
                        <Param id="lutEn1" value="true"/>
                        <Param id="lutEn2" value="true"/>
                        <Param id="lutEn3" value="true"/>
                        <Param id="lutEn4" value="false"/>
                        <Param id="lutEn5" value="true"/>
                        <Param id="lutEn6" value="false"/>
                        <Param id="lutEn7" value="false"/>
                    </Parameters>
                </Personality>
```

### A.2 SCB6 as the I2S serializer

```xml
                <Personality template="spi" version="3.0" instance="8iOzcbEhBQI">
                    <Block location="scb[6]" locked="true">
                        <Aliases>
                            <Alias value="SPI_I2S"/>
                        </Aliases>
                    </Block>
                    <Parameters>
                        <Param id="ApiMode" value="HIGH_LEVEL"/>
                        <Param id="BitsOrder" value="MSB_FIRST"/>
                        <Param id="DataRate" value="1024"/>
                        <Param id="DeassertSelectLine" value="false"/>
                        <Param id="DropOnParityError" value="false"/>
                        <Param id="EnableFreeRunSclk" value="false"/>
                        <Param id="EnableInputFilter" value="false"/>
                        <Param id="EnableLateMisoSample" value="true"/>
                        <Param id="EnableWakeup" value="false"/>
                        <Param id="HoldDelay" value="false"/>
                        <Param id="InterdataframeDelay" value="false"/>
                        <Param id="IntrMasterSpiDone" value="false"/>
                        <Param id="IntrRxFull" value="false"/>
                        <Param id="IntrRxNotEmpty" value="false"/>
                        <Param id="IntrRxOverflow" value="false"/>
                        <Param id="IntrRxTrigger" value="false"/>
                        <Param id="IntrRxUnderflow" value="false"/>
                        <Param id="IntrSlaveBusError" value="false"/>
                        <Param id="IntrTxEmpty" value="false"/>
                        <Param id="IntrTxNotFull" value="false"/>
                        <Param id="IntrTxOverflow" value="false"/>
                        <Param id="IntrTxTrigger" value="false"/>
                        <Param id="IntrTxUnderflow" value="false"/>
                        <Param id="ModeUser" value="CY_SCB_SPI_MASTER"/>
                        <Param id="OvsFactor" value="4"/>
                        <Param id="Parity" value="CY_SCB_SPI_PARITY_NONE"/>
                        <Param id="RxDataWidth" value="16"/>
                        <Param id="RxTriggerLevel" value="31"/>
                        <Param id="SclkModeUser" value="CY_SCB_SPI_CPHA0_CPOL1"/>
                        <Param id="SetupDelay" value="false"/>
                        <Param id="Ss0Polarity" value="CY_SCB_SPI_ACTIVE_LOW"/>
                        <Param id="Ss1Polarity" value="CY_SCB_SPI_ACTIVE_LOW"/>
                        <Param id="Ss2Polarity" value="CY_SCB_SPI_ACTIVE_LOW"/>
                        <Param id="Ss3Polarity" value="CY_SCB_SPI_ACTIVE_LOW"/>
                        <Param id="SubModeUser" value="CY_SCB_SPI_MOTOROLA"/>
                        <Param id="T_DSO_INTERNAL" value="20"/>
                        <Param id="TxDataWidth" value="16"/>
                        <Param id="TxTriggerLevel" value="31"/>
                        <Param id="inFlash" value="true"/>
                    </Parameters>
                </Personality>
```

### A.3 Nets

```xml
                    <Port name="ioss[0].port[11].pin[1].digital_out[0]"/>
                    <Port name="ioss[0].port[11].smartio[0].io_out[1]"/>
                </Net>
                <Net>
                    <Port name="ioss[0].port[11].pin[3].digital_out[0]"/>
                    <Port name="ioss[0].port[11].smartio[0].io_out[3]"/>
                </Net>
                <Net>
                    <Port name="ioss[0].port[11].pin[5].digital_out[0]"/>
                    <Port name="ioss[0].port[11].smartio[0].io_out[5]"/>
                </Net>
                <Net>
                    <Port name="ioss[0].port[11].pin[7].digital_out[0]"/>
                    <Port name="tcpwm[0].group[0].cnt[0].line_compl[0]"/>
                </Net>
                <Net>
                    <Port name="ioss[0].port[11].smartio[0].chip_inout[0]"/>
                    <Port name="scb[6].spi_clk[0]"/>
                </Net>
                <Net>
                    <Port name="ioss[0].port[11].smartio[0].chip_inout[1]"/>
                    <Port name="scb[6].spi_mosi[0]"/>
                </Net>
                <Net>
                    <Port name="ioss[0].port[11].smartio[0].chip_inout[3]"/>
                    <Port name="scb[6].spi_select0[0]"/>
                </Net>
```

Difference to this board: the official example drives MCLK from
tcpwm[0].group[0].cnt[0], because counter 0 is free in that design. On
KIT_PSE84_EVAL_EPC2 in this repository counter 0 is the general purpose
timer and counter 1 is the USB OS timer, so the MCLK counter has to be
group 0 counter 2 and its line_compl[0] output goes to P11.7.
