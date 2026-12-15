"""Run hardware-mode readiness against isolated virtual devices."""
import argparse
import json
from concurrent.futures import ThreadPoolExecutor
from contextlib import contextmanager, ExitStack
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import re
import shutil
import socket
import stat
import subprocess
import threading
import time
import traceback

from model import DeviceHandler, DeviceServer, Stand, Supply


class IsdHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        reply = self.server.stand.request("ISD", self.path)
        if reply is None:
            time.sleep(6)
            return
        self.send_response(200)
        self.end_headers()
        self.wfile.write(reply.encode("ascii"))

    def setup(self):
        super().setup()
        self.server.stand.request("ISD", "TCP")

    def log_message(self, fmt, *args):
        pass


@contextmanager
def serve(server):
    worker = threading.Thread(target=server.serve_forever)
    worker.start()
    try:
        yield
    finally:
        server.shutdown()
        worker.join()


def scenarios(base):
    yield "missing-profile", None, {}, [], False
    yield "invalid-profile", "schema: 999\n", {}, [], False
    absent = re.sub(r'(?m)^  serial: ".*"$', '  serial: "CI-ABSENT"', base)
    yield "no-hardware", absent, {}, [], False
    yield "isd-only", absent, {}, [], True
    if os.name != "nt":
        return

    def hardware(**updates):
        devices = {"COM9": Supply("23510413", load_ohms=60),
                   "COM14": Supply("25240042", meter_node=True)}
        devices.update(updates)
        return {"supplies": {port: supply for port, supply in devices.items() if supply},
                "meter": True, "adc": True}

    yield "healthy", base, hardware(), ["ready"], True
    yield "usb-hub-late", base, {**hardware(), "hub_online": False}, ["recheck-hub"], True
    for main_on, active_on in ((True, False), (False, True), (True, True)):
        name = f"known-outputs-{int(main_on)}{int(active_on)}"
        expected = ["blocked", "Генератор тестового напряжения · ошибка"] if active_on else ["ready"]
        yield name, base, hardware(
            COM9=Supply("23510413", load_ohms=60, voltage=27, enabled=main_on),
            COM14=Supply("25240042", meter_node=True, voltage=1, enabled=active_on)), expected, True
    yield "isd-partial-baseline", base, {**hardware(), "isd_fault": "partial-ack"}, [
        "blocked", "ИСД · ошибка"], True
    yield "ambiguous-main", base, hardware(COM9=Supply("NEW-MAIN", load_ohms=60),
                                           COM16=Supply("OTHER-MAIN", load_ohms=50)), [
        "blocked", "Несколько источников подтвердили одну роль"], True

    runtime_profile = re.sub(r"(?m)^  settle_timeout_ms:.*$", "  settle_timeout_ms: 2500", base)
    runtime_profile = re.sub(r"(?m)^  timeout_ms:.*$", "  timeout_ms: 750", runtime_profile)
    for mode in ("full", "v7-once", "v7-offline", "stop", "close", "crash", "adc-loss", "hub-loss", "hub-moved", "isd-ack-lost", "akip-off-stuck"):
        yield ("run-" + mode, runtime_profile, {**hardware(), "runtime": mode},
               ["runtime-" + mode], True)

    yield "both-akip-already-on", base, hardware(
        COM9=Supply("NEW-MAIN", load_ohms=60, enabled=True, voltage=27, ovp=35, ocp=1.5),
        COM14=Supply("NEW-ACTIVE", meter_node=True, enabled=True, voltage=2, ovp=18, ocp=0.8)), [
            "blocked", "При идентификации генератора тестового напряжения выход должен быть OFF"], True
    yield "akip-existing-limits", base, hardware(
        COM14=Supply("NEW-ACTIVE", meter_node=True, ovp=18, ocp=0.8)), ["ready"], True
    ramp_profile = re.sub(r"(?m)^  settle_timeout_ms:.*$", "  settle_timeout_ms: 1800", base)
    yield "akip-ramp-before-v7", ramp_profile, hardware(
        COM14=Supply("NEW-ACTIVE", meter_node=True, settle=0.65)), ["ready"], True
    yield "akip-no-rise", base, hardware(
        COM14=Supply("NEW-ACTIVE", meter_node=True, settle=10)), [
        "blocked", "АКИП: уровень не установился"], True
    yield "visa-timeout-with-main-powered", base, {
        **hardware(), "meter": "one-time-timeout-under-power"}, ["power-v7-recover"], True

    yield "recheck-after-isd-loss", base, {**hardware(), "isd_fault": "bad-ack"}, ["recheck"], True
    swapped = hardware(COM9=Supply("25240042", meter_node=True),
                       COM14=Supply("23510413", load_ohms=60))
    no_serials = re.sub(r'(?m)^  serial: ".*"$', '  serial: ""', base)
    yield "blank-serial-swapped", no_serials, swapped, ["ready"], True
    yield "active-disconnected-from-v7", base, hardware(COM14=Supply("NEW-ACTIVE")), [
        "blocked", "Генератор тестового напряжения · ошибка",
        "В7: уровень не установился в окне точки"], True
    yield "initial-power", base, hardware(), ["power"], True
    yield "crash-recover", base, hardware(), ["power-crash"], True
    yield "crash-moved-com", base, hardware(), ["power-crash"], True
    yield "crash-duplicate-sn", base, hardware(), ["power-crash"], True
    yield "crash-unknown-sn", base, hardware(), ["power-crash"], True
    yield "busy-instance", base, hardware(), [
        "blocked", "Управление питанием занято другим экземпляром БРП"], True
    yield "close-during-probe", base, hardware(COM14=Supply("NEW-ACTIVE", meter_node=True)), ["close"], True
    yield "unexpected-com-device", base, hardware(COM14=Supply("NEW-ACTIVE", meter_node=True),
                                                 COM8=Supply("GPS", model="SERIAL-GPS")), ["ready"], True
    yield "silent-com-device", base, hardware(COM14=Supply("NEW-ACTIVE", meter_node=True),
                                             COM8=Supply("SILENT", fault="silent-idn")), ["ready"], True
    yield "malformed-scpi", base, hardware(COM9=Supply("NEW-MAIN", load_ohms=60, fault="malformed-voltage")), [
        "blocked", "Генератор питания · ошибка", "invalid measured voltage"], True
    yield "ovp-readback", base, hardware(COM14=Supply("25240042", meter_node=True, fault="ignore-ovp")), [
        "blocked", "Генератор питания · готово", "Генератор тестового напряжения · ошибка",
        "не подтвердил OVP"], True
    yield "ocp-readback", base, hardware(COM14=Supply("25240042", meter_node=True, fault="ignore-ocp")), [
        "blocked", "Генератор питания · готово", "Генератор тестового напряжения · ошибка",
        "не подтвердил OCP"], True
    yield "voltage-readback", base, hardware(COM14=Supply("NEW-ACTIVE", meter_node=True, fault="ignore-voltage")), [
        "blocked", "не подтвердил напряжение"], True
    yield "on-readback", base, hardware(COM14=Supply("NEW-ACTIVE", meter_node=True, fault="ignore-on")), [
        "blocked", "не подтвердил включение выхода"], True
    yield "off-readback", base, hardware(COM14=Supply("NEW-ACTIVE", meter_node=True, fault="ignore-off")), [
        "blocked", "аварийный OFF не подтверждён"], True
    yield "settling", base, hardware(COM14=Supply("NEW-ACTIVE", meter_node=True, settle=0.25)), ["ready"], True
    yield "isd-timeout", base, {**hardware(), "isd_fault": "timeout"}, [
        "blocked", "ИСД · ошибка"], True
    yield "read-only-profile", base, hardware(COM14=Supply("NEW-ACTIVE", meter_node=True)), [
        "blocked", "Конфигурация · ошибка"], True
    yield "ports-swapped", base, hardware(COM9=Supply("25240042", meter_node=True),
                                         COM14=Supply("23510413", load_ohms=60)), ["ready"], True
    yield "legacy-counter-com", base, hardware(
        COM14=None, COM15=Supply("25240042", meter_node=True)), ["ready"], True
    yield "legacy-counter-com-main", base, hardware(
        COM9=None, COM15=Supply("23510413", load_ohms=60)), ["power"], True
    yield "replacement-both", base, hardware(COM9=Supply("NEW-MAIN", load_ohms=60),
                                            COM14=Supply("NEW-ACTIVE", meter_node=True)), [
        "blocked", "Генератор тестового напряжения · ошибка",
        "В7: уровень не установился в окне точки"], True
    yield "replacement-active", base, hardware(COM14=Supply("NEW-ACTIVE", meter_node=True)), ["ready"], True
    yield "replacement-main", base, hardware(COM9=Supply("NEW-MAIN", load_ohms=60)), ["ready"], True
    yield "no-load", base, hardware(COM9=Supply("NEW-MAIN")), [
        "blocked", "Генератор питания · ошибка", "Функциональная идентификация источника не подтверждена"], True
    yield "duplicate-serial", base, hardware(COM9=Supply("DUP"), COM14=Supply("DUP", meter_node=True)), [
        "blocked", "Дублирован серийный номер"], True
    yield "ambiguous-active", base, hardware(COM14=Supply("NEW-ACTIVE", meter_node=True),
                                            COM16=Supply("OTHER", meter_node=True)), [
        "blocked", "Несколько источников подтвердили одну роль"], True
    yield "candidate-error", base, hardware(COM14=Supply("NEW-ACTIVE", meter_node=True),
                                           COM16=Supply("BAD-OVP", fault="ignore-ovp")), [
        "blocked", "не подтвердил OVP"], True
    yield "missing-main", base, hardware(COM9=None), ["blocked", "Генератор питания · ошибка"], True
    yield "missing-active", base, hardware(COM14=None), ["blocked", "Генератор тестового напряжения · ошибка"], True
    yield "missing-adc", base, {**hardware(), "adc": False}, ["blocked", "Е20-10 · ошибка"], True
    yield "invalid-v7", base, {**hardware(), "meter": "invalid"}, ["blocked", "Вольтметр · ошибка"], True
    yield "missing-v7", base, {**hardware(), "meter": False}, ["blocked", "Вольтметр · ошибка"], True
    yield "missing-isd", base, hardware(), ["blocked", "ИСД · ошибка", "Е20-10 · готово"], False
    yield "isd-bad-ack", base, {**hardware(), "isd_fault": "bad-ack"}, [
        "blocked", "ИСД · ошибка", "ИСД не подтвердил команду"], True


