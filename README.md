# Huawei_SUN2000_ESP32_bridge

Read a Huawei SUN2000 solar inverter in Home Assistant with an ESP32-S3 Feather plugged into a Raspberry Pi over USB. The Feather joins the inverter's built-in Wi-Fi hotspot, and the Pi sees the Feather as a USB Ethernet adapter. A USB data cable carries power and data.

This setup needs no Ethernet run to the inverter, Huawei Smart Dongle for the bridge, or second Wi-Fi adapter on the Pi. The Pi can use its usual home-network connection. Run the script, plug the ESP32 into the Pi, start reading solar data.

```text
Home Assistant on Raspberry Pi  ── USB-C (CDC-NCM) ── ESP32-S3 Feather  ── Wi-Fi ── SUN2000 inverter
Pi USB address: 172.31.246.2/30                       172.31.246.1:6607             192.168.200.1:6607
```

The firmware forwards a single Modbus TCP connection. The [Huawei Solar integration](https://github.com/wlcrs/huawei_solar) reads the registers and creates the Home Assistant entities.

## Known working setup

- Adafruit Feather ESP32-S3 connected to a Raspberry Pi running Home Assistant OS
- Huawei SUN2000-5KTL-L1, firmware `V200R001C00SPC151`, connected via its `SUN2000-…` hotspot
- Huawei Solar custom integration 2.3.4
- Verified in Home Assistant with inverter active power, daily yield, PV string voltage/current, and optimizer count

Other SUN2000 models and firmware may expose Modbus differently. The Pi must detect the Feather as a CDC-NCM network interface.

## 1. Build and flash the Feather

Use [ESP-IDF 5.5.2](https://docs.espressif.com/projects/esp-idf/en/v5.5.2/esp32s3/get-started/index.html). In an ESP-IDF shell, clone this repository, enter its directory, and run:

```sh
idf.py set-target esp32s3
idf.py menuconfig
```

Open **Huawei USB Modbus bridge** and set the inverter's full `SUN2000-…` Wi-Fi name and the hotspot password. The firmware defaults to `192.168.200.1:6607` on the inverter side. If your inverter uses port `502`, change **Inverter TCP port**. The Home Assistant side always uses `6607`.

Connect the Feather to the build computer using a USB data cable. Hold **BOOT**, press and release **RESET**, then release **BOOT**. Use the serial port that appears.

```sh
idf.py -p /dev/cu.usbmodemXXXX flash
```

Replace the example port with your board's port. On Linux it may be `/dev/ttyACM0`. Press **RESET** if the board stays in bootloader mode. To flash again later, use the same BOOT and RESET sequence.

The Wi-Fi credentials are compiled into the binary. Keep your local `sdkconfig`, build logs that contain settings, and configured firmware out of GitHub.

## 2. Give the Pi's USB interface an address

Plug the Feather into a USB host port on the Pi. In Home Assistant OS, go to **Settings → System → Network** and select the wired interface that appears when the Feather is connected. Its Linux name depends on the USB port and can look like `enp1s0u1u1`. Unplug and reconnect the Feather if you need to identify it.

Set that interface's **IPv4** mode to **Static** and enter the following.

| Setting | Value |
| --- | --- |
| Address | `172.31.246.2/30` |
| Subnet mask, if the UI uses a separate field | `255.255.255.252` |
| Gateway and DNS | Leave blank |

If the UI rejects the setting, use Home Assistant's [Terminal & SSH app](https://www.home-assistant.io/common-tasks/os/#installing-and-using-the-ssh-app). Replace `USB_INTERFACE` with the Feather's interface name.

```sh
ha network info
ha network update USB_INTERFACE --ipv4-method static --ipv4-address 172.31.246.2/30
ping -c 3 172.31.246.1
```

If Supervisor reports that a gateway cannot be set without an address, retry with the CLI command above, which supplies the address in CIDR notation and omits the gateway. For persistent configuration through NetworkManager, see the [Home Assistant OS networking guide](https://contributors.home-assistant.io/os/operating-system/networking/#with-nmcli-on-the-host).

## 3. Add Huawei Solar in Home Assistant

Install [`wlcrs/huawei_solar`](https://github.com/wlcrs/huawei_solar#installation) through HACS or follow that project's manual installation steps. Restart Home Assistant, then go to **Settings → Devices & services → Add integration → Huawei Solar** and select the network connection.

| Setting | Value |
| --- | --- |
| Host | `172.31.246.1` |
| Port | `6607` |
| Add slave ID | `0` |
| Elevate permissions | Off for basic monitoring |

Open the inverter's **Active power** history and check for new readings. The Pi has address `.2` on the USB link, while Home Assistant connects to the Feather at `.1`.

## Troubleshooting

| Symptom | Check |
| --- | --- |
| No new wired interface on the Pi | Try a known USB data cable and another Pi host port. On Linux, check whether the device attaches to the `cdc_ncm` driver. |
| Ping to `172.31.246.1` fails | Verify that the static address is on the Feather's interface. If the USB subnet overlaps an existing network, update the USB address constants in `main/bridge.c` and the Pi's address together. |
| TCP connects, but Huawei Solar receives no data | TCP can connect to the Feather before the inverter replies. Check hotspot credentials and range, test while the inverter is awake, close any open FusionSolar Device Commissioning session, and try one slave ID at a time. Try `1` if `0` fails. Check the inverter-side port for your firmware. |
| Modbus stopped working after a restart | Disable Huawei Solar, unplug the Feather for a few minutes, then reconnect it and re-enable the integration. This gives the inverter time to release a stale connection. |

The firmware logs to UART0 at 115200 baud. A 3.3 V USB-to-UART adapter connected to the Feather's TX and GND can show whether the Feather received an address from the inverter and whether the upstream TCP connection failed.

## References

- [Huawei Solar guide to connecting to the inverter hotspot](https://github.com/wlcrs/huawei_solar/wiki/Connecting-to-the-inverter#connect-to-the-inverter-ap-sun2000-serial_no-wifi)
- [Espressif ESP-IDF USB CDC-NCM example](https://github.com/espressif/esp-idf/tree/v5.5.2/examples/peripherals/usb/device/tusb_ncm)
