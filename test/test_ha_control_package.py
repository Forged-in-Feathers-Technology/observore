"""Render the shipped package's guards and payloads without an HA installation."""
import datetime as dt
import json
from pathlib import Path
from types import SimpleNamespace
import unittest
import yaml
from jinja2.nativetypes import NativeEnvironment

ROOT = Path(__file__).resolve().parents[1]

class Controls(unittest.TestCase):
    def setUp(self):
        package = yaml.safe_load((ROOT / 'home-assistant/packages/device_controls.yaml').read_text())
        self.steps = package['script']['observore_device_command']['sequence']
        self.now = dt.datetime.now(dt.timezone.utc)
        self.choice = '7 | hunter | test device | active'
        self.helpers = {
            'input_text.observore_control_entity': 'sensor.controls',
            'input_select.observore_device': self.choice,
            'input_select.observore_dismiss_duration': '1 hour',
            'input_boolean.observore_advanced': 'off',
            'input_boolean.observore_ignore_prepared': 'off',
            'input_text.observore_controls_received_topic': 'observore/test/control/state',
            'input_datetime.observore_controls_received': self.now.isoformat(),
        }
        self.attrs = dict(session=11, next_sequence=2, choices=[self.choice],
                          confirmation=55, confirm_selection=7, command_topic='observore/test/control/set')
        self.updated = self.now
        outer = self
        class States:
            def __call__(self, key): return outer.helpers.get(key, 'unknown')
            def __getitem__(self, key): return SimpleNamespace(last_updated=outer.updated)
        self.env = NativeEnvironment()
        self.env.filters['to_json'] = json.dumps
        self.env.globals.update(as_timestamp=lambda v, default=0: v.timestamp() if isinstance(v, dt.datetime) else dt.datetime.fromisoformat(v).timestamp(), states=States(), state_attr=lambda entity, key: self.attrs.get(key),
            has_value=lambda entity: entity == 'sensor.controls', now=lambda: self.now,
            is_state=lambda entity, value: self.helpers.get(entity) == value)

    def context(self, operation='dismiss'):
        values = {'operation': operation}
        for key, template in self.steps[0]['variables'].items():
            values[key] = self.env.from_string(str(template)).render(**values)
        return values

    def blocked(self, operation='dismiss'):
        return self.env.from_string(self.steps[1]['if']).render(**self.context(operation))

    def test_temporary_payload_and_nonretention(self):
        self.assertFalse(self.blocked())
        action = self.steps[3]
        self.assertEqual(action['action'], 'mqtt.publish')
        self.assertIs(action['data']['retain'], False)
        body = self.env.from_string(action['data']['payload']).render(**self.context())
        if isinstance(body, str): body = json.loads(body)
        self.assertEqual(body, dict(session=11, sequence=2, selection=7, action='dismiss', duration=3600, confirmation=55))

    def test_offline_and_stale_selection_refused(self):
        self.helpers['input_datetime.observore_controls_received'] = (self.now - dt.timedelta(seconds=16)).isoformat()
        self.assertTrue(self.blocked())
        self.helpers['input_datetime.observore_controls_received'] = self.now.isoformat()
        self.helpers['input_select.observore_device'] = '9 | gone'
        self.assertTrue(self.blocked())
        self.helpers['input_select.observore_device'] = 'Choose a device'
        self.assertTrue(self.blocked())

    def test_persistent_requires_advanced_and_prepare(self):
        self.assertTrue(self.blocked('prepare'))
        self.helpers['input_boolean.observore_advanced'] = 'on'
        self.assertFalse(self.blocked('prepare'))
        confirmation_guard = self.steps[2]['if']
        self.assertTrue(self.env.from_string(confirmation_guard).render(**self.context('confirm')))
        self.helpers['input_boolean.observore_ignore_prepared'] = 'on'
        self.assertFalse(self.env.from_string(confirmation_guard).render(**self.context('confirm')))
        self.attrs['confirm_selection'] = 8
        self.assertTrue(self.env.from_string(confirmation_guard).render(**self.context('confirm')))

    def test_unchanged_state_with_recent_receipt_is_fresh(self):
        self.updated = self.now - dt.timedelta(minutes=10)
        self.assertFalse(self.blocked())
        self.helpers['input_text.observore_controls_received_topic'] = 'observore/other/control/state'
        self.assertTrue(self.blocked())

    def test_package_filename_is_a_valid_ha_slug(self):
        for package in (ROOT / "home-assistant/packages").glob("*.yaml"):
            self.assertRegex(package.stem, r"^[a-z0-9_]+$")

    def test_undo_has_no_duration(self):
        self.assertEqual(self.context('undo')['duration'], 0)

if __name__ == '__main__': unittest.main()
