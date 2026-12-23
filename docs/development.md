# Build and test the water meter prototype

Open the project root in VS Code with the nRF Connect extension. Select nRF Connect SDK v3.4.2 and its matching toolchain. Run these commands from the project root in the SDK terminal. The first two commands install the Zigbee add-on once.

```sh
git clone https://github.com/nrfconnect/ncs-zigbee.git deps/ncs-zigbee
git -C deps/ncs-zigbee checkout c99ea1a3f65235045579ff57452497d386925b5d
west build --sysbuild -b xiao_ble/nrf52840/sense -d build-zigbee .
```

## Install over USB

On macOS, close the serial terminal and run one of these commands from the project root in the nRF Connect SDK terminal. Both commands send `dfu`, wait for the `XIAO-SENSE` drive, and copy the selected UF2 over USB.

| Command | Firmware installed |
| --- | --- |
| `python3 flash.py` | MCUboot and the current signed OTA firmware from `dist/ota/water-counter-install.uf2`. [Build an OTA release](ota.md) |
| `python3 flash.py --usb-only` | The USB-only firmware from the `build-zigbee` build above. This replaces MCUboot and removes Zigbee update support. |

If the board started on battery power, press reset once with USB connected to enable its console. You can add `--port /dev/tty.usbmodem1101` to either command, substituting your port name.

For a manual install, double-tap reset and copy the desired UF2 to the mounted drive. Use the release’s `water-counter-install.uf2` for OTA support. The USB-only build produces `build-zigbee/<project-directory-name>/zephyr/zephyr.uf2`. Both installers start at 0x27000 and end before the meter journal at 0xDA000. The journal occupies eight 4 KiB flash pages up to 0xE2000. Zigbee credentials and settings have separate partitions. The development build uses the same UID-derived storage key policy as the sibling Zigbee shell project. Someone with physical access can reproduce this key.

After this first install, you can start the next update over USB. Open the XIAO's USB serial port in a serial terminal. On macOS, use `python3 -m serial.tools.list_ports -v` in the SDK terminal to find the port named `CDC ACM serial backend`. Open it with `screen /dev/cu.usbmodem1101 115200`, substituting your port name. Type `dfu` and press Enter. The XIAO restarts and the UF2 drive appears. Copy the new UF2 file to that drive.

### Identify the USB port after flashing

The bootloader mounts the `XIAO-SENSE` drive. When the application starts, that drive disappears and the USB device named `CDC ACM serial backend` appears. A boot with USB power starts debug mode, keeps the CPU awake, and enables this serial port. Run `power` to check the boot mode, USB power, and CPU sleep setting. Use `meters`, `display preview`, and `dfu` on the same port. A USB charger also selects debug mode. A computer and data cable are needed for the console.

If the USB serial port disappears after an update, double-tap the onboard reset button. If `XIAO-SENSE` mounts, the USB connection and bootloader are working. Copy the UF2 for the firmware you want and check for the serial device again.

## Move to another Zigbee network over USB

Firmware 1.0.9 adds a USB procedure for a bare module without a display or D7 button. Boot with a data cable connected and open the console. Run `meters` to record both readings and `zigbee status` to check the running version, network state and latest commissioning result.

1. If the meter shows `pairing` and `factory new 1`, open joining on the intended network. It will retry automatically. Skip the reset.
2. If it shows `rejoining` and `factory new 0`, it is recovering the saved network. For a deliberate move only, run `zigbee forget confirm`. This clears Zigbee credentials and preserves the meter journal. An ordinary reboot retains pairing.
3. Check `zigbee status` and wait through `leaving`. A successful leave shows `offline` and logs `Zigbee: left network, type 0`. Starting with 1.0.10, a failed local leave while disconnected can show `reset pending` instead. For either state, open joining only on the intended network, then run `zigbee restart` or press onboard reset once.
4. Reopen the console. Check for `pairing` followed by `joined`, close joining and compare `meters` with the original totals. Check the interview and fresh readings separately in the integration.

The last commissioning signal is 5 for first start, 6 for saved startup, 10 for steering and 58 for Trust Center rejoin. A successful first start alone does not establish membership. The channel can change while searching. The cached parent LQA and RSSI after joining describe the meter's receiver and have unknown age. They cannot establish the beacon LQI during a failed scan.

The fallback requires an explicit D7 hold or confirmed USB removal. A separate one-time request in journal key 2 tells the next boot to erase ZBOSS network storage before startup. The meter record uses key 1. A normal outage or unsuccessful rejoin never requests erasure. If the command reports `reset not scheduled` or the device still shows `factory new 0` and `rejoining` after restart, keep the USB trace and check storage before repeating the procedure.

### Reset regression on firmware 1.0.10

On 2026-12-23 the USB-powered XIAO nRF52840 Sense ran the signed OTA build with NCS 3.4.2 and ncs-zigbee `c99ea1a`. No sensors, display or D7 switch were connected. Use a test network and record the original counters before repeating this check.

