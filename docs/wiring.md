# XIAO nRF52840 Sense wiring

Disconnect power before wiring the display, meters, or external button. Use the D0–D10 labels on the XIAO header. [XIAO pinout image](xiao.png)

## E-paper display

| Display | XIAO | Signal |
| --- | --- | --- |
| VCC | 3V3 | Regulated power |
| GND | GND | Common ground |
| BUSY | D0 | High during refresh |
| RES / RST | D1 | Display reset |
| DC | D2 | Command or data |
| CS | D3 | Chip select |
| SCL / CLK | D4 | SPI clock |
| SDA / DIN | D5 | SPI MOSI |

With the component side facing you and USB at the top, the six display signals occupy D0–D5 on the left. Display power, the Zigbee button and both meter inputs are on the right. D6 and D10 are spare. The display uses write-only hardware SPI in mode 0 at 2 MHz. The application uses the panel initialization and two-color update sequence from the STM32 namur-water-counter project.

The WeAct GDEY0213Z98 panel uses an SSD1680 controller and has 122 × 250 pixels. The pinout image shows the front header with USB at the top.

## Meter inputs and Zigbee button

Wire each switch between its signal pin and XIAO GND.

| Switch | Signal pin | Other terminal | Pull-up |
| --- | --- | --- | --- |
| Hot meter dry reed contact | D8 (P1.13) | GND | 100 kΩ from D8 to 3V3 |
| Cold meter dry reed contact | D9 (P1.14) | GND | 100 kΩ from D9 to 3V3 |
| External Zigbee pushbutton (normally open, momentary) | D7 / RX (P1.12) | GND | Internal GPIO pull-up enabled by firmware |

