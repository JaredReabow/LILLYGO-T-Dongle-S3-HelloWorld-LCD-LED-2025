
# "Hello world" program for the T-Dongle-S3

Simple project to demonstrate the use of [LilyGo T-Dongle-S3](https://github.com/Xinyuan-LilyGO/T-Dongle-S3).

This is built on an old project because the old code stopped working, so this is the new new T dongle s3 fork AUG 2025

![T-Dongle-S3](img/t-dongle-s3.png)

It uses:

* The TFT Display
* The Multicolor LED
* The Serial Port
* The Button

The dongle shows a single status screen: hostname and firmware version, IP address,
SSID, signal strength, uptime, OTA state and the build stamp. The multicolour LED is
green while associated and amber while it is not. The button toggles the backlight.

It also listens for UDP datagrams on port 4210 and logs them to the serial port.
Replies are off by default; see `UDP_AUTO_REPLY` in `src/main.cpp`.

The button handler runs as a separate task pinned to core #0, while the main loop
runs on core #1. It only sets a flag - all drawing stays on the main loop, so the
two cores never drive the shared SPI bus at once.

## Wi-Fi setup

The firmware joins a Wi-Fi network on boot and shows the result on the LCD. Credentials
live in `include/secrets.h`, which is gitignored and never committed. Create it with:

```
./tools/set-wifi-secrets.sh
```

The script prompts for the SSID and password, reads the password without echoing it,
and writes the header mode 600. `include/secrets.h.example` shows the format if you
would rather write it by hand. The build fails with a clear `#error` until it exists.

Note that the ESP32-S3 radio is **2.4 GHz only** and cannot see a 5 GHz-only SSID.

## Firmware updates over the air

Once the dongle is on the network it can be reflashed without being plugged in:

```
./tools/ota-upload.sh                  # targets t-dongle-s3.local
./tools/ota-upload.sh 192.168.1.42    # or an explicit address
```

The script reads `OTA_PASSWORD` out of the gitignored `include/secrets.h` and passes
it to PlatformIO through the environment, so the password is never printed and never
committed. Progress is shown on the LCD as it uploads.

**The first flash after checking this out must be over USB.** OTA needs two app
partitions to write the incoming image into the inactive slot, so `platformio.ini`
uses `min_spiffs.csv` (`app0` + `app1`, 1.9MB each) rather than `huge_app.csv`, which
has only one and cannot do OTA at all. Changing the partition table is itself a
USB-only operation.

## How to compile and run

Requirements:

* Make sure that you have [Visual Studio Code](https://code.visualstudio.com) installed
* Make sure that you have [Platform IO](https://platformio.org) installed
* Make sure you have [Espressif IDF](https://github.com/espressif/vscode-esp-idf-extension) extension installed

If you have all these installed, simply open the project in PlatformIO, hit the "build" and "upload" buttons.
