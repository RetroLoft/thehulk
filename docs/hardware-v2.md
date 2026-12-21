# TheHulk hardware v2

KiCad project: `hardware/dev-v2/`. Production files (JLCPCB): `hardware/dev-v2/production/`.

## Overview

- **ESP32-S3-DevKitC-1 (N16R8)** on headers: WiFi, web server, SD card, buttons, display,
  loads the FPGA.
- **Lattice iCE40UP5K-SG48** FPGA: Atari ST cartridge port emulation. The 128 KB cartridge
  space (/ROM4 0xFA0000, /ROM3 0xFB0000) lives in the four SPRAM blocks.
- **Level shifters** between the 5 V cartridge port and the 3.3 V FPGA:
  U8 (SN74LVC16T245) address bus + /UDS, Atari → FPGA, always enabled;
  U9 (SN74LVC16T245) data bus, FPGA → Atari, enabled by /ROM3 or /ROM4 (U5);
  U10 (74LVC2T45) /ROM3 and /ROM4.

## FPGA pins

`fpga/thehulk.pcf` is the authoritative pin list (generated from the schematic).

- The UP5K RGB0..2 pads (pins 39–41) are open drain: they cannot drive high, so no data
  bits on them. Their input path works, so they carry **A14, A15** (inputs) and **/IRQ**
  (open drain output, pull-up R9).
- D0–D4 on pins 34–38, the rest of the data and address bus on ordinary I/O.
- SPI bus to the ESP32: SCK 15, MOSI 17 (SPI_SI), MISO 14 (SPI_SO), CS 16 (SPI_SS). The
  same pins load the bitstream (slave SPI, SS held low).
- No clock input: the gateware runs from the internal 48 MHz oscillator (±10 %).

## ESP32 pins

| GPIO | Function |
|---|---|
| 1 / 2 | FPGA CRESET_B / CDONE |
| 10 / 11 / 12 / 13 | FPGA SPI: CS / MOSI / SCK / MISO |
| 14 | /IRQ from the FPGA |
| 40 | PWR_ON: +3V3_LOGIC via R10 (FPGA side powered) |
| 41 | SD card detect (internal pull-up) |
| 4 / 5 / 6 / 7 | SD + display SPI: SCLK / MOSI / MISO / SD_CS |
| 18 / 21 / 47 / 38 | display CS / DC / RST / backlight |
| 15 / 16 / 8 / 9 | buttons 1–4 (active low) |
| 17 | Atari reset via Q2 (J4, optional) |
| 39 | buzzer |
| 48 | DevKitC on-board WS2812 LED (status) |

## Power

- The FPGA side (+5V_SYS → TLV75512 1.2 V / TLV75533 3.3 V) is powered from the cartridge
  port only (+5V_CART → LM66100). The LM66100 has CE on VOUT, as in the datasheet, so the
  board never feeds 5 V back into a switched-off Atari.
- The DevKitC can run from USB while the Atari is off. The firmware watches PWR_ON, drives
  all FPGA lines low while the FPGA side is unpowered, and configures the FPGA as soon as
  the Atari is switched on.

## Boot timing

The fastest case measured is an ST with TOS 1.04 and no hard disk: the first cartridge
check comes ~0.67 s after power-on. The cartridge (GEMDRIVE) is enabled ~0.3 s after
power-on, also when the ESP32 and the Atari are switched on together. TT and Falcon do a
memory test first. A diagnostic cartridge (checked at the first instruction) needs a
reset after power-on.

## Cartridge read errors (TT and Falcon)

Up to gateware v20 the Atari read a wrong word from the cartridge now and then: single bits,
mostly 0 to 1. On the Falcon this was first seen as about 8 in 4.7 million reads (gateware
v20), later measured with `atari/carttest/CARTSOAK.PRG` at about one in 40 million words on
a TT and on a Falcon, with both a dev and a prod-v3 board. Now and then it hit an instruction
that ran from the cartridge, and the program crashed (bombs).

**Cause.** Each SPI access of the ESP32 to the SPRAM took it for one clock, and the data
outputs then switched between two words while the Atari could be reading. A measuring
gateware (counters in the FPGA) showed that the SPRAM and the FPGA pins themselves read
right.

**Fix.** From gateware v24 an SPI access waits for the gap between two ROM cycles (/ROM3 and
/ROM4 high), at most 32 clocks (667 ns); reads of the command packet buffer do not use the
SPRAM at all. The testbench runs SPI commands during ROM cycles of 250 ns and 2 us.

**Results with v24** (CARTSOAK, 15 minutes per run):

| Machine | Board | Before | With v24 |
|---|---|---|---|
| TT | dev | 11 wrong in 470 M words | 0 in 984 M words (2 runs) |
| Falcon | prod-v3 | 5 wrong in 249 M words | 0 in 286 M words |

On the Falcon, Jookie's filesystem tests R and ALL also passed with v24.

### The block checks

GEMDRIVE still checks the blocks it moves:
- **Read:** on TOS 4 (the Falcon), the ESP32 switches on `SHARED_VARIABLE_READ_CHECK`. GEMDRIVE
  then compares the sum of the words in each copied block with the sum from the ESP32, and
  copies the block again from the cartridge when they differ. This covers the drives
  (`Fread`) and the floppy emulator. The same flag makes the loops that read ROM3 run from
  RAM on the Falcon.
- **Write:** on every machine, the ESP32 sends back the sum of each 2 KB write block, and
  GEMDRIVE sends the block again when it differs.
- **Retries:** a read block is copied again up to 3 times; a write block is sent up to 3
  times in all. After that GEMDRIVE returns an error rather than wrong data.

The read check costs about 3-5 ms per 16 KB block (an estimate, not measured), a few percent
of a read; the sum adds whole words when the buffer is at an even address.

Every read block that does not match is reported in the ESP32 log:

    gemdrv: read check: Fread block wrong, sum 69c7 in RAM, 69c6 sent; copied again (1 of 1 blocks)

At 16, 32, 64 MB and so on the log also shows how much was checked:

    gemdrv: read check: 2048 blocks, 32 MB, 0 copied again

The serial console key `k` gives the next block a wrong sum once, to test the whole path
(the line then ends in `- test`). The read check stays on until the log shows that it no
longer catches anything over a few GB of normal use on the Falcon.

## Parts

- microSD: push-push socket HRO TF-01A (LCSC C91145), footprint `TF-SMD_TF-01A` (locating
  holes NPTH), symbol `TF-01A.kicad_sym`.
- Through-hole parts (DevKitC headers, buttons, buzzer, display and reset connectors) and
  the cartridge edge are not in the JLCPCB BOM.

## prod-v3: power for a USB host

`hardware/prod-v3/` is prod-v2 with one addition. With an OTG adapter on the micro-USB port,
the ESP32-S3 can be a USB host for a keyboard or mouse. The board then has to supply VBUS.
On prod-v2, D1 only lets VBUS in.

- U13 (TPS2051C) switches +5V_SYS to VBUS. Its current limit is 0.67–1.0 A. When U13 is
  off it blocks reverse current, so a PC on the port still powers the board through D1.
- GPIO8 (`USB_PWR_EN`) switches U13 on. R24 keeps it off while the ESP32 starts.
- GPIO9 (`USB_ID`) is the ID pin of the connector. An OTG adapter grounds it. The firmware
  must enable the internal pull-up.
- In host mode the 5 V comes from the Atari, so the USB host works only while the Atari is on.

The firmware does not use this yet. Low-speed devices behind a hub do not work with the
ESP-IDF USB host, so connect a keyboard, a mouse or a wireless dongle directly.
