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

    def measured_voltage(self):
        if not self.enabled or time.monotonic() - self.enabled_at < self.settle:
            return 0.0
        return min(self.voltage, self.ovp, self.ocp * self.load_ohms)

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
    def __init__(self, trace, supplies=None, meter=False, adc=False, isd_fault=""):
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

    def request(self, target, command):
        with self.lock:
            reply = self.dispatch(target, command)
            self.commands.append((target, command, reply))
            if command == "OUTP ON" and (self.trace.parent / "window-closed").exists():
                self.on_after_close = True
            with self.trace.open("a", encoding="utf-8") as trace:
                trace.write(json.dumps({"t": time.monotonic(), "target": target,
                                        "command": command, "reply": reply,
                                        "on_after_close": self.on_after_close}) + "\n")
            return reply

    def dispatch(self, target, command):
        if target == "PORTS":
            return " ".join(self.supplies)
        if target == "ISD":
            if command in ("TCP", "/"):
                return "OK"
            match = re.fullmatch(r"/type=(\d+)num=(\d+)val=(\d+)(?:work=([01]))?", command)
            if match is None:
                return "ERR unsupported route"
            kind, channel, value, work = match.groups()
            self.routes[kind, channel] = int(value) if work != "0" else 0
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
                return str(sum(s.measured_voltage() for s in self.supplies.values()
                               if s.meter_node and not self.routes.get(("2", "1"), 0)))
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
            return self.supplies[target].scpi(command)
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
