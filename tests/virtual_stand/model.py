"""Device state shared by the external SCPI, ISD and DLL endpoints."""
from dataclasses import dataclass
import json
import re
import socketserver
import threading
import time


@dataclass
class Supply:
    serial: str
    meter_node: bool = False
    load_ohms: float = float("inf")
    model: str = "AKIP-1160/6"
    voltage: float = 0.0
    ovp: float = 10.0
    ocp: float = 1.0
    enabled: bool = False
    enabled_at: float = 0.0
    settle: float = 0.0
    fault: str = ""
    ramp: float = 0.0

    def measured_voltage(self):
        if not self.enabled or time.monotonic() - self.enabled_at < self.settle:
            return 0.0
        level = min(self.voltage, self.ovp, self.ocp * self.load_ohms)
        if self.ramp:
            elapsed = time.monotonic() - self.enabled_at - self.settle
            level *= min(1.0, max(0.0, elapsed / self.ramp))
        return level

    def scpi(self, command):
        if command == "*IDN?":
            if self.fault == "silent-idn":
                return None
            return f"AKIP,{self.model},{self.serial},virtual"
        if command == "OUTP?":
            return "ON" if self.enabled else "OFF"
        if command == "MEAS:VOLT?":
            if self.fault == "malformed-voltage":
                return "27.0V"
            return str(self.measured_voltage())
        if command == "MEAS:CURR?":
            return str(self.measured_voltage() / self.load_ohms)
        setting, _, argument = command.partition(" ")
        if setting == "OUTP" and argument in ("ON", "OFF"):
            if self.fault != f"ignore-{argument.lower()}":
                self.enabled = argument == "ON"
                self.enabled_at = time.monotonic()
            return "OK"
        settings = {"VOLT": "voltage", "VOLT:LIM": "ovp", "CURR:LIM": "ocp"}
        if setting.endswith("?") and setting[:-1] in settings:
            return str(getattr(self, settings[setting[:-1]]))
        if setting in settings:
            value = float(argument)
            if self.fault != f"ignore-{settings[setting]}":
                setattr(self, settings[setting], value)
            return "OK"
        return "ERR unsupported SCPI"


