"""Inspect and repair the configuration addresses of an installed BRP-TU."""
import argparse
from contextlib import ExitStack, contextmanager
from dataclasses import dataclass
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

import yaml


PROFILE = Path("data/stand_brp.yaml")
EXE = "tu_app.exe"
PORT = re.compile(r"COM[1-9][0-9]*", re.I)


class Blocked(ValueError):
    pass


@dataclass(frozen=True)
class Instrument:
    port: str
    model: str
    serial: str


class UniqueLoader(yaml.SafeLoader):
    def construct_mapping(self, node, deep=False):
        result = {}
        for key_node, value_node in node.value:
            key = self.construct_object(key_node, deep=deep)
            if key in result:
                raise Blocked(f"Дублированный ключ YAML: {key}")
            result[key] = self.construct_object(value_node, deep=deep)
        return result


def power_shell(script, **extra_env):
    return subprocess.run(
        ["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", script],
        env=dict(os.environ, **extra_env), capture_output=True, check=True,
        encoding="utf-8", timeout=20, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
    ).stdout.strip()


def shortcut_target(path):
    return Path(power_shell(
        r"[Console]::OutputEncoding = [Text.Encoding]::UTF8; "
        r"(New-Object -ComObject WScript.Shell).CreateShortcut($env:BRP_SHORTCUT).TargetPath",
        BRP_SHORTCUT=str(path.resolve()),
    ))


def installation(path=None):
    if path is not None:
        if path.suffix.lower() == ".lnk":
            path = shortcut_target(path)
        directory = path if path.is_dir() else path.parent
        if (directory / EXE).is_file() and (directory / PROFILE).is_file():
            return directory.resolve()
        raise Blocked(f"Нужны {EXE} и {PROFILE} в комплекте поставки: {path}")

    tool_directory = Path(sys.executable if getattr(sys, "frozen", False) else __file__).resolve().parent
    # A launcher placed in the selected delivery takes priority over
    # other installed copies and artifacts left from older releases.
    if (tool_directory / EXE).is_file() and (tool_directory / PROFILE).is_file():
        return tool_directory
    roots = [Path.cwd(), tool_directory]
    if os.name == "nt":
        roots.append(Path("C:/Orbita"))
    candidates = set()
    for root in roots:
        for directory in (root, *root.glob("BRP*"), *root.glob("deploy/BRP*")):
            if (directory / EXE).is_file() and (directory / PROFILE).is_file():
                candidates.add(directory.resolve())
    if not candidates and os.name == "nt":
        desktop = power_shell(
            r"[Console]::OutputEncoding = [Text.Encoding]::UTF8; "
            r"[Environment]::GetFolderPath('DesktopDirectory')"
        )
        for folder in (Path.cwd(), Path(desktop)) if desktop else (Path.cwd(),):
            for shortcut in folder.glob("*.lnk"):
                if "brp" not in shortcut.stem.casefold() and "брп" not in shortcut.stem.casefold():
                    continue
                try:
                    target = shortcut_target(shortcut)
                except subprocess.CalledProcessError:
                    continue
                if target.name.casefold() == EXE and target.is_file() and (target.parent / PROFILE).is_file():
                    candidates.add(target.parent.resolve())
    if len(candidates) != 1:
        raise Blocked("Комплект не определён однозначно. Укажите --path с папкой, tu_app.exe или ярлыком."
                      + (" Найдены: " + ", ".join(map(str, sorted(candidates))) if candidates else ""))
    return candidates.pop()


def load_profile(raw):
    config = yaml.load(raw, Loader=UniqueLoader)
    if not isinstance(config, dict) or type(config.get("schema")) is not int or config["schema"] != 1:
        raise Blocked("Нужен профиль БРП со schema: 1.")
    if not all(isinstance(config.get(section), dict) for section in ("akip", "stimulus_akip", "rs485", "isd")):
        raise Blocked("В профиле отсутствует секция АКИП, RS-485 или ИСД.")
    return config


def map_roles(config, devices):
    roles = {}
    names = ("akip", "stimulus_akip") if config["stimulus_akip"].get("enabled", True) else ("akip",)
    for role in names:
        section = config[role]
        serial, model = section.get("serial"), section.get("expected_idn")
        if not isinstance(serial, str) or not serial.strip() or not isinstance(model, str) or not model.strip():
            raise Blocked(f"{role}: нужны подтверждённые модель и SN в профиле. Назначение роли требует проверки цепи.")
        matches = [item for item in devices if item.model.upper() == model.upper() and item.serial == serial]
        if len(matches) != 1:
            raise Blocked(f"{role}: для {model} SN {serial} найдено совпадений: {len(matches)}.")
        roles[role] = matches[0]
    if len({item.port for item in roles.values()}) != len(roles):
        raise Blocked("Один АКИП соответствует двум ролям.")
    return roles


