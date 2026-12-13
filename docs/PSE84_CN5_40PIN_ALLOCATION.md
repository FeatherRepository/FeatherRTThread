# CN5 40-pin RPi header - final signal allocation

Source: `docs/board/PSOC-Edge-E84/PSoc_Edge_Basic_Schematic.pdf`, sheet 6
("Connector"), cross-checked against sheet 8 (level shifters) and the SoC pin
table in `docs/board/PSOC-Edge-E84/Edgi-Talk_原理图分析.md`.

**CN5 is a standard Raspberry Pi 40-pin header footprint, but the silkscreen
labels on it are the board's own numbering and do NOT match the net that is
actually routed to that pin.** For example pin 7 is silkscreened `GPIO7` but
carries `RPI_GPIO_11`. Always wire by the **physical pin number**, never by the
GPIO name printed next to it.

## Pin map

| Pin | Silkscreen | Net | SoC source | Function |
|---:|---|---|---|---|
| 1 | 3.3V_1 | VDD/VDDIO_3V3 | - | 3.3 V |
| 2 | 5V_1 | VCC_5V | - | 5 V |
| 3 | SDA1 | RPI_SDA/SPI1_MOSI | P8.0/P8.1 I2C | RPi I2C SDA, also AHT20 |
| 4 | 5V_2 | VCC_5V | - | 5 V |
| 5 | SCL1 | RPI_SCL/SPI1_CLK | P8.0/P8.1 I2C | RPi I2C SCL |
| 6 | GND_4 | GND | - | ground |
| **7** | **GPIO7** | **RPI_GPIO_11** | **P11.1** | **SoC SPI-to-I2S data (TX_SDO)** |
| 8 | TXD | RPI_UART_TX | P17.1 | RPi UART TX |
| 9 | GND_1 | GND | - | ground |
| **11** | **GPIO0** | **RPI_GPIO_10** | **P11.3** | **SoC SPI-to-I2S word select (TX_WS)** |
| 10 | RXD | RPI_UART_RX | P17.0 | RPi UART RX |
| 12 | GPIO1 | RPI_GPIO_16 | P8.2 | general GPIO / touch I2C |
| **13** | **GPIO2** | **RPI_GPIO_9** | **P11.5** | **SoC SPI-to-I2S bit clock (TX_BCLK)** |
| 14 | GND_5 | GND | - | ground |
| 15 | GPIO3 | RPI_GPIO_8 | P11.7 | general GPIO (was MCLK, see below) |
| 16 | GPIO4 | RPI_GPIO_14 | P14.6 | general GPIO |
| 17 | 3.3V_2 | VDD/VDDIO_3V3 | - | 3.3 V |
| **18** | **GPIO5** | **RPI_GPIO_13** | **P10.5** | **SoC SPI-to-I2S master clock (MCLK)** |
| 19 | MOSI | RPI_SPI_MOSI | P15.1 (SPI9) | SPI9 MOSI - **free now**, the FPGA bridge is disabled |
| 20 | GND_6 | GND | - | ground |
| 21 | MISO | RPI_SPI_MISO | P15.2 (SPI9) | SPI9 MISO - free now |
| 22 | GPIO6 | RPI_GPIO_12 | P10.7 | general GPIO |
| 23 | SCLK | RPI_SPI_CLK | P15.0 (SPI9) | SPI9 SCLK - free now |
| 24 | CE0 | RPI_SPI_SS0 | P15.3 (SPI9) | SPI9 SS0 - free now |
| 25 | GND_2 | GND | - | ground |
| 26 | CE1 | RPI_SPI_SS1 | P15.3 (SPI9) | SPI9 SS1 - free now |
| 27 | SDA0 | TP_SDA | P13.2 (I2C7) | touch panel I2C SDA |
| 28 | SCL0 | TP_SCL | P13.1 (I2C7) | touch panel I2C SCL |
| 29 | GPIO21 | RPI_GPIO_3 | P13.4 | general GPIO |
| 30 | GND_7 | GND | - | ground |
| 31 | GPIO22 | RPI_GPIO_18 | P21.4 | general GPIO |
| 32 | GPIO26 | RPI_GPIO_19 | P0.0 | general GPIO |
| 33 | GPIO23 | RPI_GPIO_1 | P13.6 | general GPIO |
| 34 | GND_8 | GND | - | ground |
| 35 | GPIO24 | RPI_GPIO_0 | P13.7 | general GPIO |
| 36 | GPIO27 | RPI_GPIO_6 | P13.1 | general GPIO |
| 37 | GPIO25 | RPI_GPIO_16 | P8.2 | general GPIO / touch I2C |
| 38 | GPIO28 | RPI_GPIO_5 | P10.5 | general GPIO (same pad as pin 18) |
| 39 | GND_3 | GND | - | ground |
| 40 | GPIO29 | RPI_GPIO_4 | P13.5 | general GPIO |

