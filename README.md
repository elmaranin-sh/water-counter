# Zigbee hot and cold water counter

This project connects two mechanical water meters to Home Assistant. A Seeed Studio XIAO nRF52840 Sense counts pulses from each meter’s reed switch, shows water use on an e-paper display, and sends separate hot and cold readings through ZHA or Zigbee2MQTT. The board keeps counting when the Zigbee coordinator is offline and saves its readings in flash so they survive a restart.

![E-paper display showing a current session of 20 L cold and 10 L hot, with both dial readings below](docs/display-preview.png)

## What the readings mean

**Dial readings** track the totals on the physical meters in cubic metres. During setup, enter the current reading for each dial. With the default setting of 10 L per complete switch cycle, three cold cycles advance a calibrated cold reading from 123.456 m³ to 123.486 m³. You can change the litres per cycle to match your meters.

**Session readings** show how much hot and cold water you used in one period of activity. A change at either switch starts the session, and two minutes of inactivity ends it by default. The display estimates litres as each switch opens and closes. Zigbee updates the cold, hot, and combined session volumes as each full cycle completes. The final readings stay visible after the session ends.

The display also shows local time and battery status. Starting on battery lets the processor sleep between events. Starting on USB enables a serial console that prints each contact change and the estimated session volumes, so you can test the inputs at the bench.

## Build and connect a counter

1. **Wire the hardware.** The prototype uses a XIAO nRF52840 Sense, a WeAct GDEY0213Z98 e-paper panel, and two meters with dry reed contacts. Connect hot to D8 and cold to D9, each with a 100 kΩ pull-up to 3V3. A 10-second hold on D7 clears the saved Zigbee network. [Wiring guide and pin assignments](docs/wiring.md)
2. **Build and flash the firmware.** The project uses nRF Connect SDK v3.4.2 and the Zigbee add-on. The build guide includes the pinned add-on revision, USB flashing instructions, and a jumper test you can run before connecting the meters. [Build, flash, and test](docs/development.md)
3. **Connect to Home Assistant.** Follow the [ZHA setup](docs/zha.md) or the [Zigbee2MQTT setup](docs/zigbee2mqtt.md). New meters pair automatically from firmware 1.0.8. For an existing installation, verify both dial readings before deciding whether to calibrate. Calibration resets that dial’s pulse count.

See [1.0.11 behavior and test results](docs/development.md#firmware-1011-recovery-checks).

For details on how the firmware stores readings, handles reconnects, and updates the display, see the [water meter design](docs/zigbee-water-meter.md).

An optional firmware variant supports signed Zigbee updates after a first installation over USB. [Build and test OTA on a spare XIAO](docs/ota.md).
