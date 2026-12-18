# Connect the XIAO to Zigbee2MQTT

Copy [xiao-water-dual.mjs](../zigbee2mqtt/xiao-water-dual.mjs) into the Zigbee2MQTT data directory under `external_converters/`. Load the converter using the Zigbee2MQTT frontend or restart Zigbee2MQTT. Versions that disable external JavaScript by default require `advanced.enable_external_js: true`. Enable Home Assistant discovery. [External converters](https://www.zigbee2mqtt.io/advanced/more/external_converters.html)

For later updates, replace the code in **Settings → Dev console → External converters** and click **Save**. The first meter report or read response refreshes the Exposes page and Home Assistant discovery. To trigger this immediately, open the meter’s **Exposes** tab and click the refresh arrow beside **Battery voltage**.

To upgrade an already paired meter to 0.01 V precision, flash the new firmware first. Then save the matching converter and click **Reconfigure** on the device page. This sets up automatic reports for the new voltage attribute. [Firmware installation](development.md#install-over-usb)

1. Enable permit-join in Zigbee2MQTT. Starting with firmware 1.0.8, a new meter searches automatically and lights the green LED briefly on connection. On earlier firmware, briefly press D7 to start pairing. [Button wiring](wiring.md#meter-inputs-and-zigbee-button)
2. Open the device named `XIAO-WaterDual`. With water flow stopped, enter the physical dial readings using `calibrate_cold` and `calibrate_hot` in m³. For example, enter `123.456` for 123 m³ and 456 L. The equivalent USB command is `meters cold 123.456`.
3. Check `water_consumed_cold` and `water_consumed_hot` in Home Assistant and select them as water sources on the Energy dashboard. At the default rate, each complete cycle after calibration adds 0.010 m³. The cold and hot pulse counts each start at zero when you set that dial reading. The display estimates session usage at each contact edge. Starting with firmware 1.0.7, Zigbee updates session volumes on each completed cycle.
4. With the default settings, complete one cold cycle and check for 10 L cold, 0 L hot, and 10 L total. Complete two hot cycles in the same session. The hot reading should rise to 10 L and then 20 L, and the total to 20 L and then 30 L. After two minutes without flow, the final readings should still be 10 L cold, 20 L hot, and 30 L total.

**Session consumption** shows litres from completed cycles for each meter (`last_cold` and `last_hot`). **Total session consumption** shows their sum (`last_total`). To inspect intermediate session estimates, open the USB console after a USB debug boot. [Example cycle trace](development.md#check-the-meter-inputs)

## Installed firmware version

Starting with 1.0.3, both firmware builds report their version in the Basic cluster on endpoint 3. Zigbee2MQTT publishes this build ID as `software_build_id` in `zigbee2mqtt/bridge/devices`. Home Assistant shows it under **Device info**. The update card gets its version separately from the OTA result. [Zigbee2MQTT device metadata](https://www.zigbee2mqtt.io/guide/usage/mqtt_topics_and_messages.html#zigbee2mqtt-bridge-devices)

The converter refreshes Home Assistant discovery when Zigbee2MQTT learns a new build ID. If **Device info** still shows the previous version, open the meter’s **Dev console** in Zigbee2MQTT. Select endpoint **3**, cluster **genBasic** and attribute **swBuildId**, then click **Read**. This checks the running firmware and refreshes discovery if the build ID changed. If the read fails after a restart, wait for the meter to reconnect and use **Re-interview**.

The USB-only build uses the project’s [VERSION file](../VERSION). An OTA build reports the version passed to `ota/build.py`, which also signs the image with that version.

The Home Assistant update card shows **Installed version** and **Latest version** as release numbers. For example, the converter displays OTA versions `16778752` and `16779008` as `1.0.6` and `1.0.7`. A release with a nonzero build number appears as `1.0.7+2`. To apply this format, save the updated external converter in Zigbee2MQTT and refresh **Battery voltage** on the meter’s **Exposes** tab.

Starting with 1.0.4, the line below **Firmware ID** shows the UTC build date as `YYYYMMDD`. You can read it directly as `genBasic.dateCode` on endpoint 3. **Firmware version** shows the installed numeric OTA file version after an OTA check. Use **Check for updates** to see whether Zigbee2MQTT can offer a newer image. [Zigbee2MQTT OTA checks](https://www.zigbee2mqtt.io/guide/usage/ota_updates.html#manual-checking)

## Meter settings

Open **Exposes** to change the meter settings. The XIAO saves them in flash.

| Setting | Default | Effect |
| --- | --- | --- |
| Litres per cycle | 10 L | Each complete closed–open–closed cycle adds this volume to the meter total. |
| Closed cycle cold / hot | 40% each | Each meter has its own percentage of cycle volume delivered while its contact is closed. The display credits this share on opening and the remainder on closing. |
| Session timeout | 120 s | The session ends after this many seconds without an edge on either meter. Changing the timeout during a session uses the time of its most recent edge. |

Litres per cycle accepts whole numbers from 1 to 65535. Session timeout accepts 1 to 600 whole seconds (10 minutes maximum). Enter `150` for two and a half minutes. On upgrade, the firmware converts older timeouts stored in minutes to seconds and reduces any timeout above 600 seconds to 600. Update any MQTT automation that writes `session_timeout` to send seconds. Each percentage accepts 0 to 100. To set the closed shares independently, publish `{"litres_per_cycle":10,"closed_cycle_cold":30,"closed_cycle_hot":45}` to `zigbee2mqtt/water_meter/set`, replacing `water_meter` with the device's friendly name.

At those settings, the cold display adds 3 L on opening and 7 L on closing. The hot display adds 4.5 L and 5.5 L. Zigbee credits each complete cycle to the session in which the contact closes. A session with only a partial cycle updates the display and preserves the previous Zigbee last-session values. The XIAO uses the settings in effect at opening for both parts of that cycle. An inactivity timeout can split the display estimate across two sessions.

After an upgrade from edge counting, the XIAO keeps both stored dial readings. The full-cycle counters start at zero. If a contact starts open without a saved opening, its first closure establishes the starting point. Flash the firmware before loading the matching converter. Use **Reconfigure** to read back the settings.

## Endpoints and clusters

An endpoint identifies a function on the device. A cluster defines the attributes and commands that function supports. The converter uses the endpoint number to distinguish two readings with the same attribute ID.

| Endpoint | Cluster | Direction on XIAO | Purpose |
| --- | --- | --- | --- |
| 1 (cold), 2 (hot) | Metering, `0x0702` | Server | Reports the absolute dial reading. Each complete cycle adds the configured volume in whole litres. Multiplier 1 and divisor 1000 convert litres to m³. |
| 1 (cold), 2 (hot) | Water meter, `0xFC10` | Server | Reports the dial's pulse count and session litres. Accepts calibration for that dial. |
| 3 (device) | Basic, `0x0000` | Server | Provides the manufacturer and model for discovery. |
| 3 (device) | Power Configuration, `0x0001` | Server | Reports battery voltage in tenths of a volt. |
| 3 (device) | Time, `0x000A` | Client | Reads LocalTime from endpoint 1 on the coordinator after joining and once per hour. |
| 3 (device) | Water device, `0xFC11` | Server | Reports the combined session volume and the battery voltage shown on the display. Accepts clock and meter settings. |

The two water endpoints use the same commands and attributes. For example, sending calibration to endpoint 2 sets the hot dial. Changing that command's destination to endpoint 1 sets the cold dial. Hold D7 for 10 seconds and release it to clear the saved network.

| Custom cluster | Attribute 0 | Attribute 1 | Attribute 2 | Attribute 3 |
| --- | --- | --- | --- | --- |
| Water meter, `0xFC10` | Session volume for this dial (L) | Calibration revision | Pulses since calibration | — |
| Water device, `0xFC11` | Session volume across both dials (L) | Battery voltage (0.01 V) | Reserved | Legacy timeout (whole minutes, rounded up) |

The battery voltage attribute is an unsigned 16-bit integer. A value of 386 means 3.86 V, and `0xFFFF` means the sample is unavailable. Device attributes 4, 5 and 6 hold litres per cycle, cold closed percentage and hot closed percentage. These three settings and the legacy timeout use unsigned 16-bit integers. Attribute 7 holds the timeout in seconds as an unsigned 32-bit integer. The other custom attributes use unsigned 32-bit integers. Before the first full cycle, each session reading is `0xFFFFFFFF`. Before calibration, the standard 48-bit summation reads all ones. The converter publishes these unavailable readings as unknown.

## Battery level and voltage

The device list shows **Battery level** from the converter’s `battery` property. The converter estimates charge from `battery_voltage` using the same LiPo curve as the display. The percentage can differ slightly because the meter rounds the reported voltage to 0.01 V. A reading of 2.50 V maps to 0%. An unavailable sample clears both readings.

The XIAO measures the battery as it starts each display refresh. Boot, a water pulse, session completion, a power change, or a change in Zigbee connection status can request a refresh. The display waits at least 35 seconds between refresh starts and combines pending requests.

When the rounded reading changes by at least 0.01 V, the XIAO can report it immediately. With reporting configured, it repeats the latest reading after an hour even if the display has stayed idle. The refresh arrow beside **Battery** or **Battery voltage** updates both readings from the stored sample.

Command 0 on `0xFC10` calibrates the addressed dial. Its payload contains the dial reading in litres followed by the next calibration revision, each a four-byte little-endian integer. Retrying the same revision and reading preserves pulses collected since calibration. Command 1 on `0xFC11` sets the local time using four bytes of local civil seconds since 2000-01-01. Commands 3 through 6 on the same cluster set the legacy timeout in minutes, litres per cycle, cold closed percentage and hot closed percentage, respectively. Each takes one unsigned 16-bit little-endian value. Command 7 takes the timeout in seconds as an unsigned 32-bit little-endian value. The device uses a separate monotonic timer for sessions.

## Read and control the device

Replace `water_meter` below with the Zigbee2MQTT friendly name. Read either absolute total by publishing to `zigbee2mqtt/water_meter/get`.

```json
{"water_consumed_cold": "", "water_consumed_hot": ""}
```

The meter requests local time from Zigbee2MQTT on join and once an hour. Set the Zigbee2MQTT host's timezone to match Home Assistant. The display shows `no time` before synchronization and an asterisk when its last sync is over two hours old.

To supply the time from Home Assistant, run the following MQTT action on startup and hourly. The converter keeps `local_time` available to automations and omits it from the device controls.

```yaml
action: mqtt.publish
data:
  topic: zigbee2mqtt/water_meter/set
  payload: >-
    {{ {"local_time": (as_timestamp(now()) | int) - 946684800 + (now().utcoffset().total_seconds() | int)} | to_json }}
```

The meter automatically retries its saved network after an outage. To forget the network, hold D7 until the green LED lights steadily at 10 seconds, then release. This preserves water readings and calibration. The meter stays offline until the next boot. [Zigbee status and pairing](wiring.md#external-zigbee-button) The USB `dfu` command still enters the UF2 bootloader.
