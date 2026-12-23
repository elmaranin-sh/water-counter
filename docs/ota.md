# Update the water counter over Zigbee

The OTA firmware downloads a signed update into the XIAO nRF52840 Sense’s onboard QSPI flash. At restart, MCUboot verifies the signature and swaps the new application into internal flash. The first installation uses USB because the original firmware has no OTA endpoint. Use a spare XIAO for the first installation and recovery test.

## Build the current OTA release

Open an nRF Connect SDK v3.4.2 terminal in the project root and install the pinned Zigbee add-on described in the [build guide](development.md). Use the same ECDSA P-256 signing key for every release sent to a board. Its wired installer embeds the matching public key in MCUboot. Back up the key separately. For a new bench board, the commands below create a key in the Git-ignored `.keys/` directory if one does not already exist.

```sh
umask 077
mkdir -p .keys
key=".keys/bench.pem"
test -e "$key" || python3 "$ZEPHYR_BASE/../bootloader/mcuboot/scripts/imgtool.py" keygen -t ecdsa-p256 -k "$key"
python3 ota/build.py 1.0.12 "$key"
```

The nRF Connect extension uses two build directories. `build-ota/` holds the OTA build and `build-zigbee/` holds the USB-only build. Run `ota/build.py` to package a release after editing or building in the IDE. Use a higher version for each new release.

The script replaces the current release in `dist/ota/` after it verifies the signed image. This directory contains the USB installer (`water-counter-install.uf2`), the Zigbee update (`.zigbee`), and its Zigbee2MQTT index (`index.json`).

## Install release A and offer release B

1. On the spare board, start with the USB-only firmware. Pair it, calibrate both meters, generate a few pulses, and record the totals, pulse counts, settings, last session and Zigbee identity. Stop generating pulses before comparing readings.
2. Build release A, then double-tap reset and copy `dist/ota/water-counter-install.uf2` to the `XIAO-SENSE` drive. Let the board restart. Check that the display and USB console work, that both totals match, and that the board rejoins the same network.
3. Load the updated external converter using the [Zigbee2MQTT setup guide](zigbee2mqtt.md). Re-interview the device so Zigbee2MQTT discovers the OTA Upgrade client on endpoint 4. Endpoints 1, 2 and 3 still handle the cold dial, hot dial and device status.
4. Build release B with a higher version and the same key. Copy the `.zigbee` file and `index.json` from `dist/ota/` into the Zigbee2MQTT data directory beside `configuration.yaml`. Keep the firmware filename from the build. Name the index `water-counter-index.json` and add the setting below to the existing `ota` section. If you already maintain a local OTA index, add the generated entry to that index.

   ```yaml
   ota:
     zigbee_ota_override_index_location: water-counter-index.json
   ```

5. Restart Zigbee2MQTT. On the **OTA** page, check the meter for updates, then start the update. A sleepy device can also receive a scheduled update at its next query. Both releases use manufacturer code `0xFFF1` and image type `0x5743` for this private test network. [Zigbee2MQTT OTA guide](https://www.zigbee2mqtt.io/guide/usage/ota_updates.html)

## Verify the spare before migrating an installed meter

- Interrupt the download while Zigbee2MQTT shows partial progress. Restart the board and check that A still counts pulses. Restore the network and finish the transfer. The OTA client saves download progress in settings.
- After B boots, check the reported version, pairing, readings and settings. Generate one full cycle on each input and verify the configured increment on each dial. Restart again to check that B stays installed. A trial image confirms itself after successful Zigbee startup or steering and a successful meter journal read. A reset before confirmation lets MCUboot revert to the previous image.
- Double-tap reset after the radio upgrade. Verify that `XIAO-SENSE` mounts and that a combined wired installer restores the spare to working order. Recheck its readings. Keep the installed meter on its current firmware until these tests pass on the spare.

## Flash layout

| Memory | Range (end excluded) | Contents |
| --- | --- | --- |
| Internal | `0x00000–0x27000` | Factory MBR and S140 |
| Internal | `0x27000–0x37000` | MCUboot (64 KiB) |
| Internal | `0x37000–0xDA000` | Primary slot (652 KiB, including the swap sector and image metadata) |
| Internal | `0xDA000–0xE2000` | Meter journal |
| Internal | `0xE2000–0xEC000` | Hardware key, Zigbee network data and product configuration |
| Internal | `0xEC000–0xF4000` | Settings |
| Internal | `0xF4000–0x100000` | Factory UF2 bootloader and its reserved pages |
| QSPI | `0x00000–0xA2000` | Secondary slot (648 KiB) |

MCUboot uses one extra 4 KiB sector in the primary slot to move the running image during a swap. The application and MCUboot share the same partition definitions. [OTA flash layout](../ota/flash.overlay)
