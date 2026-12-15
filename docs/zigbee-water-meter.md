# Zigbee water meter proposal

The XIAO owns the hot and cold readings. Home Assistant records their history, computes daily and monthly consumption, and supplies the time. This lets the display show accurate totals while the coordinator is offline. The firmware implements this design for Zigbee2MQTT. Follow the setup guide for commissioning and calibration. [Zigbee2MQTT setup](zigbee2mqtt.md)

## Set the starting readings

During installation, stop the water flow and enter the readings shown on the two mechanical meters. Provide one calibration action per meter in Home Assistant and the same operation over the USB console. Accept m³ to three decimal places and store whole litres. Pairing alone must never initialize a reading to zero.

Calibrating a meter saves the entered reading and resets its pulse count to zero. Each full closed–open–closed cycle adds the configured volume to the reading. With the default 10 L per cycle, three cycles take a cold meter from 123.456 m³ to 123.486 m³. Before calibration, the display still estimates session usage. Calibrating one meter leaves the other meter and session volumes untouched.

Apply calibration as one durable operation. Include a request ID so a retried command cannot apply the same reading again after more pulses arrive. Return the resulting reading to the caller. Treat a later correction as an explicit maintenance action because a jump or decrease can affect Home Assistant statistics.

## Notify changes and read the current state

