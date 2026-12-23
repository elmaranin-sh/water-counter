# Use the counter with Home Assistant ZHA

The [Python quirk](../zha/xiao_water_dual.py) matches manufacturer `DIY` and model `XIAO-WaterDual`. It uses ZHA directly. The existing Zigbee2MQTT converter remains available for separate installations.

1. Copy `xiao_water_dual.py` into the existing custom quirks directory on Home Assistant. If you have none, create `/config/custom_zha_quirks/` and merge this setting into `configuration.yaml` under the single `zha` section.

   ```yaml
   zha:
     custom_quirks_path: /config/custom_zha_quirks
   ```

2. Restart Home Assistant. On an already paired meter select **Reconfigure** on its ZHA device page. Keep the saved pairing. To update the quirk, replace the file in place, restart Home Assistant and reconfigure.
3. For a new meter only, open joining in ZHA and power the module. Wait for the interview and close joining. For migration from another network, see the [USB procedure](development.md#move-to-another-zigbee-network-over-usb).
4. Confirm that there is one cold and one hot water total. Compare them to the dial readings or USB `meters`. An uncalibrated meter has an unknown total. Use the cumulative water sensors for the Energy dashboard.

## Controls and readings

| Endpoint | Cluster | Entities |
| --- | --- | --- |
| 1 cold, 2 hot | Metering 0x0702 | Attribute 0 is litres. Each total is displayed in m³ to three decimal places, with water device class and total-increasing state class. |
| 1 cold, 2 hot | 0xFC10 | Session litres, pulse count and calibration for that dial. |
| 3 | 0xFC11 | Combined session litres, battery voltage and estimated percentage, litres per cycle, cold and hot closed percentages, session timeout in seconds. |
| 3 | 0xFC11, attribute 0x0008 | Transmit power in dBm, signed 8-bit, readable, writable and reportable from firmware 1.0.12. |
| 3 | Basic and Time | Read `sw_build_id` for the installed version. The device requests local time from the coordinator. |
| 4, signed variant only | OTA client | Native firmware update entity. Image availability depends on the configured provider. |

**Calibration resets that dial’s pulse count.** Stop the flow and enter the physical dial reading in m³ only for a new meter or a deliberate correction. The command reads the current calibration revision before sending a new one. Check the reading and count before repeating a command whose reply timed out. Changing the litres per cycle affects future cycles. The closed percentages affect the display's partial-cycle estimates.

The quirk requests the current readings at startup and configures reports on changes with a one-hour maximum interval for custom telemetry. Check the raw values in **Manage Zigbee device** if a sensor stays unknown. Verify one real cycle on each input after installation and check again after a Home Assistant restart.

## Transmit power

After updating the quirk, restart Home Assistant and reconfigure the paired device. Under **Configuration**, **Transmit power** offers −8, −4, 0, +4 and +8 dBm. The default is +8 dBm. Leave it there until you have tested report delivery at the final location. Lower one step at a time and check delivery from each meter and after a restart. A received beacon measures the opposite direction.

The firmware applies the same level to channels 11–26 before joining and keeps it during retries. A write accepts the request first. The device saves it only after reading back all channel settings from ZBOSS. To restore range locally, boot with USB connected, run `zigbee tx 8`, then `zigbee status`. Wait for `committed 8 dBm, verified mask 0x07fff800, ready`. This preserves pairing, calibration and counters. The USB command accepts all five levels.

## Offline verification

Run `python3.13 tests/test_zha.py` with `zha==2.5.2`, `zigpy==2.5.2` and `zha-quirks==2.5.1`. The simulation covers both endpoint layouts, unrelated model isolation, entity counts, units, invalid values, startup reads, reporting and serialized commands. Installation, coordinator traffic and dashboard behavior still need live verification.
