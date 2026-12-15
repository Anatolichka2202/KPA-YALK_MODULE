from contextlib import contextmanager
from pathlib import Path
from types import SimpleNamespace
import tempfile
import unittest
from unittest.mock import patch

from brp_preflight import (
    Blocked, Instrument, backup_and_replace, installation, load_profile,
    configure_power, discover_akip, maintenance_lock, map_roles, patch_profile, power_settings, profile_changes,
)


ROOT = Path(__file__).resolve().parents[2]
SEED = (ROOT / "data/stand_brp.yaml").read_bytes()
DEVICES = [
    Instrument("COM15", "AKIP-1160/6", "23510413"),
    Instrument("COM9", "AKIP-1160/6", "25240042"),
]


class PreflightTest(unittest.TestCase):
    def test_migration_preserves_bom_crlf_and_other_settings(self):
        raw = b"\xef\xbb\xbf" + SEED.replace(b"\n", b"\r\n")
        config = load_profile(raw)
        roles = map_roles(config, DEVICES)
        with self.assertRaisesRegex(Blocked, "зарезервирован"):
            profile_changes(config, roles, baremetal=False)
        updates = profile_changes(config, roles, baremetal=True)
        after = patch_profile(raw, updates)
        self.assertEqual(after, raw.replace(b"port: COM15", b'port: ""', 1)
                         .replace(b"port: COM9", b'port: "COM15"', 1)
                         .replace(b"port: COM14", b'port: "COM9"', 1))
        self.assertEqual(profile_changes(load_profile(after), roles, True), {})

    def test_reject_unknown_duplicate_and_unassigned_roles(self):
        config = load_profile(SEED)
        with self.assertRaises(Blocked):
            map_roles(config, DEVICES[1:])
        with self.assertRaises(Blocked):
            map_roles(config, DEVICES + [Instrument("COM44", "AKIP-1160/6", "23510413")])
        config["akip"]["serial"] = ""
        with self.assertRaises(Blocked):
            map_roles(config, DEVICES)

    def configure_fixture(self, fail_off=False):
        calls = []
        state = {item.port: "ON" for item in DEVICES}

        @contextmanager
        def session(port):
            def send(command):
                calls.append((port, command))
                if command == "*IDN?":
                    serial = next(item.serial for item in DEVICES if item.port == port)
                    return f"AKIP,AKIP-1160/6,{serial},1"
                if command == "OUTP OFF" and not (fail_off and port == "COM15"):
                    state[port] = "OFF"
                if command == "OUTP?":
                    return state[port]
            yield send

        return session, calls

    def test_prepare_two_powered_supplies(self):
        config = load_profile(SEED)
        settings = power_settings(config, map_roles(config, DEVICES))
        session, commands = self.configure_fixture()
        with patch("brp_preflight.serial_session", session):
            configure_power(settings)
        self.assertEqual(commands, [
            ("COM15", "*IDN?"), ("COM9", "*IDN?"),
            ("COM15", "OUTP OFF"), ("COM15", "OUTP?"),
            ("COM9", "OUTP OFF"), ("COM9", "OUTP?"),
            ("COM15", "VOLT:LIM 40.000"), ("COM15", "CURR:LIM 2.000"),
            ("COM15", "VOLT 27.000"), ("COM9", "VOLT:LIM 42.000"),
            ("COM9", "CURR:LIM 0.500"), ("COM9", "VOLT 0.000"),
        ])

    def test_unconfirmed_off_still_attempts_second_supply(self):
        config = load_profile(SEED)
        settings = power_settings(config, map_roles(config, DEVICES))
        session, commands = self.configure_fixture(fail_off=True)
        with patch("brp_preflight.serial_session", session):
            with self.assertRaisesRegex(Blocked, "Уставки не изменены"):
                configure_power(settings)
        self.assertIn(("COM9", "OUTP OFF"), commands)
        self.assertFalse(any(command.startswith(("VOLT", "CURR")) for _, command in commands))

    def test_external_source_is_untouched(self):
        config = load_profile(SEED)
        config["akip"]["external"] = True
        settings = power_settings(config, map_roles(config, DEVICES))
        self.assertEqual(set(settings), {"stimulus_akip"})

    def test_backup_and_lock(self):
        with tempfile.TemporaryDirectory() as directory:
            reports = Path(directory)
            path = reports / "config"
            path.write_bytes(b"old")
            with maintenance_lock(reports):
                with self.assertRaises(Blocked):
                    with maintenance_lock(reports):
                        pass
                backup = Path(backup_and_replace(path, b"old", b"new"))
                self.assertEqual(backup.read_bytes(), b"old")
                self.assertEqual(path.read_bytes(), b"new")
                with self.assertRaises(Blocked):
                    backup_and_replace(path, b"old", b"bad")
            self.assertFalse((reports / "brp-power.lock").exists())

    def test_auto_discovery_uses_current_usb_ports(self):
        available = {"COM2": SimpleNamespace(vid=None), "COM4": SimpleNamespace(vid=0x1A86),
                     "COM15": SimpleNamespace(vid=0x1A86), "COM9": SimpleNamespace(vid=0x1A86)}
        def probe_port(port):
            if port == "COM4":
                raise Blocked("Постороннее устройство")
            return next(device for device in DEVICES if device.port == port)

        with patch("brp_preflight.probe", side_effect=probe_port) as serial_probe:
            devices = discover_akip(load_profile(SEED), available, lambda _: None)
        self.assertEqual({item.port for item in devices}, {"COM9", "COM15"})
        self.assertEqual([call.args[0] for call in serial_probe.call_args_list], ["COM9", "COM4", "COM15"])

    def test_adjacent_installation_takes_precedence(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "data").mkdir()
            (root / "data/stand_brp.yaml").write_bytes(SEED)
            (root / "tu_app.exe").touch()
            with patch("brp_preflight.sys.frozen", True, create=True), \
                 patch("brp_preflight.sys.executable", str(root / "BRP-Setup.exe")):
                self.assertEqual(installation(), root.resolve())

    def test_folder_executable_and_shortcut(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "data").mkdir()
            (root / "data/stand_brp.yaml").write_bytes(SEED)
            exe = root / "tu_app.exe"
            exe.touch()
            self.assertEqual(installation(root), root.resolve())
            self.assertEqual(installation(exe), root.resolve())
            with patch("brp_preflight.shortcut_target", return_value=exe):
                self.assertEqual(installation(root / "БРП.lnk"), root.resolve())


if __name__ == "__main__":
    unittest.main()