| Handbook test | Procedure and observed result |
| --- | --- |
| T13a, deliberate removal | With the old network unavailable, the 1.0.9 test build received leave status −1 twice and restored the old state on restart. The 1.0.10 USB reset received the same error and displayed `reset pending`. Reboot with the target open produced first-start signal 5, result 0 and joined state on channel 11. The device appeared on the intended network. |
| T02, saved boot | After closing joining, reboot once more. At eight seconds of uptime the meter showed signal 6, result 0 and joined state on channel 11. Both totals and cycle counts were unchanged throughout. |
| T09a, compiled check | Both 1.0.10 application images skip discovery entries with LQI below 32 in `nwk_choose_parent`. No scan-time beacon measurement was available. |

The host simulation also checked an unsolicited failed leave, a repeated local request, a late success, storage errors and consumption of the request exactly once. Physical D7 timing, battery behavior, pulses during recovery, coordinator outage and fresh entity reports remain unverified. A missing panel can cause BUSY timeouts and a red LED during this bench test.

## Check the display

Allow about 15–20 seconds for a full refresh. The header shows the date, time, and battery. The large figures show session litres, cold in black and hot in red. The footer shows the two lifetime dial readings in m³ to three decimal places. Run `meters` to compare them with the stored readings. An uncalibrated dial shows `set reading`. [Display layout](zigbee-water-meter.md#display-time-and-battery)

The USB console reports `E-paper refresh complete` when the panel finishes. A failed refresh lights the red user LED. On battery power, the LED turns off after five seconds. Another failed refresh can light it again. With USB power, the LED stays on until a refresh succeeds or you unplug USB and the five-second timeout expires. Check 3V3, ground, and the six signal connections, especially BUSY.

### Preview the layout over USB

Run `display preview` to show a completed sample session. This example shows an active session with 20 L cold and 10 L hot, 85% battery, and dial totals of 123.456 m³ and 45.670 m³.

```text
display preview 123.456 45.670 85 20 10 current
```

Enter dial readings in m³, battery percentage from 0 to 100, session volumes in whole litres, and either `current` or `complete`. You can omit trailing values. Their defaults are 123.456, 45.670, 75, 20, 10, and `complete`. The time and power source remain live. To preview the red battery icon, run `display preview 123.456 45.670 19`. Repeat with `20` to see the black icon. The charge indicator remains live in preview mode. With a charging LiPo, look for `CHG USB` and compare it with the charge LED. Run `power` to read the charger indication and the last measured battery voltage in millivolts. A “Preview” label identifies the sample values. Real meter counting and Zigbee reports continue.

Run `display refresh` to return to live readings. A reboot also ends preview mode. All redraw requests share the same 35-second minimum interval between starts. Each completed frame stays visible for at least 15 seconds. Requests that arrive while the panel is busy or waiting produce one frame with the newest values.

## Check the meter inputs

For battery operation, fit one 100 kΩ pull-up per reed before applying power. Firmware 1.0.9 and later enables internal pull-ups during a USB debug boot. [Pull-ups and battery current](wiring.md#pull-ups-and-battery-current)

These examples assume 10 L per full cycle, 40% closed and a two-minute session timeout. Calibrate each dial to its mechanical reading before testing its pulse count. Open the USB serial terminal and run `meters` to see the starting counts. For a bench test, a jumper from each input to GND can stand in for its reed contact. [Meter wiring](wiring.md)

On a USB debug boot, each saved meter edge prints the cold and hot session estimates and the number of cycles completed by that edge. Run `meters` to see the current or most recently completed display session at any time.

1. With both inputs initially open, ground D8 to establish a closed starting point. Record the hot cycle count with `meters`. Holding the contact steady leaves the count unchanged.
2. Open D8 for at least 20 ms. The current session gains an estimated 4 L. Ground D8 again. The session gains another 6 L, and the hot cycle count increases by one.
3. Repeat on D9. Only the cold cycle count should advance. Set the cold closed percentage to 30 and repeat to check display increments of 3 L and 7 L.

For a fresh session with D8 initially open, the USB console prints these lines as you ground D8, release it and ground it again:

```text
Hot closed | session: cold 0 L, hot 0 L | full cycles +0
Hot opened | session: cold 0 L, hot 4 L | full cycles +0
Hot closed | session: cold 0 L, hot 10 L | full cycles +1
```

The screen can go straight to 10 L if both edges arrive between refreshes.

## Test on battery power

1. Start the XIAO with only the LiPo connected. If it was already running with both supplies connected, unplug USB and press onboard reset once. The board enters production mode, the CPU sleeps between events, and the header shows the measured cell voltage. [Battery wiring](wiring.md#battery-sensing)
2. Start with D9 grounded and the pull-ups fitted. Open D9 for about 100 ms, then ground it again. In a fresh session the display should settle at 10 L cold and 0 L hot. If the cold dial is calibrated, its saved cycle count increases by one.
3. Leave both inputs steady. Two minutes after the last pulse, the firmware closes the session and requests a frame showing “Session complete”. The footer can still show “set reading” until you calibrate the dial.
4. To measure consumption, disconnect USB and put a current logger in series with one battery lead. Record several minutes including quiet time, one pulse, and the final display refresh. Compare quiet current with both reeds open and with one reed held closed. Include radio polling and display refreshes when estimating average battery current. The e-paper retains its image even if the board loses power.
5. With the LiPo still connected, plug USB into the computer. After the next refresh, the header should show `CHG USB` or `USB`. Production mode keeps the console off. Press onboard reset once with USB connected to enter debug mode, then run `power` and `meters`.
