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

For the Waveshare 1.43 and 1.85 displays, substitute the matching board
defaults, append `;boards/ha-s3-display.defaults` to the defaults list and
choose the esp32s3 target. Give each board its own build directory.
The overlay puts Bluetooth allocations in external RAM and reduces the
static Wi-Fi buffer counts. The classic ESP32 displays remain mesh-only
because the broker configuration requires encrypted storage.

For the NM-CYD-C5, choose the esp32c5 target and append
`;boards/ha-nm-cyd-c5.defaults`. Without it, the board runs too low on
internal memory to reach the broker.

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

A persistent random ID groups all sensors for one board. Allow the device to publish
to `homeassistant/sensor/observore_<id>/+/config` and
`observore/observore_<id>/state`. Only discovery is retained. The original score,
alert level, device count and trusted warning entities keep their IDs.

The development build publishes 29 sensors, plus battery percentage on
boards with battery sensing. It reports device counts for all 14 classified
categories, disabled monitors, uptime, firmware and update availability.
Update status stays unknown until a check succeeds. A battery without a
valid reading reports null.

**Warning sources** shows distinct active sender IDs. **Active warnings**
includes both signed and unsigned entries. A trusted warning requires a valid
household signature. A silent peer may have nothing to report. Census
entries and household identities describe the local census. Quieted and
dampened counts show its effect on nearby devices. The contribution from
peer warnings appears separately as score from peers.
**Reason** names what is raising the score, heaviest first, such as
`Flipper Zero, lingering device`. The words come from the firmware's own
tables, and switched-off monitors and household devices are left out. When
warnings from other nodes add to the score, it says so too.
Samples omit scanned names, radio addresses, positions and household secrets.

The board leaves Wi-Fi during patrol. It sends a fresh sample upon connecting
to the broker and every 30 seconds while connected. Sensors expire after three
configured patrol plus uplink cycles without an update. A broker outage can
therefore leave the last reading visible for several minutes.

## Faster alerts

A node normally reports at its next uplink visit, up to two minutes of patrol
away. To have it join early when the alert level rises or something serious is
newly seen, append `;boards/early-uplink.defaults` to the defaults list. It
also speeds up push notifications, with or without Home Assistant.

Serious means a camera, tracker, smart glasses, drone, plate reader, body
camera, attack tool, deauthentication flood or tailing device. An early visit
waits for at least 30 seconds of patrol and happens at most once every 10
minutes, so a busy room falls back to the ordinary schedule. Someone nearby
could use up that allowance deliberately, but no more than that. A failed join
still backs off as usual.

The trade: a little less Wi-Fi listening, and someone watching the radio can
see the node join shortly after their device appears.

## Add the household dashboard

![Home Assistant household dashboard reporting from four rooms](images/ha-household-live.png)

*A live Home Assistant installation showing household status, detection counts
and current sightings across four rooms.*

1. In Home Assistant, set an **area** on each Observore device. Rows are
   labelled by area, so this is how a board gets its location.
2. Go to **Settings > Dashboards > Add dashboard**, choose an empty dashboard,
   open it, then **Edit > Raw configuration editor**.
3. Paste in [`observore.yaml`](../home-assistant/dashboards/observore.yaml)
   and save.

It needs no add-ons and no entity IDs. New boards appear on their own. The
first card lists every board with alerting boards first, and marks one that
has stopped reporting as **Not reporting**, never as clear. **At a glance** is a
grid of icons showing what each location sees, with ⚫ where there is no
reading. **Seen now** lists every category by name, including those the grid
leaves out.

## Set a room alert

Copy the [threshold blueprint](../home-assistant/blueprints/automation/observore/threshold.yaml)
to `config/blueprints/automation/observore/threshold.yaml` on the Home
Assistant server. Reload automations, create an automation from **Observore
sensor threshold**, and choose a numeric sensor and actions. An upper limit
of 5 triggers at a score of 6 or higher. A limit of 0 on Drones triggers
when the count rises from zero. The automation fires on a crossing and
does not repeat for every high sample. This leaves the board's own scoring
rules unchanged. A brief event between uplinks can be missed.

## More automations

Install these the same way as the threshold blueprint, into the same folder.

**[Silent sensor](../home-assistant/blueprints/automation/observore/silent-sensor.yaml)**
tells you when a board stops reporting. Pick one sensor from each board. Home
Assistant marks it unavailable after three patrol-and-uplink cycles, and the
blueprint then waits 10 more minutes by default. A broker or network outage
silences every board at once, so expect one alert for each. A board that is
already silent when Home Assistant starts or automations reload may not be
reported until it has been seen again.

**[Nobody home](../home-assistant/blueprints/automation/observore/nobody-home.yaml)**
runs actions when a chosen count rises while the house is empty, for example a
push notification for Cameras or Trackers. It needs at least one person with a
presence tracker in Home Assistant, because it reads `zone.home`. It compares
counts, so one device leaving as another arrives goes unnoticed, and so does
anything that was already there when you left. It adds an alert and changes
nothing on the boards.

## Optional device controls

Custom builds can enable [individual device dismissals and persistent ignore](home-assistant-controls.md).
They require a separate build option and broker ACLs; standard downloads do not
accept these commands.