> **MCLK moved from pin 15 to pin 18.** P11.7 (pin 15) can only carry
> `TCPWM0_LINE_COMPL0`, i.e. the complementary line of TCPWM group 0 counter
> 0 - and counter 0 is the board's general purpose timer. The Device
> Configurator rejects any other counter on that pad. CN5 pin 18 (P10.5) has
> the pad function `TCPWM0_LINE_COMPL3`, and TCPWM group 0 counter 3 is unused,
> so the MCLK counter moved there.

## The two audio outputs of the product

| Output | Path | SoC pins | CN5 pins |
|---|---|---|---|
| `sound0` - SoC I2S | TDM0 -> on-board ES8388 -> MD8002 -> speaker | P21.1 (SD), P21.2 (SCK), P21.3 (MCK), P12.3 (LRCK) | not on CN5 (on-board codec) |
| `sound2` - SoC SPI-to-I2S | SCB6 SPI + port 11 Smart I/O | P11.1 (SDO), P11.3 (WS), P11.5 (BCLK), **P10.5 (MCLK)** | **7, 11, 13, 18** |

`sound1` (the external SPI-to-I2S FPGA bridge) is currently **not built**: the
FPGA bridge driver is compiled out with `FEATHERTALK_USING_FPGA_AUDIO_BRIDGE`
in `projects/FeatherTalk_M55/rtconfig.h`, so the product only has the two SoC
based outputs above. With the bridge gone, CN5 pins 19/21/23/24/26 (SPI9
MOSI/MISO/CLK/SS0/SS1) are free for another peripheral.

## Jumper wiring for an external codec on `sound2`

| SoC signal | CN5 pin | To the codec |
|---|---:|---|
| TX_SDO (data) | 7 | DIN / SD |
| TX_WS (word select) | 11 | LRCK / WS |
| TX_BCLK (bit clock) | 13 | BCK |
| MCLK | 18 | SCK |
| GND | 6, 9, 14, 20, 25, 30, 34 or 39 | GND |
| (optional) 3.3 V | 1 or 17 | codec analog/digital supply |

All CN5 signals are 3.3 V: the SoC's 1.8 V side goes through U4, a TXS0108E
auto-direction level shifter. That shifter has a weak drive, so keep the
jumpers short and add 22-33 ohm in series at the codec end, especially on the
12.288 MHz MCLK line.

The codec has to be an **I2S slave** (the SoC produces BCLK, WS and MCLK) and
should be configured for **32 bit I2S slots**; the 16 bit sample is placed in
the upper half of the slot.

## Other connectors on the same sheet

* `CN8` (PMOD2): pin 1 RPI_SPI_SS0, 2 RPI_SPI_MOSI, 3 RPI_SPI_MISO, 4
  RPI_SPI_CLK, 7/8 RPI_GPIO_0 / RPI_GPIO_1, 11 RPI_SPI_SS1
* `CN9` (PMOD1): pin 1 GPIO_17, 2 RPI_SCL/SPI1_CLK, 3 RPI_SDA/SPI1_MOSI, 4
  RPI_GPIO_18, 7/8 RPI_GPIO_5 / RPI_GPIO_6, 9 RPI_GPIO_19, 11 RPI_GPIO_8
* `CN6` / `CN7`: PDM, AMIC, display control and the debug UART