def profile_changes(config, roles, baremetal):
    updates = {(role, "port"): item.port for role, item in roles.items()
               if config[role].get("port") != item.port}
    old_counter = str(config["rs485"].get("port") or "").strip().upper()
    if old_counter in {item.port for item in roles.values()}:
        if not baremetal:
            raise Blocked(f"{old_counter} занят АКИП и зарезервирован в RS-485. "
                          "Для подтверждённой baremetal-сборки укажите --baremetal.")
        updates[("rs485", "port")] = ""
    return updates


def patch_profile(raw, updates):
    encoding = "utf-8-sig" if raw.startswith(b"\xef\xbb\xbf") else "utf-8"
    source = raw.decode(encoding)
    root = yaml.compose(source)
    edits = []

    def lookup(mapping, key):
        if not isinstance(mapping, yaml.MappingNode):
            raise Blocked(f"Ожидалась секция YAML для {key}.")
        for name, value in mapping.value:
            if name.value == key:
                return value
        raise Blocked(f"В профиле отсутствует поле {key}.")

    for (section, field), new_value in updates.items():
        node = lookup(lookup(root, section), field)
        if not isinstance(node, yaml.ScalarNode) or node.start_mark.line != node.end_mark.line:
            raise Blocked(f"{section}.{field}: ожидается однострочное значение.")
        edits.append((node.start_mark.index, node.end_mark.index, json.dumps(new_value)))
    for start, end, value in sorted(edits, reverse=True):
        source = source[:start] + value + source[end:]
    after = source.encode(encoding)
    expected = load_profile(raw)
    for (section, field), value in updates.items():
        expected[section][field] = value
    if load_profile(after) != expected:
        raise Blocked("Проверка изменений профиля не прошла.")
    return after


def backup_and_replace(path, before, after):
    if before == after:
        return None
    if path.read_bytes() != before:
        raise Blocked(f"Файл изменился во время проверки: {path}")
    with tempfile.NamedTemporaryFile(prefix=path.name + ".", suffix=".bak", dir=path.parent, delete=False) as backup:
        backup.write(before)
    with tempfile.NamedTemporaryFile(prefix=path.name + ".", suffix=".tmp", dir=path.parent, delete=False) as tmp:
        temp_path = Path(tmp.name)
        tmp.write(after)
        tmp.flush()
        os.fsync(tmp.fileno())
    try:
        shutil.copymode(path, temp_path)
        if path.read_bytes() != before:
            raise Blocked(f"Файл изменился во время записи: {path}")
        os.replace(temp_path, path)
    finally:
        temp_path.unlink(missing_ok=True)
    return backup.name


@contextmanager
def maintenance_lock(reports):
    reports.mkdir(parents=True, exist_ok=True)
    lock = reports / "brp-power.lock"
    try:
        handle = lock.open("xb")
    except FileExistsError as exc:
        raise Blocked(f"Есть блокировка БРП: {lock}. Закройте приложение; выясните владельца блокировки.") from exc
    try:
        with handle:
            handle.write(f"{os.getpid()}\n{Path(sys.executable).stem}\n{socket.gethostname()}\n".encode())
            handle.flush()
            yield
    finally:
        lock.unlink()


@contextmanager
def serial_session(port):
    import serial

    with serial.Serial(port=None, baudrate=115200, timeout=0.8, write_timeout=0.8,
                       rtscts=False, dsrdtr=False) as channel:
        channel.dtr = False
        channel.rts = False
        channel.port = port
        channel.open()
        time.sleep(0.02)
        channel.reset_input_buffer()

        def send(command):
            channel.write(command.encode("ascii") + b"\n")
            if not command.endswith("?"):
                # Пауза между командами как в драйвере АКИП беты.
                time.sleep(0.1)
                return None
            reply = channel.read_until(b"\n", 512)
            if not reply.endswith(b"\n"):
                raise Blocked(f"{port}: нет полного ответа на {command}.")
            return reply.decode("ascii").strip()

        yield send


def identify(send, port):
    fields = tuple(field.strip() for field in send("*IDN?").split(","))
    if len(fields) < 3 or fields[1].upper() != "AKIP-1160/6" or not fields[2]:
        raise Blocked(f"{port}: модель или серийный номер АКИП не подтверждены.")
    return fields[1], fields[2]


def output_state(send):
    return {"0": "OFF", "1": "ON", "OFF": "OFF", "ON": "ON"}.get(send("OUTP?").upper(), "?")


