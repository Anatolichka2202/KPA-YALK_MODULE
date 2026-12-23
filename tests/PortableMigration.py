"""Exercise the release migration entry point with isolated fixture data."""

import argparse
from contextlib import closing
import json
import shutil
import sqlite3
import subprocess
import sys
from pathlib import Path


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("executable", type=Path)
    parser.add_argument("release_data", type=Path)
    parser.add_argument("scratch", type=Path)
    args = parser.parse_args()
    args.scratch.mkdir()
    source = args.scratch / "previous data"
    target = args.scratch / "new data"
    shutil.copytree(args.release_data, source)
    target.mkdir()
    inner = source / "stand_brp.yaml"
    outer = args.scratch / "stand_brp.yaml"
    outer.write_bytes(inner.read_bytes() + b"\n# external test profile\n")
    definitions = source / "frame_checks.yaml"
    definitions.write_bytes(definitions.read_bytes() + b"\n# retain only in archive\n")
    addresses = source / "brp_addresses.json"
    old = json.loads(addresses.read_text(encoding="utf-8"))
    old["schema"] = 1
    for profile in old["sets"]:
        for channel in profile["channels"]:
            del channel["enabled"]
    addresses.write_text(json.dumps(old), encoding="utf-8")
    database = source / "parameters.db"
    subprocess.run([sys.executable, "-c", """
import os, sqlite3, sys
db = sqlite3.connect(sys.argv[1])
db.execute("pragma journal_mode=wal")
db.execute("create table qa_wal(value text)")
db.execute("insert into qa_wal values ('committed')")
db.commit()
os._exit(0)
""", database], check=True)
    wal = Path(str(database) + "-wal")
    assert wal.is_file(), "fixture has no WAL"
    original = database.read_bytes(), wal.read_bytes()
    command = [args.executable.resolve(), "--migrate-portable-state", source, outer, target]
    for _ in range(2):
        subprocess.run(command, check=True)
        assert (database.read_bytes(), wal.read_bytes()) == original
        assert (target / "stand_brp.yaml").read_bytes() == outer.read_bytes()
        assert (target / ".brp-preserved/stand_brp.previous-runtime.yaml").read_bytes() == inner.read_bytes()
        assert (target / ".brp-preserved/frame_checks.yaml").read_bytes() == definitions.read_bytes()
        assert (target / "frame_checks.yaml").read_bytes() == (args.release_data / "frame_checks.yaml").read_bytes()
        new = json.loads((target / "brp_addresses.json").read_text(encoding="utf-8"))
        assert new["schema"] == 2 and new["sets"][0]["title"] == old["sets"][0]["title"]
        with closing(sqlite3.connect(target / "parameters.db")) as db:
            assert db.execute("pragma user_version").fetchone() == (1,)
            assert db.execute("pragma quick_check").fetchone() == ("ok",)
            assert db.execute("select value from qa_wal").fetchone() == ("committed",)
        assert not (target / "parameters.db-wal").exists()
    health = [args.executable.resolve(), "--check-release-data", target]
    subprocess.run(health, check=True)
    for name, invalid in {
        ".brp-data-v1": b"99\n",
        "frame_checks.yaml": b"schema: 1\nchecks: []\n",
        "e2010_monitor.json": b'{"schema":99}',
        "yagr_wiring.yaml": b"routes: []\n",
        "parameters.db": b"invalid SQLite",
    }.items():
        file = target / name
        data = file.read_bytes()
        try:
            file.write_bytes(invalid)
            assert subprocess.run(health).returncode == 1, name
        finally:
            file.write_bytes(data)
    subprocess.run(health, check=True)
    outer.write_text("schema: 999\n", encoding="utf-8")
    assert subprocess.run(command).returncode == 1
    assert not (target / ".brp-data-v1").exists()
    assert (database.read_bytes(), wal.read_bytes()) == original
    print("YAML conflict, JSON v1 to v2, SQLite WAL and rejection of invalid release files verified.")


if __name__ == "__main__":
    main()