Use one Zigbee end device with three endpoints. Endpoint 1 represents the cold dial, endpoint 2 the hot dial, and endpoint 3 the whole XIAO. Give each dial a Metering server (cluster `0x0702`) with device type water and readable, reportable `CurrentSummationDelivered`. Store the attribute in whole litres and advertise m³ with multiplier 1, divisor 1000, and three decimal places. One full cycle changes the raw attribute by the configured number of litres. [Zigbee Metering attributes](https://github.com/zigpy/zigpy/blob/dev/zigpy/zcl/clusters/smartenergy.py)

| Event | Device and Home Assistant behavior |
| --- | --- |
| A reed opens or closes | Update the local session estimate. On a completed cycle, update the absolute total, pulse count, and Zigbee session volumes. Configure reporting for a one-pulse change and no intentional minimum delay. |
| A report is lost or duplicated | A later absolute reading reconciles the total. Home Assistant stores the reported value. A duplicate leaves the total unchanged. |
| Home Assistant starts or requests a refresh | Read both metering attributes, battery status, and the latest session volumes. A battery-powered sleepy device answers at its next parent poll. |
| The radio reconnects | Publish both latest readings and session state. Consumption during the outage appears in the totals. The individual pulse times during that outage will be unavailable in Home Assistant history. |

Expose two Home Assistant water sensors in m³ with stable identities and state class `total_increasing`. Expose the cold, hot, and combined session litres as separate readings that may decrease between sessions. Both meter endpoints use the same custom cluster (`0xFC10`) for calibration, pulse count, and last-session litres. Endpoint 3 provides device identity, battery voltage, time synchronization, and combined last-session litres. Verify that both absolute totals are eligible for the Home Assistant water dashboard. [Endpoint and cluster reference](zigbee2mqtt.md#endpoints-and-clusters) · [Home Assistant water dashboard](https://www.home-assistant.io/docs/energy/water/)

For ZHA, use a device quirk if discovery labels the m³ entities as generic volume or does not expose the custom fields. For Zigbee2MQTT, provide a device converter that maps both endpoint reports, handles explicit reads, and exposes the calibration and time commands. In either integration, verify that a read of one meter cannot overwrite the other meter's entity. [ZHA metering sensors](https://github.com/zigpy/zha/blob/dev/zha/application/platforms/sensor/__init__.py) · [Zigbee2MQTT converter guide](https://www.zigbee2mqtt.io/advanced/more/external_converters.html)

## Define a water-use session

A session spans both meters. The first accepted contact edge starts it. Every edge restarts the shared inactivity timer. The display splits each cycle using the closed percentage for that meter. The defaults are 10 L per cycle, 40% closed and two minutes of inactivity. Use a monotonic timer so a time correction from Home Assistant cannot close a session early. If a pulse arrives at or after the deadline, close the old session first and start a new one.

While water is flowing, the display shows the cold and hot litres in the current session. Each completed cycle updates the session volumes over Zigbee. When the inactivity timer expires, the firmware saves the final volumes and requests a display refresh. The next pulse starts a new session. At the default rate, two cold pulses and one hot pulse produce 20 L cold and 10 L hot.

## Display, time, and battery

![A current session showing 20 L cold and 10 L hot, with lifetime readings in the footer](display-preview.png)

A red `dev` label between the clock and power reading means USB was connected at startup. It stays visible after you unplug USB. Starting the board on battery leaves that space blank for the whole run.

The header shows local date and time to the minute, the current power source, a segmented battery icon, and estimated charge. The power field shows `CHG USB` while USB is present and the charger indicates charging. With USB present and the charge signal released, it shows `USB`. The charger can leave that signal released during a later top-up. On battery alone, the header shows the measured cell voltage rounded to 0.01 V. The battery icon turns red below 20%. At 20% and above, or with an unknown level, it stays black. Cable and charge-status changes request a refresh at the usual rate. [BQ25101 charge indication, section 8.3.2](https://www.ti.com/lit/ds/symlink/bq25101.pdf#page=15)

The XIAO reads Zigbee LocalTime on join and hourly. Home Assistant can also send local civil seconds through Zigbee2MQTT. The display shows `no time` until the first sync. An asterisk marks a clock that last synchronized more than two hours ago. [Time setup](zigbee2mqtt.md#read-and-control-the-device)

The center shows **Current session** from the first pulse and **Session complete** after the inactivity deadline. Each column shows litres drained from one meter. Before the first pulse the screen shows **No session yet** and dashes. The footer shows both absolute dial readings in m³ to three decimal places. An uncalibrated dial shows **set reading**. If meter storage is unavailable, the screen shows **Storage error**.

Each accepted edge requests a redraw. During a USB debug boot, the console prints the session estimates as each edge is saved. Refreshes start at least 35 seconds apart, and a finished frame stays visible for at least 15 seconds. The display takes one snapshot for both colors. Pulses during a refresh or its waiting period count immediately and appear together in the next frame. The screen keeps its last image while idle.

The onboard divider uses P0.14 as an open-drain enable and P0.31 (AIN7) for voltage measurement. Each frame samples the voltage and estimates charge with Zephyr's default single-cell lithium-ion polymer voltage curve. The estimate can shift under load or while charging. A failed sample shows a question mark in the icon and `--%`. The USB indicator remains available even if the voltage sample fails. On battery, a failed sample shows `-- V`. Compare the displayed voltage with a multimeter when checking the installed cell. [Board wiring](wiring.md#battery-sensing)

## Pairing button and battery operation

The meter pairs and rejoins automatically. Use the external button to remove it from the network. The wiring guide lists its terminals, pull-up, press durations, and LED feedback. [External Zigbee button](wiring.md#external-zigbee-button)

Booting on USB keeps the CPU awake for debugging. Booting on battery lets the CPU sleep in System ON while the Zigbee end device polls its parent. Reed and button interrupts, the panel BUSY signal, and the session and radio timers can wake it. The panel sleeps after each refresh in either mode. [Battery test](development.md#test-on-battery-power)

## Persistence and implementation order

1. **Meter state and storage.** Give one firmware component ownership of pulse counts, calibration anchors, session state, and the last completed session. Store versioned records in a wear-levelled journal separate from Zigbee network data. Commit accepted pulses before publishing them. Restore the last complete record after reset and benchmark write endurance at maximum flow. If a power outage makes an active session's deadline unknowable, close the saved partial session and start a fresh one on the next pulse.
2. **Zigbee and Home Assistant.** Reuse the sibling XIAO Zigbee project's SDK v3.4.2, R23 add-on v2.0.0, and S140 UF2 partition layout. Keep the application below `0xE2000`. Verify storage boundaries before choosing journal pages. Implement reads, reports, calibration, the button, and time sync. [XIAO Zigbee build and partition map](../../zigbee_shell/README.rst) · [Nordic add-on release notes](https://nrfconnectdocs.nordicsemi.com/addons/ncs-zigbee/latest/release_notes/release_notes_v200.html)
3. **Display and battery.** Render a consistent snapshot from the same meter state that Zigbee reads. Validate the battery voltage and local time on the actual board. Check that pulses arriving during refresh appear in the next frame.
4. **Bench acceptance.** Start from known dial readings, operate both inputs, and check the display and both Home Assistant entities. Test pulses 119 and 120 seconds apart, a held reed, lost and duplicate reports, coordinator downtime, power loss, and network reset followed by pairing. Check that reconnecting recovers both totals and that network reset preserves the dial readings.