def probe(port):
    with serial_session(port) as send:
        model, serial = identify(send, port)
        return Instrument(port, model, serial)


def discover_akip(config, available, status):
    known_ports = {
        str(config[key].get("port") or "").upper() for key in ("akip", "stimulus_akip")
    }
    candidates = [name for name, item in available.items()
                  if PORT.fullmatch(name) and (item.vid is not None or name in known_ports)]
    devices = []
    for port in sorted(candidates, key=lambda name: (name not in known_ports, int(name[3:]))):
        status(f"Поиск АКИП · {port}")
        try:
            devices.append(probe(port))
        except (Blocked, OSError, UnicodeError):
            # USB COM may be occupied or belong to a different instrument.
            continue
    return devices


def prepare_station(status, directory=None):
    from serial.tools import list_ports

    directory = installation(directory)
    status(f"Найдена сборка · {directory}")
    if power_shell(r"@(Get-Process -Name tu_app -ErrorAction SilentlyContinue) | "
                   r"ForEach-Object { $_.Id }; exit 0"):
        raise Blocked("БРП уже открыт. Закройте его и повторите подготовку.")
    profile = directory / PROFILE
    reports = Path(os.environ.get("TU_REPORT_DIR") or
                   ((Path("C:/Orbita") if Path("C:/Orbita").exists() else directory) / "reports"))
    with maintenance_lock(reports):
        raw = profile.read_bytes()
        config = load_profile(raw)
        available = {item.device.upper(): item for item in list_ports.comports()}
        roles = map_roles(config, discover_akip(config, available, status))
        # This launcher is distributed for the baremetal BRP-TU release.
        updates = profile_changes(config, roles, baremetal=True)
        changed = patch_profile(raw, updates) if updates else raw
        status("Выключаю управляемые АКИП и задаю уставки")
        configure_power(power_settings(config, roles))
        if updates:
            backup_and_replace(profile, raw, changed)
    status("Подготовка завершена. Запускаю БРП")
    child = launch_brp(directory)
    try:
        code = child.wait(timeout=1.5)
    except subprocess.TimeoutExpired:
        return directory
    raise Blocked(f"БРП закрылся при запуске (код {code}). Проверьте комплект программы.")


def launch_brp(directory):
    if not getattr(sys, "frozen", False):
        return subprocess.Popen([str(directory / EXE)], cwd=directory)

    # The Qt application must load its own libraries, not the launcher's DLLs.
    import ctypes
    set_directory = ctypes.windll.kernel32.SetDllDirectoryW
    set_directory(None)
    try:
        return subprocess.Popen([str(directory / EXE)], cwd=directory)
    finally:
        set_directory(sys._MEIPASS)


def power_settings(config, roles):
    settings = {}
    for role, item in roles.items():
        section = config[role]
        if role == "akip" and section.get("external", False):
            continue
        voltage = float(section["voltage_v"]) if role == "akip" else 0.0
        ovp = float(section["ovp_v"])
        ocp = float(section["ocp_a"])
        max_voltage, max_current = (40.0, 2.0) if role == "akip" else (60.0, 10.0)
        if not (0 < ovp <= max_voltage and 0.5 <= ocp <= max_current
                and 0 <= voltage <= ovp and (role != "akip" or 24 <= voltage <= 35)):
            raise Blocked(f"{role}: уставки в профиле выходят за пределы БРП.")
        settings[role] = (item, voltage, ovp, ocp)
    return settings


def configure_power(settings):
    # Удерживаем проверенные порты до окончания подготовки обоих источников.
    with ExitStack() as sessions:
        exchanges = {}
        for role, (item, _, _, _) in settings.items():
            send = sessions.enter_context(serial_session(item.port))
            model, serial = identify(send, item.port)
            if (model.upper(), serial) != (item.model.upper(), item.serial):
                raise Blocked(f"{item.port}: АКИП сменился после обнаружения.")
            exchanges[role] = send

        errors = []
        for role, send in exchanges.items():
            try:
                send("OUTP OFF")
                if not any(output_state(send) == "OFF" for _ in range(3)):
                    raise Blocked("Выход не подтвердил OFF.")
            except (Blocked, OSError, UnicodeError) as error:
                errors.append(f"{role}: {error}")
        if errors:
            raise Blocked("Уставки не изменены. " + " ".join(errors))

        for role, (_, voltage, ovp, ocp) in settings.items():
            send = exchanges[role]
            send(f"VOLT:LIM {ovp:.3f}")
            send(f"CURR:LIM {ocp:.3f}")
            send(f"VOLT {voltage:.3f}")