@contextmanager
def probe(binary, name, expectation, directory, env):
    with (directory / "process.log").open("wb") as log:
        process = subprocess.Popen([binary, name, *expectation], cwd=directory, env=env,
                                   stdout=log, stderr=subprocess.STDOUT)
        try:
            yield process
        finally:
            if process.poll() is None:
                process.kill()
            process.wait()


def wait_for(process, condition, seconds=15):
    deadline = time.monotonic() + seconds
    while process.poll() is None and time.monotonic() < deadline:
        if condition():
            return True
        time.sleep(0.02)
    return False


def invoke(binary, name, expectation, directory, env, stand):
    with ExitStack() as cleanup:
        if name == "busy-instance":
            holder_dir = directory / "lock-holder"
            holder_dir.mkdir()
            holder = cleanup.enter_context(probe(binary, "lock-holder", ["ready"], holder_dir, env))
            if not wait_for(holder, lambda: ("ISD", "/type=3num=1val=0", "OK") in stand.commands):
                return "lock-holder-did-not-start"
        process = cleanup.enter_context(probe(binary, name, expectation, directory, env))
        if expectation and expectation[0].startswith("recheck") and wait_for(
                process, (directory / "recheck-requested").exists):
            with stand.lock:
                stand.isd_fault = ""
                stand.hub_online = True
            (directory / "recheck-restored").touch()
        try:
            code = process.wait(timeout=160 if expectation and expectation[0].startswith("runtime-") else 60)
            if name == "busy-instance" and holder.wait(timeout=20) != 0:
                return "lock-holder-failed"
            return code
        except subprocess.TimeoutExpired:
            return "timeout"


