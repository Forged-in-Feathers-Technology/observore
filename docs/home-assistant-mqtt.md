# NanoESP32-C6 and Home Assistant

The MuseLab nanoESP32-C6 v1.0 profile targets a 16 MB board with native USB,
a BOOT button on GPIO9 and an addressable LED on GPIO8. This is a local
build. The XIAO C6 image uses different pins. The standard release omits MQTT
and both mesh transmitters.

## Build

Use a fresh build directory with the project's ESP-IDF environment active.
Back up any existing firmware first. On first boot the encrypted settings
store permanently provisions an eFuse HMAC key in block 5. Check that block
is unused before bringing up a new board.

```sh
idf.py -B build-nano -DSDKCONFIG="$PWD/build-nano/sdkconfig" \
  -DSDKCONFIG_DEFAULTS='sdkconfig.defaults;boards/nanoesp32-c6.defaults;boards/mesh-tx.defaults;boards/mesh-census.defaults;boards/ha-mqtt.defaults' \
  set-target esp32c6 build
```

Confirm the board and port before flashing. Use the same build directory
and SDKCONFIG for subsequent builds. For the mesh, follow the
[household setup](mesh.md). BLE warnings can reveal the sender's presence
and configured position. MQTT works independently of the mesh.

## Connect to Home Assistant

1. Configure the [MQTT integration](https://www.home-assistant.io/integrations/mqtt/)
   with discovery enabled. Use a dedicated broker login. Port 8123 serves the
   Home Assistant web interface. The broker typically uses 1883 or 8883.
2. Join Wi-Fi and wait for an uplink visit. On a trusted LAN, run the command
   below, replacing the hostname with the broker's name. Use the node's IP
   if multicast DNS does not cross your network. The helper prompts for
   credentials. An optional `--credentials` file must be readable only by
   its owner and contain the MQTT username and password on separate lines.
3. In **Settings → Devices & services → MQTT → Devices**, look for Observore.
   Use the same discovery prefix on the node and Home Assistant. The default
   is `homeassistant`.

```sh
python3 tools/configure_mqtt.py observore-nano.local --broker broker.example.org --tls
```

The console uses HTTP, including for setup. Use a trusted network even
when enabling TLS for the separate broker connection. With `--tls` the node
checks the broker's certificate against its built-in CA bundle. Without it,
broker credentials and readings travel in plaintext. The broker credentials
are saved in the Nano's encrypted NVS. Disable publishing and clear them with
`python3 tools/configure_mqtt.py observore-nano.local --disable`. Disabling
leaves existing retained discovery records on the broker.

## What gets published

A persistent random device ID groups four sensors. Allow the device to publish
to `homeassistant/sensor/observore_<id>/+/config` and
`observore/observore_<id>/state`. Only discovery is retained. Each live sample
contains score, alert level, device count and trusted warning count. No scanned
names, radio addresses, positions or household secrets are included.

The board leaves Wi-Fi during patrol. It sends a fresh sample upon connecting
to the broker and every 30 seconds while connected. Sensors expire after three
configured patrol plus uplink cycles without an update. A broker outage can
therefore leave the last reading visible for several minutes.
