# TheHulk: getting started

Thank you for getting a TheHulk! It comes with the firmware already installed. These steps
get you up and running in a few minutes.

> **Handle with care.** TheHulk is a bare circuit board, and it is sensitive:
> - **Static electricity** can damage it. Touch something metal that is earthed, such as
>   the metal case of a computer, before you pick it up, and hold it by the edges.
> - **Short circuits** can damage it and the Atari. Do not lay it on anything metal, and
>   keep loose screws, wires and tools away from it while it is powered.
> - **Liquids** destroy it. Keep drinks away.
>
> **A case is recommended.** It protects the board when you handle it or bump into it. See
> *Good to know* below.

## You need

- An Atari ST, STE, Mega ST(E), TT or Falcon.
- Optional: a **microSD card** (FAT32) for the SD drive, floppy images and cartridge images.
- For the network drives and the web page: a **2.4 GHz Wi-Fi network**.

## 1. Insert the cartridge

1. **Switch the Atari off.** Always insert or remove TheHulk with the Atari switched off.
2. Put the microSD card in TheHulk, if you have one.
3. Insert TheHulk into the cartridge port, **with the components facing up**, and push it in
   all the way.
4. Switch the Atari on. The Atari powers TheHulk. The status LED blinks **blue** while there
   is no Wi-Fi yet.

## 2. Open the flash drive

TheHulk adds drive **`I:`** to the Atari: its built-in flash drive. It is always there, even
without an SD card or Wi-Fi.

- If the desktop has no icon for `I:`, add one: select a drive icon, then choose
  **Options → Install Devices** (TOS 2.x, 3.x and 4.x), or **Options → Install Disk Drive**
  with the letter `I` (TOS 1.x). Then **Save Desktop** to keep the icon.
- Open `I:`. It holds **`THEHULK.PRG`**, the settings program.

## 3. Set up Wi-Fi

1. Start **`THEHULK.PRG`** on drive `I:`.
2. Open the Wi-Fi settings, enter your network name and password, and save.
3. **Reset the Atari.** The settings take effect after a reset.

When TheHulk is connected, the blue blinking stops.

**With a phone instead:** while no Wi-Fi is set, TheHulk opens its own open network,
**`TheHulk-XXXX`**. Connect to it and open **http://192.168.4.1/**. Some phones switch back to
another network by themselves; if the page goes OFFLINE, check which network the phone is on.

## 4. The web page

At home, open **http://thehulk.local/** (or the IP address that `THEHULK.PRG` shows) on a
phone, tablet or computer on the same network. There you can:

- choose a **floppy image** (.ST or .MSA) as drive A: or B:;
- choose a **cartridge image**;
- change the drives, the Wi-Fi and the clock.

## Optional: internet on the Atari (STinG)

TheHulk can also put the Atari itself on your network, with the STinG TCP/IP stack. The
Atari then gets its own IP address and can ping, fetch web pages (HighWire) and use FTP.
The drives keep working at the same time.

1. Set up Wi-Fi first (step 3).
2. Start **`STINGINS.TOS`** on drive `I:`. It installs STinG with TheHulk's driver on the
   drive you choose (the boot drive by default).
3. Give the Atari a **free IP address** of its own, outside the range your router hands out,
   for example `192.168.178.50`. It must not be TheHulk's own address. The installer
   suggests the other settings.
4. Reset the Atari.

The full guide is in `docs/NETWORK.md` on GitHub.

## The drives

| Drive | What it is |
|---|---|
| `I:` | the flash drive inside TheHulk (about 10 MB) |
| `N:` | the folder `\HD` on the SD card |
| more | folders on the SD card or shares on a TNFS server, up to 8 drives |

**The SD drive `N:` needs the folder `\HD`** in the root of the microSD card. Without it, `N:`
stays unusable. Create it in one of these ways:
- on a PC: make a folder `HD` on the card;
- in `THEHULK.PRG`: open the SD drive and press **OK**. When the folder is not on the card,
  the program offers to **create** it;
- on the web page: Settings, Drives, **Edit**, then save. The page offers to create it too.

Change drives and letters in `THEHULK.PRG` or on the web page. Use letters from `C:` to `P:`:
the original TOS does not know `Q:` to `Z:`.

Floppy images go in the folder `\FLOPPIES` on the SD card, cartridge images in `\CARTS`.
TheHulk creates these two folders when you add the first image on the web page.

## The buttons

**Button MODE** (the tall button):

| Press | What it does |
|---|---|
| short (under 1.5 s) | switches the cartridge **off or on**. When it is off, the LED is yellow, and from the next reset the Atari starts without TheHulk's drives: useful for a game that wants all the memory. Press again to switch it back on. |
| short, while a floppy or cartridge image is in use | goes back to the normal drives |
| hold for 10 s | switches **AP mode** (TheHulk's own network) on or off |

**Button Rst** (the small button) restarts TheHulk itself, not the Atari. Use it only with
the Atari switched off: a restart while the Atari runs can crash the Atari.

## The status LED

| Colour | Meaning |
|---|---|
| blue, blinking | no Wi-Fi (yet) |
| white, blinking | TheHulk's own network (AP mode) is on |
| green, short | a drive at work |
| green, blinking | the floppy or cartridge emulator is in use |
| purple, short | an SD card was put in |
| yellow | the cartridge is switched off |
| red, 2 s | an error |

## Optional: an LED for the case

The status LED on the board sits inside the case. For a light you can see from outside,
TheHulk has room for a second LED, **D6**: a 5 mm through-hole LED that you solder in yourself.

- Use a **Worldsemi WS2812D-F5-V6** (5 mm, 4 legs). Other "WS2812D-F5" types may have
  red and green swapped, or pins in another order (PL9823).
- The **longest leg (VDD)** goes in the second hole, next to the square pad.
- D6 shows the same colours as the status LED on the board.
- To have only D6 light up, remove **R16**, the 0 Ω resistor that feeds the LED on the
  board. Remove it with a soldering iron. D6 keeps working without it.

## Good to know

- **Support:** the hole in the board (4 mm) takes a standard **M3 standoff or screw-on foot**.
  It supports the part of TheHulk that sticks out of the Atari, so the cartridge port does
  not carry its weight.
- **Case:** a case you can print on a 3D printer is on GitHub, in the folder
  `hardware/prod-v3/case`: print `thehulk_case_base.stl` and `thehulk_case_lid.stl` (the lid
  upside down). One **M3 x 16 self-tapping screw** from the underside, through the 4 mm hole,
  holds the base, the board and the lid together. The floor of the case rests on the desk,
  so you need no standoff with it.
- **Do not switch the Atari off while it writes** to a TheHulk drive, as with a hard disk.
- **AP mode** (TheHulk's own network, for a meeting away from home or to fix the Wi-Fi):
  hold button MODE for 10 seconds, or use the web page.
- **New firmware:** the web page shows a green bar when there is a new version. Downloads
  and instructions are on GitHub.

## More information

- Project page: **https://retroloft.net/projects/atari-st/thehulk**
- Documentation and firmware: **https://github.com/RetroLoft/thehulk**
- The 3D-printable case: **https://github.com/RetroLoft/thehulk/tree/main/hardware/prod-v3/case**
