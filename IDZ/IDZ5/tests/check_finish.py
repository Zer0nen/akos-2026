"""Проверка завершения ИДЗ-5 при задержке UDP. Нужны Linux и Python 3.

После сборки из папки IDZ5 запустите python3 tests/check_finish.py
или укажите первым аргументом путь к каталогу со сборкой.
Код 0 означает успех всех сценариев, код 1 означает расхождение.
Файлы тестовых карт и журналов создаются во временных каталогах.
"""

import socket
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

IP = "127.0.0.1"
BIN = Path(sys.argv[1] if len(sys.argv) > 1 else "build/cmake-debug").resolve()
FULL = "30 30\n1 2 2\nC 1\n0 0 29 29\n0\n" + ("." * 30 + "\n") * 30
SPARSE = (
    "30 30\n1 1 1\nC 1\n0 0 29 29\n100\n"
    + "." + "#" * 29 + "\n"
    + ("#" * 30 + "\n") * 28
    + "#" * 28 + "..\n"
)


def check(config, expected, client, delay_ms):
    """Только один клиент подключается через локальный ретранслятор."""
    print(f"\n{client}, задержка {delay_ms} мс, план {expected} клеток", flush=True)
    with tempfile.TemporaryDirectory() as tmp, socket.socket(
        socket.AF_INET, socket.SOCK_DGRAM
    ) as relay:
        root = Path(tmp)
        (root / "map.txt").write_text(config, encoding="utf-8")
        processes = {}
        stop = threading.Event()
        relay.bind((IP, 0))
        relay.settimeout(0.1)

        def launch(name, program, *args):
            with (root / name).open("wb") as out:
                processes[name] = subprocess.Popen(
                    [BIN / ("garden5_" + program), IP, *map(str, args)],
                    cwd=root, stdout=out, stderr=subprocess.STDOUT
                )

        def read(name):
            return (root / name).read_text(encoding="utf-8", errors="replace")

        def wait_for(name, text):
            deadline = time.monotonic() + 4
            while text not in read(name):
                if time.monotonic() > deadline:
                    raise RuntimeError(f"{name} не вывел «{text}»\n{read(name)[-400:]}")
                time.sleep(0.005)

        def forward():
            # Добавляем паузу при передаче от сервера, пакеты не отбрасываем.
            target = None
            while not stop.is_set():
                try:
                    data, addr = relay.recvfrom(65535)
                except socket.timeout:
                    continue
                if addr == (IP, port):
                    if target is not None:
                        if delay_ms:
                            time.sleep(delay_ms / 1000)
                        relay.sendto(data, target)
                elif addr[0] == IP and (target is None or addr == target):
                    target = addr
                    relay.sendto(data, (IP, port))

        def destination(name):
            return relay.getsockname()[1] if name == client else port

        thread = threading.Thread(target=forward, daemon=True)
        try:
            launch("server", "server", 0, "watch", "map.txt")
            wait_for("server", "READY")
            port = int(read("server").split()[2])
            thread.start()
            launch("view", "view", destination("view"))
            wait_for("view", "нет связи")
            launch("worker1", "worker", destination("worker1"), 1)
            wait_for("worker1", "подключился")
            launch("worker2", "worker", destination("worker2"), 2)
            codes = {name: p.wait(timeout=20) for name, p in processes.items()}
            print("Коды выхода", codes)
            for line in read("server").splitlines():
                if line.startswith("UDP"):
                    print(line)
            frames = [s for s in read("view").splitlines() if s.startswith("Обработано ")]
            print(frames[-1] if frames else "Нет кадров")
            ok = bool(frames and f"Обработано {expected} из {expected}." in frames[-1])
            ok = ok and "без подтверждения 0." in read("server")
            replay = subprocess.run(
                [BIN / "garden5_view", "--replay", "garden.log", "0"],
                cwd=root, stdout=subprocess.PIPE, timeout=5
            )
            if replay.returncode or replay.stdout != (root / "view").read_bytes():
                print("Трансляция не совпадает с журналом")
                ok = False
            for name, code in codes.items():
                if code or (name != "server" and "(код 0)." not in read(name)):
                    print(name, read(name).splitlines()[-2:])
                    ok = False
            print("OK" if ok else "ОШИБКА")
            return ok
        finally:
            stop.set()
            for proc in processes.values():
                if proc.poll() is None:
                    proc.kill()
                proc.wait()
            if thread.is_alive():
                thread.join()


def check_stalled():
    """Клиент повторяет прежнее подтверждение и не принимает новые данные."""
    with tempfile.TemporaryDirectory() as tmp, socket.socket(
        socket.AF_INET, socket.SOCK_DGRAM
    ) as viewer:
        (Path(tmp) / "map.txt").write_text(FULL, encoding="utf-8")
        proc = subprocess.Popen(
            [BIN / "garden5_server", IP, "0", "watch", "map.txt"],
            cwd=tmp, stdout=subprocess.PIPE, text=True
        )
        try:
            viewer.settimeout(3)
            viewer.connect((IP, int(proc.stdout.readline().split()[2])))
            viewer.send(b"HELLO 123 0")
            if not viewer.recv(1200).startswith(b"123 1\nVIEW "):
                return False
            viewer.send(b"ACK 123 1 0")
            if viewer.recv(1200) != b"123 0\n":
                return False
            proc.terminate()
            start = time.monotonic()
            while proc.poll() is None and time.monotonic() - start < 5:
                viewer.send(b"ACK 123 1 0")
                time.sleep(0.1)
            elapsed = time.monotonic() - start
            print(f"Повтор старого ACK. Сервер завершился через {elapsed:.1f} с")
            return (proc.poll() == 143 and 1.9 <= elapsed < 5
                    and "без подтверждения 1." in proc.stdout.read())
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait()
            proc.stdout.close()


if __name__ == "__main__":
    results = [
        check(FULL, 900, "view", 0),
        check(FULL, 900, "view", 3),
        check(SPARSE, 3, "worker1", 0),
        check(SPARSE, 3, "worker1", 40),
        check_stalled(),
    ]
    sys.exit(0 if all(results) else 1)