class Stand:
    def __init__(self, trace, supplies=None, meter=False, adc=False, isd_fault="", runtime="", hub_online=True):
        self.trace = trace
        self.lock = threading.Lock()
        self.supplies = supplies or {}
        self.meter = meter
        self.meter_fault_injected = False
        self.meter_stale = False
        self.adc = adc
        self.adc_open = False
        self.isd_fault = isd_fault
        self.routes = {}
        self.commands = []
        self.on_after_close = False
        self.runtime = runtime
        self.stream_open = False
        self.hub_online = hub_online
        self.runtime_fault_triggered = False

    def relay(self, number):
        return bool(self.routes.get(("2", str(number)), 0))

    def source_voltage(self):
        return sum(s.measured_voltage() for s in self.supplies.values() if s.meter_node)

    def channel_levels(self):
        voltage = self.source_voltage()
        analog = [(1,5,3.3), (2,6,3.3), (3,7,3.3), (4,8,3.3),
                  (9,13,40), (10,14,40), (41,45,40)]
        values = [round(min(1, voltage / scale) * 1023) if self.relay(signal)
                  and self.relay(return_path) else 0 for signal, return_path, scale in analog]
        values += [int(voltage > 7 and self.relay(signal) and self.relay(return_path))
                   for signal, return_path in ((34,38), (33,37))]
        values += [int(not self.relay(relay)) for relay in (25,26,27,28,30,29)]
        return " ".join(map(str, values))

    def request(self, target, command):
        with self.lock:
            reply = self.dispatch(target, command)
            if (target, command) == ("STREAM", "INPUTS") and reply and not reply.startswith("ERR"):
                return reply
            self.commands.append((target, command, reply))
            if (self.stream_open and command == "OUTP ON" and target in self.supplies
                    and self.supplies[target].meter_node):
                (self.trace.parent / "runtime-stimulus-on").touch()
            if command == "OUTP ON" and (self.trace.parent / "window-closed").exists():
                self.on_after_close = True
            with self.trace.open("a", encoding="utf-8") as trace:
                trace.write(json.dumps({"t": time.monotonic(), "target": target,
                                        "command": command, "reply": reply,
                                        "on_after_close": self.on_after_close}) + "\n")
            return reply

    def dispatch(self, target, command):
        if target == "PORTS":
            return " ".join(self.supplies) if self.hub_online else ""
        if target != "ISD" and not self.hub_online:
            return "ERR hub offline"
        if target == "STREAM" and self.runtime:
            if command == "OPEN" and not self.stream_open:
                self.stream_open = True
                return "OK"
            if command == "CLOSE":
                self.stream_open = False
                return "OK"
            if command == "INPUTS" and self.stream_open:
                if (self.runtime in ("hub-loss", "hub-moved", "adc-loss") and not self.runtime_fault_triggered
                        and (self.trace.parent / "runtime-stimulus-on").exists()):
                    self.runtime_fault_triggered = True
                    if self.runtime.startswith("hub-"):
                        self.hub_online = False
                        return "ERR hub offline"
                    return "ERR ADC disconnected"
                return self.channel_levels()
        if target == "ISD":
            if command in ("TCP", "/"):
                return "OK"
            match = re.fullmatch(r"/type=(\d+)num=(\d+)val=(\d+)(?:work=([01]))?", command)
            if match is None:
                return "ERR unsupported route"
            kind, channel, value, work = match.groups()
            self.routes[kind, channel] = int(value) if work != "0" else 0
            if (self.runtime == "isd-ack-lost" and self.stream_open and kind == "2"
                    and value == "1" and not self.runtime_fault_triggered):
                self.runtime_fault_triggered = True
                return None
            if self.isd_fault == "partial-ack":
                return "ERR no acknowledgement" if command == "/type=3num=8val=0" else "OK"
            return {"bad-ack": "ERR no acknowledgement", "timeout": None}.get(
                self.isd_fault, "OK")
        if target == "V7" and self.meter:
            if command == "CLEAR":
                self.meter_stale = False
                return "OK"
            if command in ("FIND", "OPEN", "CLOSE"):
                return "OK"
            if command == "MEAS:VOLT:DC?":
                if self.meter_stale:
                    return "99.9"
                if (self.meter == "one-time-timeout-under-power" and not self.meter_fault_injected
                        and any(s.enabled and s.load_ohms < float("inf") for s in self.supplies.values())):
                    self.meter_fault_injected = True
                    self.meter_stale = True
                    return None
                if self.meter == "invalid":
                    return "OVERLOAD"
                if self.runtime in ("v7-once", "v7-offline") and self.stream_open and any(
                        supply.enabled and supply.meter_node for supply in self.supplies.values()):
                    if not self.runtime_fault_triggered or (self.runtime == "v7-offline"
                            and not (self.trace.parent / "runtime-v7-restored").exists()):
                        self.runtime_fault_triggered = True
                        return None
                return str(self.source_voltage() if self.runtime or not self.relay(1) else 0.0)
        if target == "ADC" and self.adc:
            if command == "OPEN 0" and not self.adc_open:
                self.adc_open = True
                return "OK"
            if self.adc_open:
                if command == "CLOSE":
                    self.adc_open = False
                    return "OK"
                if command in ("LOAD", "DESCRIPTION", "GET", "STOP", "SET 1 0 10000"):
                    return "OK"
        if target in self.supplies:
            supply = self.supplies[target]
            if (self.runtime == "akip-off-stuck" and self.stream_open and supply.enabled
                    and supply.meter_node and command == "OUTP OFF"):
                self.runtime_fault_triggered = True
                return "OK"
            return supply.scpi(command)
        return "ERR device unavailable"


class DeviceHandler(socketserver.StreamRequestHandler):
    def handle(self):
        wire = self.rfile.readline(512).decode("ascii").rstrip("\r\n")
        target, _, command = wire.partition(" ")
        reply = self.server.stand.request(target, command)
        if reply is None:
            time.sleep(2)
            return
        self.wfile.write((reply + "\n").encode("ascii"))


class DeviceServer(socketserver.ThreadingTCPServer):
    daemon_threads = True
