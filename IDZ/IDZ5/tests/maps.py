from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import random
import re
import subprocess as sp
import tempfile

# Независимо восстанавливаем перемещения из событий и считаем достижимые клетки.
bin_dir = Path(__file__).resolve().parents[1] / "build" / "cmake-debug"

def verify(seed):
    rng = random.Random(seed)
    rows, cols = rng.randint(1, 8), rng.randint(2, 8)
    starts = rng.sample(range(rows * cols), 2)
    cells = ["." if rng.random() > .25 or i in starts else "#" for i in range(rows * cols)]
    config = f"{rows} {cols}\n1 2 3\n{'CR'[seed%2]} {int(seed%5!=0)}\n"
    config += " ".join(str(x) for i in starts for x in divmod(i, cols)) + "\n0\n"
    config += "\n".join("".join(cells[i:i+cols]) for i in range(0, len(cells), cols)) + "\n"
    with tempfile.TemporaryDirectory() as folder:
        root = Path(folder)
        (root / "input.txt").write_text(config)
        procs = []
        try:
            server = sp.Popen([bin_dir / "garden5_server", "127.0.0.1", "0", "watch", "input.txt"],
                              cwd=root, stdout=sp.PIPE, text=True)
            procs.append(server)
            port = server.stdout.readline().split()[2]
            for id in (1, 2):
                procs.append(sp.Popen([bin_dir / "garden5_worker", "127.0.0.1", port, str(id)],
                                       stdout=sp.DEVNULL))
            result = server.wait(timeout=9)
            assert result in (0, 2)
            for child in procs[1:]:
                assert child.wait(timeout=2) == result
        except Exception:
            print(seed, config, (root / "garden.log").read_text()[-2500:], flush=True)
            raise
        finally:
            for p in procs:
                if p.poll() is None:
                    p.kill()
                p.wait()
        log = (root / "garden.log").read_text()
    pos, reserved, work = starts[:], [None, None], [None, None]
    done = set()
    for m in re.finditer(r"^INFO Садовник ([12]): (.*)$", log, re.M):
        id = int(m[1])-1
        event = m[2]
        points = [int(r)*cols+int(c) for r,c in re.findall(r"\((\d+),(\d+)\)", event)]
        if event.startswith("начал переход"):
            old, dest = points
            assert old == pos[id] and reserved[id] is None
            assert cells[dest] == "." and dest not in (pos[1-id], reserved[1-id])
            assert sum(abs(x-y) for x,y in zip(divmod(old,cols),divmod(dest,cols))) == 1
            reserved[id] = dest
        elif event.startswith("закончил переход"):
            assert reserved[id] == points[0]
            pos[id], reserved[id] = points[0], None
        elif event.startswith("начал обработку"):
            assert pos[id] == points[0] and pos[id] not in done
            work[id] = pos[id]
        elif event.startswith("закончил обработку"):
            assert points[0] == work[id] and points[0] not in done
            done.add(points[0])
            work[id] = None
        elif event.startswith("закончил маршрут"):
            pos[id] = None
    count, total = map(int, re.search(r"Итог: обработано (\d+) из (\d+)", log).groups())
    reachable = set(starts)
    queue = starts[:]
    for i in queue:
        r,c = divmod(i,cols)
        for dr,dc in [(0,1),(0,-1),(1,0),(-1,0)]:
            rr,cc = r+dr,c+dc
            j = rr*cols+cc
            if 0 <= rr < rows and 0 <= cc < cols and cells[j] == "." and j not in reachable:
                queue.append(j)
                reachable.add(j)
    assert count == len(done) and total == len(reachable) and done <= reachable
    assert (result == 0) == (count == total)
    return result

with ThreadPoolExecutor(max_workers=5) as pool:
    results = list(pool.map(verify, range(300)))
print(f"Randomized maps: {len(results)}, complete: {results.count(0)}, blocked: {results.count(2)}")
