"""Exercise local MQTT provisioning without a radio or broker."""
import json
from pathlib import Path
import tempfile
import unittest
from types import SimpleNamespace
from unittest.mock import patch
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import configure_mqtt as mqtt


class Provisioning(unittest.TestCase):
    def test_file_permissions_and_transport(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "login"
            path.write_text("tester\nword with spaces\n")
            args = SimpleNamespace(credentials=path, disable=False, broker="broker",
                                   prefix="homeassistant", port=None, tls=True)
            path.chmod(0o644)
            with self.assertRaises(ValueError):
                mqtt.settings(args)
            path.chmod(0o600)
            self.assertEqual(mqtt.settings(args)["port"], 8883)
            self.assertEqual(mqtt.settings(args)["password"], "word with spaces")
            args.tls = False
            self.assertEqual(mqtt.settings(args)["port"], 1883)
            args.port = 65536
            with self.assertRaises(ValueError):
                mqtt.settings(args)
            args.disable = True
            self.assertEqual(mqtt.settings(args), {"disable": True})

    @patch("configure_mqtt.http.client.HTTPConnection")
    def test_only_send_settings_after_login(self, connection):
        response = connection.return_value.getresponse.return_value
        response.status = 401
        with self.assertRaises(RuntimeError):
            mqtt.configure("node", "example", {"disable": True})
        self.assertEqual(connection.return_value.request.call_count, 1)
        response.status = 200
        response.read.return_value = b'{"ok":true}'
        response.getheader.return_value = "session=ok; HttpOnly"
        settings = {"password": "test input"}
        mqtt.configure("node", "example", settings)
        method, url, data, headers = connection.return_value.request.call_args.args
        self.assertEqual((method, url), ("POST", "/api/mqtt"))
        self.assertEqual(json.loads(data), settings)
        self.assertEqual(headers["Cookie"], "session=ok")
