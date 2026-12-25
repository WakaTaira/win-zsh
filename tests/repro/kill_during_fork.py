"""fork や外部プログラム起動の途中でプロセス木ごと強制終了しても、残骸が残らないことを確かめる。

使い方: python kill_during_fork.py <zsh.exe> [回数]   期待値: 残骸 0
"""

from __future__ import annotations

import os
import random
import subprocess
import sys
import time
import uuid
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
from peer import identify, identify_program, terminate, terminate_tree  # noqa: E402

LOOP = "while true; do x=$(:); y=$(cmd.exe /c ver); (:) | (:); done"


def survivors(mark: str) -> list[str]:
    """目印を引数に含む zsh.exe の PID を返す。"""
    query = f"Get-CimInstance Win32_Process -Filter \"Name='zsh.exe'\" | ? CommandLine -like '*{mark}*' | % ProcessId"
    done = subprocess.run(
        ["pwsh", "-NoProfile", "-Command", query],
        capture_output=True,
        text=True,
        check=True,
    )
    return done.stdout.split()


def main() -> int:
    exe, rounds = sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 100
    mark = f"killtest-{uuid.uuid4().hex}"
    started = identify(os.getpid()).born
    for _ in range(rounds):
        proc = subprocess.Popen(
            [exe, "-fc", LOOP, mark],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        time.sleep(random.uniform(0.1, 0.25))
        terminate_tree(identify(proc.pid))
        proc.wait()
    time.sleep(2)
    left = survivors(mark)
    print(f"残骸 {len(left)}")
    for pid in left:
        terminate(identify_program(int(pid), started))
    return 1 if left else 0


if __name__ == "__main__":
    sys.exit(main())