def run(args):
    if os.name != "nt":
        raise Blocked("Для проверки приборов и ярлыка нужен Windows.")
    import serial
    from serial.tools import list_ports

    directory = installation(args.path)
    print(f"Комплект: {directory}")
    processes = power_shell(r"@(Get-Process -Name tu_app -ErrorAction SilentlyContinue) | "
                            r"ForEach-Object { $_.Id }; exit 0")
    if processes:
        raise Blocked("Закройте БРП перед опросом COM и изменением файлов.")
    available = {item.device.upper(): item for item in list_ports.comports()}
    for name, item in sorted(available.items()):
        print(f"{name}  {item.description}")
    if args.pnp:
        pnp = power_shell(
            r"[Console]::OutputEncoding = [Text.Encoding]::UTF8; "
            r"Get-PnpDevice -PresentOnly -ErrorAction Stop | Where-Object { "
            r"$_.InstanceId -match 'VID_164E&PID_0DAD' -or "
            r"$_.FriendlyName -match 'E20.?10|L.?Card' } | "
            r"ForEach-Object { '{0}  {1}  {2}' -f $_.Status,$_.FriendlyName,$_.InstanceId }"
        )
        print("Кандидаты В7 и Е20-10 в PnP:")
        print(pnp or "Совпадений по известным идентификаторам и именам нет.")
    if not args.port and not args.apply:
        print("Список COM выведен. Для настройки укажите --apply и при необходимости --port.")
        return
    reports = Path(args.lock_directory or os.environ.get("TU_REPORT_DIR") or
                   ((Path("C:/Orbita") if Path("C:/Orbita").exists() else directory) / "reports"))
    profile = directory / PROFILE
    with maintenance_lock(reports):
        raw = profile.read_bytes()
        config = load_profile(raw)
        expected_roles = ["akip"]
        if config["stimulus_akip"].get("enabled", True):
            expected_roles.append("stimulus_akip")
        ports = sorted({str(port or "").upper() for port in (
            args.port or [config[role].get("port") for role in expected_roles])})
        if not all(PORT.fullmatch(port) and port in available for port in ports):
            raise Blocked("COM АКИП не найден. Укажите фактические порты через --port.")

        if args.check_isd:
            host = config["isd"].get("host")
            if not isinstance(host, str) or not host.strip():
                raise Blocked("В профиле отсутствует адрес ИСД.")
            try:
                with socket.create_connection((host, 80), timeout=2):
                    print(f"ИСД {host}:80 доступен по TCP.")
            except OSError as exc:
                print(f"ИСД {host}:80 недоступен по TCP: {exc}")
        devices = []
        for port in ports:
            try:
                item = probe(port)
            except (Blocked, OSError, UnicodeError, serial.SerialException) as exc:
                raise Blocked(f"{port}: ошибка опроса. {exc}") from exc
            devices.append(item)
            print(f"{item.port}  {item.model}  SN {item.serial}")
        roles = map_roles(config, devices)

        updates = profile_changes(config, roles, args.baremetal)
        changed_profile = patch_profile(raw, updates) if updates else raw
        settings = power_settings(config, roles)
        for (section, field), value in updates.items():
            print(f"{section}.{field}: {config[section].get(field)!r} → {value!r}")
        for role, (item, voltage, ovp, ocp) in settings.items():
            print(f"{role} на {item.port}: OFF, OVP {ovp:g} В, OCP {ocp:g} А, уставка {voltage:g} В.")
        if not args.apply:
            print("Предпросмотр. Для настройки укажите --apply.")
            return
        configure_power(settings)
        if updates:
            print(f"Резервная копия: {backup_and_replace(profile, raw, changed_profile)}")
        print("Подготовка выполнена. Запустите штатную проверку БРП.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--path", type=Path, help="Папка БРП, tu_app.exe или его ярлык")
    parser.add_argument("--port", action="append", help="COM АКИП при переезде. По умолчанию используются порты из профиля")
    parser.add_argument("--lock-directory", "--reports", type=Path,
                        help="Каталог блокировки БРП при отдельном TU_REPORT_DIR")
    parser.add_argument("--baremetal", action="store_true", help="В сборке счётчик RS-485 аппаратный")
    parser.add_argument("--pnp", action="store_true", help="Показать признаки В7 и Е20-10 в Windows PnP")
    parser.add_argument("--check-isd", action="store_true", help="Проверить TCP 80 ИСД из профиля")
    parser.add_argument("--apply", action="store_true", help="Выключить АКИП, записать уставки и обновить COM в профиле")
    args = parser.parse_args()
    try:
        run(args)
    except (OSError, ValueError, TypeError, KeyError, ImportError, yaml.YAMLError, subprocess.SubprocessError) as exc:
        print(f"Остановлено. {exc}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
