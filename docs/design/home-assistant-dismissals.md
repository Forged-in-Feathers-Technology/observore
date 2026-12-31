# Home Assistant device dismissals

Status: implemented behind CONFIG_OBSERVORE_HA_CONTROL; hardware/HA deployment
trial pending. See ../home-assistant-controls.md for the implemented protocol.

## User flow

A separate build option, off by default and dependent on MQTT, exposes a
bounded list of currently flagged local devices. Each entry has a session-local
opaque ID, class, advertised name and signal strength. Hardware addresses are
not published. A user selects an entry and dismisses it for one hour. Undo
removes only the dismissal created by this feature.

An optional duration selector can offer 15 minutes, one hour and eight hours.
One hour is the proposed default, not a firmware setting implemented today.
Temporary dismissals live in RAM and end on expiry or reboot.

An Advanced toggle reveals **Always ignore selected device**. A warning says
that future detections of this address will be suppressed until undone and
that rotating addresses can return as new devices. A second explicit action
confirms the choice. Selection changes, reconnects and a short confirmation
timeout cancel pending confirmation. The UI must display the selected device
and the effect before confirmation.

This persistent action is an exact-address rule. It does not call the console's
whole-room Set baseline API and does not generate name, fingerprint, vendor or
category rules. Persistent entries remain listed and reversible. Undo must not
remove an equivalent rule that existed before the Home Assistant action.

## Firmware boundaries

- Add a bounded temporary exact-address table, separate from persisted mute
  rules. Match it in detection and table-sweep paths, using monotonic deadlines.
  Expiry permits future sightings to be detected again; it cannot recreate old
  sightings removed from the tracking table.
- Perform mutations from the main loop. MQTT callbacks only assemble bounded
  input and queue it; account for fragmented MQTT events and queue saturation.
- Reject retained commands, invalid lengths, unknown operations, stale IDs,
  expired selections, invalid durations and commands from an earlier session.
  Bind commands to a fresh connection/session token and reject duplicates.
- Commands and device lists are not retained. Publish explicit command results;
  do not show a successful dismissal before firmware confirms it.
- Publish only a bounded candidate list. IDs are random handles, not hashes of
  addresses. Invalidate handles when slots are reused or a device disappears.
- Keep broker ACL guidance explicit: the node publishes state and subscribes
  only to its own command topic; only the trusted HA account publishes commands.
  The node cannot infer the publisher's identity from an MQTT payload.
- Retain all existing protected-class handling. An exact-address suppression
  can still hide a serious detection: confirmation must identify its class.

## Home Assistant integration

First verify which stock MQTT discovery entities and dashboard controls can
provide selection, expiry, results and confirmation. A native MQTT button alone
does not enforce a confirmation dialog. Ship dashboard/script YAML if needed;
firmware confirmation must remain required even when a caller bypasses the UI.
Document that actions wait for the next uplink window and can time out if the
node leaves Wi-Fi. Do not promise immediate commands during patrol.

## Verification before release

Host tests cover expiry boundaries, reboot semantics, full tables, independent
persistent rules, protected classes, stale handles, replay/duplicate commands,
fragment assembly and rejection of retained input. Check build-option-off
behavior and all board profiles, with enabled builds on the constrained C6.

Hardware checks cover discovery, reconnects, dismissal and expiry, persistent
confirmation and undo, broker restart, and continued detection/reporting.
Measure internal heap and ensure command processing does not interrupt patrol.
