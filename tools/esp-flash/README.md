# esp-flash: one-command ESP32-C6 flasher (no Python, no esptool, no libgpiod)

A single static C program for minimal Linux images (Genio EVK Yocto, Raspberry Pi).
It resets the chip into download mode through two GPIO lines, flashes a merged image over a
UART with the ESP32-C6 ROM bootloader protocol, verifies the flash MD5, resets into the new
firmware, and can check the UART output for a string (quick test).

## Build (on any aarch64 Linux; the result runs on the Genio and the Pi)
    make            # -> ./esp-flash, ~700 KB, statically linked
    make test       # protocol test against a fake ROM on a pty (no hardware needed)

## Use
Genio 520 EVK, header UART2 = /dev/ttyS2, EN = pin 13 (GPIO108), BOOT = pin 15 (GPIO109):

    ./esp-flash -p /dev/ttyS2 -b 460800 --en gpiochip0:108 --boot gpiochip0:109 \
        --expect "hello hamza" firmware.bin

Without --en the chip must be put in download mode by hand (hold BOOT, tap EN). RTS can drive
EN instead of a GPIO: `--en rts`. See `./esp-flash --help`.

Exit code: 0 ok, 1 flash/verify/connect failure, 3 `--expect` string not seen.

## Notes
- Needs the UART free: no serial console or getty on it.
- Reset lines are only pulled low or released (line closed = input); the board's pull-ups
  set the idle level. Use GPIOs that are not owned by a kernel driver.
- Trailing 0xFF padding is not written by default (`--no-trim` to write it); anything past the
  last non-0xFF 4 KB sector keeps its old flash content. The MD5 check covers what was written.
- `--console-baud` is the baud the firmware runs at (115200 for hello_hamza; the Thread RCP
  image uses 460800).

## Status
- `make test`: protocol test against a fake ROM on a pty (follows esptool's protocol code).
- Real hardware (Raspberry Pi 4 / CM4, ESP32-C6 on the Golden PCB, EN=GPIO22, BOOT=GPIO23,
  `/dev/ttyS0`): flashed a 323 KB merged image at 460800 baud in 9.3 s, MD5 verified, reset into
  the new firmware, `--expect` quick test passed.
- Not yet run on the Genio EVK.

Pi note: on BCM2711 closing a GPIO line that was requested as an output leaves the pin driving
low, so the tool re-requests released lines as inputs with pull-up (otherwise EN stays low and the
chip is held in reset).