For an existing installation, move the hot and cold reed wires and their pull-ups to D8 and D9 before powering the board with the new firmware. Connect all six display signals in the order shown above. [Seeed board pinout](https://wiki.seeedstudio.com/XIAO_BLE/)

### Pull-ups and battery current

A pull-up connects an input pin to 3V3 through a resistor. With the switch open, both ends of the resistor sit near 3.3 V. The pin reads high and only leakage current flows. Closing the switch grounds the pin. It reads low, and the full 3.3 V now appears across the resistor. This holds even while the CPU sleeps.

| Pull-up | Current with the switch open | Current with the switch closed to GND at 3.3 V |
| --- | --- | --- |
| External 100 kΩ on each meter | Leakage only | 3.3 V / 100 kΩ = 33 µA per closed reed |
| Internal GPIO pull-up on the button | Leakage only | 3.3 V / 13 kΩ ≈ 254 µA typical (206–300 µA across the specified range) |

Nordic specifies 13 kΩ typical for the internal pull-up, with a range of 11–16 kΩ. The button draws that current only while held. A water meter can stop with its reed closed for hours. Both closed reeds together draw about 66 µA with the fitted 100 kΩ resistors. [Nordic GPIO electrical specification](https://docs.nordicsemi.com/r/bundle/ps_nrf52840/page/gpio.html)

**USB bench use.** Starting with 1.0.9, a USB debug boot enables internal pull-ups on D8 and D9 so an unconnected module can be tested without floating meter inputs. This lasts until reset. Battery boots still require the external resistors.

**Option for wiring without external resistors on battery.** Change the GPIO flags for both `hot-gpios` and `cold-gpios` under `zephyr,user` to `(GPIO_ACTIVE_LOW | GPIO_PULL_UP)` in the board overlay. Build and flash that firmware before removing the two external resistors. Keep each reed connected between its signal pin and GND. Each closed reed will then draw about 254 µA. [Board overlay](../boards/xiao_ble_nrf52840_sense.overlay)

### External Zigbee button

The D7 pull-up stays enabled in System ON idle. Pressing the button grounds D7, and GPIO SENSE wakes the CPU on that first press. The firmware debounces the switch for 20 ms and acts on release. The firmware disables UART0 so D7 can serve as the button input. The debug console uses USB and is available after a USB-powered boot.

Starting with firmware 1.0.8, the meter pairs and reconnects automatically. The display shows the current Zigbee state.

| Display | What the meter does |
| --- | --- |
| `pairing` | A new meter searches for an open network. Enable joining on the intended network. The green LED flashes when a retry starts. The delay after a completed attempt is at most one minute. |
| `rejoining` | The meter retries its saved network. Leave permit-join closed. After a failed attempt, the delay doubles from five seconds up to five minutes. Once the delay exceeds two minutes, the meter also tries a Trust Center rejoin. |
| `joined` | The meter has joined the network. The green LED lights for one second on connection. |
| `leaving` | Starting with 1.0.9, the meter waits for the stack to confirm removal. Leave the power on. |
| `reset pending` | Starting with 1.0.10, a deliberate removal failed while disconnected. Restart once to clear Zigbee storage and start pairing. |
| `offline` | After removal, the meter waits for the next boot before it searches for an open network. |

[Move to another network without D7 using USB](development.md#move-to-another-zigbee-network-over-usb).

To remove the meter from the network, hold D7 until the green LED lights steadily at 10 seconds, then release it. This clears the Zigbee network settings and preserves meter readings and calibration. Short presses have no effect. To pair again, enable permit-join on the intended network and restart the meter.

## Battery sensing

For battery power, use a protected, rechargeable single-cell LiPo rated 3.7 V nominal and 4.2 V fully charged. With power disconnected, wire a battery connector to the underside battery pads. Match positive and negative to the markings on your XIAO Sense before plugging in the cell. The display stays connected to the regulated 3V3 output. [Seeed board pinout](https://wiki.seeedstudio.com/XIAO_BLE/#hardware-overview)

The XIAO measures battery voltage through its onboard divider. The firmware pulls P0.14 low and samples P0.31 (AIN7). The ADC measures the divided voltage. The firmware multiplies the result by 1510/510 to recover the cell voltage.

The BQ25101 charger shares its active-low CHG output with the charge LED and P0.17. With USB power present, the firmware reads P0.17 as an input with a pull-up. On battery alone it leaves the input disconnected. These signals use onboard connections. [XIAO schematic, sheet 3](https://files.seeedstudio.com/wiki/XIAO-BLE/Seeed_Studio_XIAO_nRF52840_PDF.pdf#page=3)

## Counting and wake behavior

The XIAO samples USB power at startup. USB selects debug mode with the CPU awake and the USB serial console enabled. Battery alone selects production mode with the USB console off. The CPU sleeps in System ON between GPIO interrupts, timers, and radio events. The selected mode lasts until reset. Plugging in or unplugging USB while the battery keeps the board running requests a header refresh. When joined, the sleepy Zigbee end device requests a one-second long poll interval. It puts the display to sleep after each refresh. The panel retains its image when power is removed.

The inputs debounce each transition for 20 ms. A full closed–open–closed cycle adds 10 L by default. The display estimates session usage at both edges using each meter’s closed percentage. A contact held open or closed adds nothing further. At startup, the firmware reads each contact as its starting state. The inputs work independently, including during a display refresh. After a USB debug boot, the console prints a line for each saved edge on D8 or D9. Run `meters` for a snapshot of the calibrated dial readings, cycle counts and session usage. The firmware saves accepted pulses in flash.

### System ON idle and System OFF

In System ON idle, the CPU pauses and resumes with its RAM intact. GPIO can wake it for a reed or button press. The timer can wake it after the configured inactivity interval to close a water session, even if neither reed moves again.

System OFF is the chip’s deepest sleep. A GPIO can wake it, but the firmware starts again from reset. The internal real-time counter stops, so a System OFF design would need another way to wake for the session deadline and Zigbee polls. [Nordic power reference](https://docs.nordicsemi.com/r/bundle/ps_nrf52840/page/power.html)

| Nordic test condition at 3 V and 25 °C | Typical nRF52840 current |
| --- | ---: |
| System ON idle, full RAM, GPIO port wake | 2.36 µA |
| System ON idle, full RAM, real-time counter wake using the internal RC clock | 3.16 µA |
| System OFF, full RAM retained, reset wake | 1.86 µA |
| System OFF, RAM retention disabled, reset wake | 0.40 µA |

These are chip-only figures. The build uses a 32.768 kHz crystal, and the complete meter also draws current for the board, radio polls, and display refreshes. Even one closed reed draws more through its 100 kΩ pull-up than the chip draws in these sleep tests. [Nordic sleep-current table](https://docs.nordicsemi.com/r/bundle/ps_nrf52840/page/_tmp/nrf52840/autodita/current/parameters.i_sleep.html) · [Battery test](development.md#test-on-battery-power)

Both meter pins support GPIO SENSE. For a future System OFF build, arm each open input to wake on low and each closed input to wake on high. Preserve both counts and each reed’s last confirmed state across the reset. Check the shortest open and closed intervals at maximum flow against wake and debounce time. [Nordic GPIO reference](https://docs.nordicsemi.com/r/bundle/ps_nrf52840/page/gpio.html)

The original redesign describes the reed contacts and the battery-powered counting requirements. Its prototype pin table targets the ESP32-C3. [Water counter redesign in the sibling STM project](../../../../stm/prj/namur-water-counter/docs/water-counter-redesign.md)
