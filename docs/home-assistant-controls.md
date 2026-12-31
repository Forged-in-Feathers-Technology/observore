# Dismiss devices from Home Assistant

This optional feature accepts commands from your MQTT broker. It is off in
standard downloads. It publishes nearby device names, classes and signal
strength to the broker, along with opaque selections; it does not publish
hardware addresses. A broker user allowed to publish commands can suppress
individual detections. Use a trusted broker with separate logins and ACLs.

## Build and configure

Add `boards/ha-control.defaults` after `boards/ha-mqtt.defaults` in your custom
build defaults. Keep the same board profile and other overlays used by your
current build. C5 and S3 display builds still need their existing MQTT memory
overlays. The classic ESP32 is not supported by MQTT provisioning.

Commands only work during an uplink visit. Keep the board on the dashboard
until it reports fresh controls; commands expire with their connection session.
The package records actual MQTT receipt time, including unchanged snapshots.
Wait for **Controls ready** before selecting a device. The provided scripts
refuse a control snapshot older than 15 seconds and wait
up to ten seconds for acknowledgement. A timeout is not proof of failure:
check the refreshed selection state before retrying.

1. Enable [Home Assistant packages](https://www.home-assistant.io/docs/configuration/packages/)
   if you do not already use them. Copy
   [`device-controls.yaml`](../home-assistant/packages/device_controls.yaml)
   into your packages directory, then restart Home Assistant.
2. Find the board's discovered **Device controls** sensor. Put its entity ID in
   the **Observore control entity** helper. Use the actual entity ID shown in
   Home Assistant; area and device renaming may affect its name.
3. Add the supplied [manual dashboard card](../home-assistant/dashboards/device-controls.yaml).
4. Choose a device and a duration, then press **Dismiss selected Observore
   device**. Wait for the acknowledgement notification. **Undo selected
   Observore ignore** removes that feature's rule, not an independent rule
   created in the console.

The package controls one node. For more nodes, copy it with distinct helper,
script and automation IDs and update the references in each copy and card.
The original household dashboard continues working without this package.

## Temporary versus persistent

Temporary dismissals last 15 minutes, one hour (default), or eight hours.
They use exact addresses, end on expiry or reboot, and never write to flash.
When they end, future sightings may be detected again; removed sightings are
not reconstructed. Up to 16 temporary dismissals are stored.

For a permanent decision, enable **Advanced persistent ignore**, read the
warning, and press **Prepare persistent Observore ignore**. Confirm within
30 seconds while the same device is selected and the board is online. Both
firmware confirmation and the dashboard confirmation are required by the
provided flow. Turning Advanced off hides the controls; it does not undo an
existing rule. Reconnects cancel pending firmware confirmations.

Persistent ignores suppress only the selected address until undone. They
survive reboot and firmware updates, including a build without these controls;
re-enable the feature to undo them from HA. They do not call the console's
whole-room **Set baseline** action, and never create class, vendor, name or
fingerprint rules. A tracker or hunter device can be silenced by this explicit
choice too. Rotating addresses can return as new devices. Up to 16 persistent
entries are stored separately from console rules and remain selectable for
Undo after reboot. Console Clear ignores does not clear this separate store.

The device list is bounded to 16 selections. Existing ignores occupy slots so
they remain reversible; when full, undo an entry to make room for another.
Only sightings from the last 30 seconds are offered for new suppressions.

## Broker ACLs and protocol

For node `observore_12345678`, the node account needs publish permission for
its normal discovery/state topics and these control topics:

- Write `<discovery-prefix>/sensor/observore_12345678/control/config` (retained discovery).
- Write `observore/observore_12345678/control/state` (not retained).
- Read `observore/observore_12345678/control/set`.

Only the trusted HA account should write the `/control/set` topic. MQTT does
not convey the publisher's identity to the node. Authentication and ACLs belong
to the broker; the session value is a freshness check, not a credential.
Use TLS with a verified broker certificate where the network is not trusted.
The feature does not configure broker ACLs for you.

State carries `session`, `next_sequence`, `result_sequence`, `result`,
`confirmation`, `confirm_selection`, `command_topic`, `choices`, and a `signals`
object mapping currently heard selection IDs to RSSI in dBm. A choice is
`<opaque ID> | <class> | <label> | <active/dismissed/persistent>`. These IDs
change across connections. Device names are untrusted labels, never commands.

Send a non-retained JSON object with integer `session`, `sequence`, `selection`,
`duration`, and string `action` (`dismiss`, `undo`, `prepare`, `confirm`). Use
`next_sequence` from the current snapshot; confirmation additionally echoes
`confirmation` from a successful prepare. Duration is in seconds for dismissal
and zero otherwise. The node rejects retained, oversized, malformed, stale and
out-of-order requests. QoS duplicates of the latest accepted sequence are
acknowledged without reapplying them. A full input queue drops a request, so
clients must check acknowledgement rather than assume success.

## Validation

Host tests exercise temporary expiry, exact matching, independent persistent
ownership, bounded storage and callback/executor behavior through a fake broker.
Run `make -C test test` and `bash test/control-test.sh`; the second uses cJSON
from `IDF_PATH` (defaults to `~/esp/esp-idf`). Actual HA package loading, broker
ACLs and end-to-end behavior on hardware still require a deployment trial.

The package uses the documented [MQTT publish action](https://www.home-assistant.io/integrations/mqtt/),
[dropdown helpers](https://www.home-assistant.io/integrations/input_select/) and
[scripts](https://www.home-assistant.io/integrations/script/).