def run_scenario(executable, scenario, name, contents, devices, expectation, listen):
    scenario.mkdir()
    install = scenario / "Перенос БРП" if name == "ports-swapped" else scenario / "installation"
    shutil.copytree(executable.parent / "data", install / "data")
    binary = install / executable.name
    shutil.copy2(executable, binary)
    for dll in ("brp_virtual_visa.dll", "brp_virtual_adc.dll"):
        source = executable.with_name(dll)
        if source.exists():
            shutil.copy2(source, install / dll)
    config = install / "data" / "stand_brp.yaml"
    config.unlink()
    if contents is not None:
        config.write_text(contents, encoding="utf-8")
        shutil.copyfile(config, scenario / "profile-before.yaml")
        if name == "read-only-profile":
            config.chmod(stat.S_IREAD)

    reports = scenario / "application-reports"
    reports.mkdir()
    pending = reports / "brp-pending-power-off.json"
    stand = Stand(scenario / "commands.jsonl", **devices)
    with ExitStack() as cleanup:
        isd = cleanup.enter_context(ThreadingHTTPServer(
            ("127.0.0.1", 0), IsdHandler, bind_and_activate=False))
        isd.allow_reuse_address = False
        if os.name == "nt":
            isd.socket.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        isd.server_bind()
        isd.stand = stand
        if listen:
            isd.server_activate()
            cleanup.enter_context(serve(isd))
        rpc = cleanup.enter_context(DeviceServer(("127.0.0.1", 0), DeviceHandler))
        rpc.stand = stand
        cleanup.enter_context(serve(rpc))
        env = dict(os.environ, BRP_VIRTUAL_ISD_PORT=str(isd.server_port),
                   BRP_VIRTUAL_DEVICE_PORT=str(rpc.server_address[1]),
                   QT_QPA_PLATFORM="offscreen", TU_REPORT_DIR=str(reports))
        if os.name == "nt":
            env.setdefault("QT_QPA_FONTDIR", str(Path(os.environ["SystemRoot"]) / "Fonts"))

        if stand.runtime:
            env["BRP_VIRTUAL_RUNTIME"] = "1"
        code = invoke(binary, name, expectation, scenario, env, stand)
        recover_crash = stand.runtime == "crash" and code == 42
        recover_hub = stand.runtime.startswith("hub-") and code == 0
        if recover_crash or recover_hub:
            if pending.exists():
                shutil.copyfile(pending, scenario / "off-before-restart.json")
            else:
                code = "missing-off-journal"
            if code != "missing-off-journal":
                before = len(stand.commands)
                moved = stand.runtime == "hub-moved"
                with stand.lock:
                    stand.hub_online = True
                    stand.stream_open = False
                    if moved:
                        stand.supplies["COM17"] = stand.supplies.pop("COM9")
                        stand.supplies["COM18"] = stand.supplies.pop("COM14")
                env.pop("BRP_VIRTUAL_RUNTIME")
                restored = scenario / "replay"
                restored.mkdir()
                code = invoke(binary, name, ["ready"], restored, env, stand)
                if pending.exists():
                    code = "unexpected-off-journal-after-return"
                if any(command == "OUTP ON" for _, command, _ in stand.commands[before:]):
                    code = "unexpected-on-during-recovery"
        if code == 42 and name.startswith("crash-") and pending.exists():
            before = len(stand.commands)
            shutil.copyfile(pending, scenario / "off-before-restart.json")
            moved = name != "crash-recover"
            if moved:
                stand.supplies["COM17"] = stand.supplies.pop("COM9")
            expected = ["ready"]
            if name == "crash-duplicate-sn":
                stand.supplies["COM19"] = Supply("23510413", load_ohms=70)
                expected = ["blocked", "несколько АКИП с SN"]
            elif name == "crash-unknown-sn":
                stand.supplies["COM17"].serial = "REPLACEMENT"
                expected = ["blocked", "не найден АКИП SN"]
            replay = scenario / "replay"
            replay.mkdir()
            code = invoke(binary, name, expected, replay, env, stand)
            blocked = expected[0] == "blocked"
            commands = stand.commands[before:]
            if pending.exists() != blocked:
                code = "unexpected-off-record"
            if any(command == "OUTP ON" for _, command, _ in commands):
                code = "unexpected-on-during-recovery"
            if blocked and any(command == "OUTP OFF" for _, command, _ in commands):
                code = "off-sent-to-unconfirmed-identity"
            if not blocked:
                port = "COM17" if moved else "COM9"
                if (port, "OUTP OFF", "OK") not in commands or (port, "OUTP?", "OFF") not in commands:
                    code = "off-not-confirmed-at-current-port"
        # Confirm a saved replacement profile can be used without another ON trial.
        if code == 0 and name in ("replacement-main", "replacement-active"):
            before = len(stand.commands)
            if "NEW-" not in config.read_text(encoding="utf-8"):
                code = "profile-not-saved"
            else:
                replay = scenario / "replay"
                replay.mkdir()
                code = invoke(binary, name, ["ready"], replay, env, stand)
                if any(command == "OUTP ON" for _, command, _ in stand.commands[before:]):
                    code = "repeated-functional-trial"

    if config.exists():
        shutil.copyfile(config, scenario / "profile-after.yaml")
        if name == "read-only-profile":
            config.chmod(stat.S_IREAD | stat.S_IWRITE)
    shutil.rmtree(install)
    passed = (code == 0 and (scenario / f"{name}.txt").is_file()
              and (scenario / f"{name}.png").is_file())
    live_outputs = {port for port, supply in stand.supplies.items() if supply.enabled}
    expected_live = {"off-readback": {"COM14"}, "crash-duplicate-sn": {"COM17"},
                     "crash-unknown-sn": {"COM17"},
                     "both-akip-already-on": {"COM9", "COM14"}}
    if name.startswith("known-outputs-"):
        expected_live[name] = {port for port, bit in zip(("COM9", "COM14"), name[-2:]) if bit == "1"}
    if stand.runtime == "akip-off-stuck":
        expected_live[name] = {"COM14"}
    passed = passed and live_outputs == expected_live.get(name, set())
    if stand.runtime:
        reports_json = list(reports.glob("TU_*.json"))
        passed = passed and bool(reports_json) and ("STREAM", "OPEN", "OK") in stand.commands
        if reports_json:
            report = json.loads(reports_json[0].read_text(encoding="utf-8"))
            steps = report["steps"]
            if stand.runtime in ("full", "v7-once", "v7-offline", "isd-ack-lost"):
                passed = (passed and len(steps) > 30 and report["verdict"] == "OK"
                          and all(step["verdict"] == "OK" for step in steps))
            elif stand.runtime in ("adc-loss", "hub-loss", "hub-moved", "akip-off-stuck"):
                passed = passed and stand.runtime_fault_triggered and report["verdict"] == "ERROR"
            elif stand.runtime == "crash":
                passed = passed and (scenario / "off-before-restart.json").is_file()
        if stand.runtime in ("v7-once", "v7-offline"):
            passed = passed and stand.runtime_fault_triggered and ("V7", "CLEAR", "OK") in stand.commands
        if stand.runtime in ("v7-offline", "isd-ack-lost"):
            passed = (passed and stand.runtime_fault_triggered
                      and (scenario / "runtime-pause.png").is_file())
        if stand.runtime in ("stop", "close"):
            passed = (passed and report["verdict"] == "ABORTED"
                      and (scenario / "runtime-stimulus-on").is_file())
        if stand.runtime == "akip-off-stuck":
            passed = passed and pending.exists() and sum(
                target == "COM14" and command == "OUTP ON"
                for target, command, _ in stand.commands) == 1
    if name in ("read-only-profile", "replacement-both", "active-disconnected-from-v7",
                "duplicate-serial", "ambiguous-active"):
        passed = passed and (scenario / "profile-before.yaml").read_bytes() == (
            scenario / "profile-after.yaml").read_bytes()
    if name in ("active-disconnected-from-v7", "replacement-both"):
        failed_candidate = "COM14" if name == "active-disconnected-from-v7" else "COM9"
        attempts = [command for target, command, _ in stand.commands
                    if target == failed_candidate and command in ("OUTP ON", "OUTP OFF")]
        passed = passed and attempts == ["OUTP ON", "OUTP OFF"] * 2
        passed = passed and not any(command == "VOLT 27.000" for _, command, _ in stand.commands)
    if name == "off-readback":
        passed = passed and pending.exists() and sum(
            command == "OUTP ON" for _, command, _ in stand.commands) == 1
    if name == "initial-power":
        passed = (passed and (scenario / "power-verified.png").is_file() and not pending.exists()
                  and ("COM9", "MEAS:CURR?", "0.45") in stand.commands)
    if name == "both-akip-already-on":
        passed = passed and not any(command.startswith("OUTP ") for _, command, _ in stand.commands)
    if name == "akip-existing-limits":
        passed = passed and stand.supplies["COM14"].ovp == 42 and stand.supplies["COM14"].ocp == 0.5
    if name in ("akip-ramp-before-v7", "akip-no-rise"):
        commands = stand.commands
        start = commands.index(("COM14", "OUTP ON", "OK"))
        first_off = commands.index(("COM14", "OUTP OFF", "OK"), start)
        measurement = ("V7", "MEAS:VOLT:DC?", "1.0")
        if name == "akip-no-rise":
            passed = passed and not any(
                row[:2] == ("V7", "MEAS:VOLT:DC?") for row in commands[start:])
            passed = passed and ("COM14", "OUTP?", "OFF") in commands[first_off:]
        else:
            first_v7 = next(i for i in range(start, first_off)
                            if commands[i][:2] == ("V7", "MEAS:VOLT:DC?"))
            passed = (passed and commands[first_v7] == measurement
                      and ("COM14", "MEAS:VOLT?", "0.0") in commands[start:first_v7]
                      and ("COM14", "MEAS:VOLT?", "1.0") in commands[start:first_v7])
    if name == "visa-timeout-with-main-powered":
        commands = stand.commands
        failed = commands.index(("V7", "MEAS:VOLT:DC?", None))
        cleared = commands.index(("V7", "CLEAR", "OK"), failed + 1)
        recovered = commands.index(("V7", "MEAS:VOLT:DC?", "0.0"), cleared + 1)
        passed = (passed and ("V7", "CLOSE", "OK") in commands[failed:cleared]
                  and ("V7", "OPEN", "OK") in commands[failed:cleared]
                  and not any(row[:2] == ("COM9", "OUTP OFF") for row in commands[failed:recovered]))
    if name == "usb-hub-late":
        passed = (passed and (scenario / "before-recheck.png").is_file()
                  and ("V7", "FIND", "ERR hub offline") in stand.commands
                  and ("ADC", "OPEN 0", "OK") in stand.commands)
    if name == "isd-partial-baseline":
        paths = [(command, reply) for target, command, reply in stand.commands if target == "ISD"]
        passed = (passed and ("/type=3num=7val=0", "OK") in paths
                  and ("/type=3num=8val=0", "ERR no acknowledgement") in paths
                  and not any(command == "OUTP ON" for _, command, _ in stand.commands))
    if name == "healthy":
        passed = passed and ("ADC", "SET 1 0 10000", "OK") in stand.commands
        passed = passed and ("ADC", "CLOSE", "OK") in stand.commands
        passed = passed and ("V7", "MEAS:VOLT:DC?", "0.0") in stand.commands
        passed = passed and sum(target == "ISD" and command.startswith("/type=") and reply == "OK"
                                for target, command, reply in stand.commands) == 240
        passed = passed and not any(command == "OUTP ON" for _, command, _ in stand.commands)
    if name == "silent-com-device":
        passed = passed and ("COM8", "*IDN?", None) in stand.commands
    if name == "close-during-probe":
        passed = passed and stand.on_after_close
    if name == "blank-serial-swapped":
        passed = passed and ("COM14", "VOLT:LIM 42.000", "OK") in stand.commands and not any(
            command == "OUTP ON" for _, command, _ in stand.commands)
    if name == "recheck-after-isd-loss":
        passed = (passed and (scenario / "before-recheck.png").is_file()
                  and ("ISD", "/type=3num=1val=0", "ERR no acknowledgement") in stand.commands
                  and ("ISD", "/type=3num=1val=0", "OK") in stand.commands)
    if name == "isd-only":
        passed = passed and ("ISD", "TCP", "OK") in stand.commands
    if name in ("legacy-counter-com", "legacy-counter-com-main"):
        role = "akip" if name.endswith("-main") else "stimulus_akip"
        saved = (scenario / "profile-after.yaml").read_text(encoding="utf-8")
        passed = passed and ("COM15", "*IDN?", f"AKIP,AKIP-1160/6,"
                             f"{devices['supplies']['COM15'].serial},virtual") in stand.commands
        passed = passed and re.search(rf"(?m)^{role}:\r?\n(?:  [^\n]*\n)*?  port: COM15\s*$", saved) is not None
        if role == "akip":
            passed = passed and ("COM15", "MEAS:CURR?", "0.45") in stand.commands
    if name == "candidate-error":
        # The healthy candidate exists. The check fails as soon as the bad
        # candidate exhausts its retries, even if a candidate already passed.
        passed = passed and sum(target == "COM16" and command == "VOLT:LIM?"
                                for target, command, _ in stand.commands) == 2
    return passed, code


