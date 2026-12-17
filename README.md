# BLE-THREAD: Thread (OpenThread RCP) over UART on Raspberry Pi + ESP32-C6

The ESP32-C6 runs the stock ESP-IDF v6.1.1 `examples/openthread/ot_rcp` as a Thread radio
co-processor (RCP). The Pi runs `otbr-agent` and talks Spinel/HDLC to it over **one UART**
(the same UART is used to flash and to run).

## Layout
- `prebuilt/rcp-uart.bin` (+ `.sha256`): merged image, flash at 0x0 (UART0, 460800 baud, console off)
- `firmware/esp32c6-rcp/`: source (config only; stock example + `sdkconfig.defaults`)
- `scripts/rcp-uart.sh`: flash / otbr / check / reset (needs sudo, `pinctrl`, esptool auto-installed)
- `flash.sh`: one command: flash + configure OTBR + verify
- `host/setup-matter-controller.sh`, `host/pair-lock.sh`: Matter controller bring-up and pairing

## Wiring (Pi header -> ESP32-C6)
| Pi pin | GPIO | ESP32-C6 |
|---|---|---|
| 8 | GPIO14 TXD | RXD0 (GPIO17) |
| 10 | GPIO15 RXD | TXD0 (GPIO16) |
| 15 | GPIO22 | EN |
| 16 | GPIO23 | GPIO9 (BOOT) |
| 18 | GPIO24 | GPIO8 (strap) |

Reset lines are only pulled low or released, never driven high. The UART must not be used by a
serial console/getty (`/dev/ttyS0`).

## Deploy
```
git clone https://github.com/openhomedev/BLE-THREAD && cd BLE-THREAD
./flash.sh
```
Success prints `RCP over UART: openthread...` (`ot-ctl rcp version`). Override with env vars,
e.g. `INFRA_IF=eth0`, `UART=/dev/ttyAMA0 UART_ALT=a0`, `FORCE=1 ./flash.sh`.
Requires an installed `otbr-agent` (config in `/etc/default/otbr-agent`).

## Rebuild the firmware (optional, on a PC; not needed on the Pi)
```
. ~/esp/esp-idf/export.sh        # ESP-IDF v6.1.1
cp -r $IDF_PATH/examples/openthread/ot_rcp/main/. firmware/esp32c6-rcp/main/   # only if main/ is missing
cd firmware/esp32c6-rcp && idf.py set-target esp32c6 && idf.py build && idf.py merge-bin
cp build/merged-binary.bin ../../prebuilt/rcp-uart.bin
```
(Building on a 4 GB Pi crashed the compiler; build on a PC.)

## Matter pairing
```
bash host/setup-matter-controller.sh      # once
NODE=5 bash host/pair-lock.sh             # run as the normal user, no sudo; use a NEW node id each time
```

## Security
No passwords, Thread dataset or network keys are stored here. Use your own dataset and rotate it.
# BLE-THREAD-working
# BLE-THREAD-working
