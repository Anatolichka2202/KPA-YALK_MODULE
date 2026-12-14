"""Run hardware-mode readiness against a private loopback endpoint."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import threading


class IsdHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        # The bootstrap only opens TCP. Unexpected commands must fail.
        self.send_error(404)

    def log_message(self, fmt, *args):
        with self.server.trace.open("a", encoding="utf-8") as trace:
            trace.write(fmt % args + "\n")

    def setup(self):
        super().setup()
        self.log_message("TCP connection from %s", self.client_address)


def run(executable, evidence):
    data = executable.parent / "data"
    original_profile = (data / "stand_brp.yaml").read_text(encoding="utf-8")
    profile = re.sub(r"(?m)^  host:.*$", "  host: 127.0.0.1", original_profile)
    profile = re.sub(r'(?m)^  serial: ".*"$', '  serial: "CI-NOT-A-REAL-DEVICE"', profile)
    evidence.mkdir(parents=True, exist_ok=True)
    results = []
    with ThreadingHTTPServer(("127.0.0.1", 0), IsdHandler,
                             bind_and_activate=False) as server:
        server.allow_reuse_address = False
        if os.name == "nt":
            server.socket.setsockopt(socket.SOL_SOCKET, socket.SO_EXCLUSIVEADDRUSE, 1)
        server.server_bind()
        env = dict(os.environ, BRP_VIRTUAL_ISD_PORT=str(server.server_port),
                   QT_QPA_PLATFORM="offscreen")
        server.trace = evidence / "isd-trace.txt"
        server.trace.write_text(f"Bound 127.0.0.1:{server.server_port}\n", encoding="utf-8")
        for name, contents in (
            ("missing-profile", None),
            ("invalid-profile", "schema: 999\n"),
            ("no-hardware", profile),
            ("isd-only", profile),
        ):
            scenario = evidence / name
            scenario.mkdir()
            install = scenario / "installation"
            shutil.copytree(data, install / "data")
            binary = install / executable.name
            shutil.copy2(executable, binary)
            config = install / "data" / "stand_brp.yaml"
            config.unlink()
            if contents is not None:
                config.write_text(contents, encoding="utf-8")
                shutil.copyfile(config, scenario / "profile-before.yaml")
            worker = None
            try:
                if name == "isd-only":
                    server.server_activate()
                    worker = threading.Thread(target=server.serve_forever)
                    worker.start()
                with (scenario / "process.log").open("wb") as log:
                    completed = subprocess.run([binary, name], cwd=scenario, env=env,
                                               stdout=log, stderr=subprocess.STDOUT, timeout=60)
                code = completed.returncode
            except subprocess.TimeoutExpired:
                code = "timeout"
            finally:
                if worker is not None:
                    server.shutdown()
                    worker.join()
                if config.exists():
                    shutil.copyfile(config, scenario / "profile-after.yaml")
                shutil.rmtree(install)
            passed = (code == 0 and (scenario / f"{name}.txt").is_file()
                      and (scenario / f"{name}.png").is_file())
            if name == "isd-only":
                passed = passed and "TCP connection" in server.trace.read_text(encoding="utf-8")
            result = f"{name} {'PASS' if passed else 'FAIL'} exit={code}"
            print(result, flush=True)
            results.append((passed, result))
            (evidence / "results.txt").write_text(
                "".join(line + "\n" for _, line in results), encoding="utf-8")
    return all(passed for passed, _ in results)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path)
    parser.add_argument("evidence", type=Path)
    args = parser.parse_args()
    raise SystemExit(0 if run(args.executable.resolve(), args.evidence.resolve()) else 1)