def run(executable, evidence, jobs, selected):
    original_profile = (executable.parent / "data" / "stand_brp.yaml").read_text(encoding="utf-8")
    profile = re.sub(r"(?m)^  host:.*$", "  host: 127.0.0.1", original_profile)
    profile = re.sub(r"(?m)^  settle_timeout_ms:.*$", "  settle_timeout_ms: 650", profile)
    cases = list(scenarios(profile))
    if selected:
        unknown = set(selected) - {case[0] for case in cases}
        if unknown:
            raise SystemExit("Unavailable scenarios: " + ", ".join(sorted(unknown)))
        cases = [case for case in cases if case[0] in selected]
    evidence.mkdir(parents=True, exist_ok=True)
    gaps = {
        "known-outputs-10": "Готовность оставляет управляемый основной выход ON",
        "known-outputs-01": "Включённый активный источник блокирует готовность",
        "known-outputs-11": "Программа оставляет оба выхода в исходном ON",
        "both-akip-already-on": "При новых SN поиск ролей прекращается без OFF",
        "replacement-both": "Отрицательный замер одного кандидата прерывает поиск ролей",
        "candidate-error": "Отказ одного кандидата прерывает поиск ролей",
        "blank-serial-swapped": "Пустые SN допускают ошибочное назначение по COM",
        "close-during-probe": "После закрытия окна отправляется пробный ON",
        "run-adc-loss": "При потере потока требуется новый запуск маршрута",
        "run-hub-loss": "Станция завершает прогон, отдельный запуск восстанавливает OFF",
    }
    selected_gaps = {case[0]: gaps[case[0]] for case in cases if case[0] in gaps}
    (evidence / "station-gaps.json").write_text(
        json.dumps(selected_gaps, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

    def execute(case):
        name, contents, devices, expectation, listen = case
        directory = evidence / name
        try:
            passed, code = run_scenario(executable, directory, name, contents,
                                        devices, expectation, listen)
        except Exception:
            directory.mkdir(exist_ok=True)
            (directory / "harness-error.txt").write_text(traceback.format_exc(), encoding="utf-8")
            passed, code = False, "harness-error"
        return passed, f"{name} {'PASS' if passed else 'FAIL'} exit={code}"

    results = []
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        for passed, result in pool.map(execute, cases):
            print(result, flush=True)
            results.append((passed, result))
            (evidence / "results.txt").write_text(
                "".join(line + "\n" for _, line in results), encoding="utf-8")
    return all(passed for passed, _ in results)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("evidence", type=Path)
    parser.add_argument("--jobs", type=int, default=1)
    parser.add_argument("--scenario", action="append")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    raise SystemExit(0 if run(args.executable.resolve(), args.evidence.resolve(), args.jobs, args.scenario) else 1)
