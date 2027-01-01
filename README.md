# PS2RNDIS

Experimental driver that gives a PlayStation 2 a network connection through a phone's USB tethering.
The new IOP driver "usbrndis.irx" registers with NETMAN as a network interface, so lwIP
on the EE uses the phone as it would the built-in Ethernet adapter.

## Layout

| Path | Contents |
| --- | --- |
| `src/rndis/` | `usbrndis.irx`, the RNDIS host driver |
| `src/ee/` | `usbdump.elf`, the test program |
| `src/iop/` | `usbdump.irx`, a module that reports USB descriptors to the screen |
| `src/common.h` | Definitions shared by EE and IOP |
| `tools/build-ps2ip.sh` | Builds `libps2ip.a` (raw socket support) from a local PS2SDK source checkout |

## Building

Requirements:

- [PS2SDK](https://github.com/ps2dev/ps2sdk) installed, with `PS2SDK` set in your environment
- A local [ps2sdk source](https://github.com/ps2dev/ps2sdk) checkout available at `./ps2sdk` (or set `PS2SDK_SRC` to its path). It is used to build `src/ee/lib/libps2ip.a` with raw socket support for ping.


Artifacts are placed in `build/`:

## Running the test

1. Start "usbdump.elf" on the PS2.
2. Plug in the phone, then turn on USB tethering.
3. Wait for `RNDIS: link up`.
4. Press X. The program gets an address by DHCP, pings the phone and `8.8.8.8`,
   then tries TCP connections.

## Reading the status screen

| Field | Meaning |
| --- | --- |
| `step` | Where the driver is (below) |
| `status` | Status of the last RNDIS reply, 0 on success |
| `usb` | Last usbd result code, 4 = stall, -2 = timeout |
| `rsp`, `len` | Type and length of the last RNDIS reply |
| `notify` | Status endpoint notifications |
| `rx`, `tx` | Frames received and sent |
| `txerr` | Transmit errors, last error code in parentheses |

`step` values (hex):

| Value | Meaning |
| --- | --- |
| `A0`, `A1` | Module starting, NETMAN registered |
| `A2` | Waiting for a device |
| `A3` | Device thread running |
| `AD`, `AE`, `AF` | Startup failed: usbd, NETMAN, threads |
| `B0`, `B1`, `B2` | Probe, device matched, attach |
| `B3`, `B4`, `B5` | Attach failed: busy, no RNDIS endpoints, pipes |
| `B6`, `B7` | Attached, device thread took over |
| `C0`, `C1` | SET_CONFIGURATION failed (not fatal), succeeded |

## License

PS2RNDIS is released under the GNU General Public License v2.0 (GPL-2.0-only).
See [LICENSE](LICENSE).