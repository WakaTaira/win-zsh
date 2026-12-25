#!/usr/bin/env python3
"""fork・パイプ・外部コマンド・シグナル・プロセス置換・ソケットなどを繰り返し、漏れと残骸が無いことを確かめる。

長く動き続ける zsh を並列に動かし、負荷 (tests/soak.zsh) を 1 周するたびに、その zsh と Broker の
ハンドル数とメモリ、プロセス表の使用数、動いているプロセスの数を測る。暖まった後も増え続けるもの、
結果の誤り、終了後に残ったプロセスのいずれかがあれば失敗とする。

使い方:
    python tests/soak.py [zsh.exe のパス] [--time 1m|10m|24h] [-j 並列数] [-k 負荷の名前] [--csv ファイル] [--trace ファイル]
"""

from __future__ import annotations

import argparse
import csv
import ctypes as ct
import os
import queue
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from ctypes import wintypes as wt
from pathlib import Path

from offscreen import ensure_offscreen

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
import shmdump  # noqa: E402

CREATE_SUSPENDED, CREATE_NO_WINDOW = 0x4, 0x08000000
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
JOB_KILL_ON_CLOSE = 0x2000
JOB_ACCOUNTING, JOB_PROCESS_LIST, JOB_EXTENDED_LIMITS = 1, 3, 9
ROUND_TIMEOUT = 120
IDLE_PROCESSES = 3  # 待っている間に居てよい、zsh・Broker・conhost
SETTLE_SECONDS = 10
# 暖まった後の前半と後半の最大値の差が、これを超えたら漏れとみなす (メモリの単位は KB)
TOLERANCE = {
    "zsh_handles": 10,
    "zsh_kb": 1024,
    "broker_handles": 10,
    "broker_kb": 2048,
    "slots": 2,
    "processes": 0,
}

K32 = ct.WinDLL("kernel32", use_last_error=True)
K32.CreateJobObjectW.restype = K32.OpenProcess.restype = wt.HANDLE
K32.OpenProcess.argtypes = [wt.DWORD, wt.BOOL, wt.DWORD]
K32.AssignProcessToJobObject.argtypes = [wt.HANDLE, wt.HANDLE]
K32.SetInformationJobObject.argtypes = [wt.HANDLE, ct.c_int, ct.c_void_p, wt.DWORD]
K32.QueryInformationJobObject.argtypes = [
    wt.HANDLE,
    ct.c_int,
    ct.c_void_p,
    wt.DWORD,
    ct.c_void_p,
]
K32.GetProcessHandleCount.argtypes = [wt.HANDLE, ct.POINTER(wt.DWORD)]
K32.K32GetProcessMemoryInfo.argtypes = [wt.HANDLE, ct.c_void_p, wt.DWORD]
K32.QueryFullProcessImageNameW.argtypes = [
    wt.HANDLE,
    wt.DWORD,
    wt.LPWSTR,
    ct.POINTER(wt.DWORD),
]
K32.CloseHandle.argtypes = [wt.HANDLE]
NTDLL = ct.WinDLL("ntdll")
NTDLL.NtResumeProcess.argtypes = [wt.HANDLE]


class MemoryCounters(ct.Structure):
    _fields_ = [
        ("cb", wt.DWORD),
        ("page_faults", wt.DWORD),
        *((f"size{i}", ct.c_size_t) for i in range(8)),
        ("private_bytes", ct.c_size_t),
    ]


class Accounting(ct.Structure):
    _fields_ = [
        ("times", ct.c_int64 * 4),
        ("page_faults", wt.DWORD),
        ("total", wt.DWORD),
        ("active", wt.DWORD),
        ("terminated", wt.DWORD),
    ]


class Job:
    """zsh とその子孫をまとめる Job。閉じると、残っているプロセスもすべて終わる。"""

    def __init__(self) -> None:
        self.handle = K32.CreateJobObjectW(None, None)
        limits = (ct.c_byte * 144)()  # JOBOBJECT_EXTENDED_LIMIT_INFORMATION
        ct.c_uint32.from_buffer(limits, 16).value = JOB_KILL_ON_CLOSE
        if not K32.SetInformationJobObject(
            self.handle, JOB_EXTENDED_LIMITS, limits, len(limits)
        ):
            raise ct.WinError(ct.get_last_error())

    def adopt(self, process: subprocess.Popen) -> None:
        handle = int(process._handle)
        if not K32.AssignProcessToJobObject(self.handle, handle):
            raise ct.WinError(ct.get_last_error())
        NTDLL.NtResumeProcess(handle)

    def accounting(self) -> Accounting:
        info = Accounting()
        K32.QueryInformationJobObject(
            self.handle, JOB_ACCOUNTING, ct.byref(info), ct.sizeof(info), None
        )
        return info

    def pids(self) -> list[int]:
        buffer = (ct.c_size_t * 4097)()
        K32.QueryInformationJobObject(
            self.handle, JOB_PROCESS_LIST, buffer, ct.sizeof(buffer), None
        )
        return list(buffer[1 : 1 + (buffer[0] >> 32)])

    def close(self) -> None:
        K32.CloseHandle(self.handle)


def usage(pid: int) -> tuple[int, int, str]:
    """プロセスのハンドル数、専有メモリ (KB)、実行ファイル名を返す。開けなければ、名前を ? とする。"""
    handle = K32.OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if not handle:
        return 0, 0, "?"
    count, memory = wt.DWORD(), MemoryCounters(cb=ct.sizeof(MemoryCounters))
    name, size = ct.create_unicode_buffer(1024), wt.DWORD(1024)
    K32.GetProcessHandleCount(handle, ct.byref(count))
    K32.K32GetProcessMemoryInfo(handle, ct.byref(memory), memory.cb)
    K32.QueryFullProcessImageNameW(handle, 0, name, ct.byref(size))
    K32.CloseHandle(handle)
    return count.value, memory.private_bytes // 1024, os.path.basename(name.value)


def free_port() -> int:
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


class Worker:
    """負荷を繰り返す zsh 1 つ分。"""

    def __init__(self, exe: Path, number: int, only: str, trace: str) -> None:
        self.number, self.rounds, self.load = number, 0, ""
        self.samples: list[dict[str, int]] = []
        self.broker_pid = 0
        self.failures: list[str] = []
        self.lines: queue.Queue[str | None] = queue.Queue()
        self.work = tempfile.mkdtemp(prefix="winzsh-soak-")
        self.job = Job()
        self.process = self.launch(exe, only, trace)
        self.job.adopt(self.process)
        self.process.stdin.reconfigure(newline="\n")
        threading.Thread(target=self.collect, daemon=True).start()

    def launch(self, exe: Path, only: str, trace: str) -> subprocess.Popen:
        env = {
            k: v for k, v in os.environ.items() if not k.startswith(("WINZSH_", "ZDOT"))
        }
        env |= {
            "PATH": f"{exe.parent}{os.pathsep}{env['PATH']}",
            "HOME": Path(self.work).as_posix(),
            "PORT": str(free_port()),
            "WINZSH_LISTEN_ADDRESS": "127.0.0.1",
            "ONLY": only,
        }
        if trace:
            env["WINZSH_TRACE"] = f"{trace}.{self.number}"
        return subprocess.Popen(
            [str(exe), "-f", str(ROOT / "tests" / "soak.zsh")],
            cwd=self.work,
            env=env,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            encoding="utf-8",
            errors="replace",
            creationflags=CREATE_SUSPENDED | CREATE_NO_WINDOW,
        )

    def collect(self) -> None:
        for line in self.process.stdout:
            self.lines.put(line.rstrip())
        self.lines.put(None)

    def send(self, text: str) -> None:
        try:
            self.process.stdin.write(text + "\n")
            self.process.stdin.flush()
        except OSError:
            self.failures.append("zsh が途中で終わった")

    def wait_for(self, word: str) -> bool:
        """word の行が来るまで待つ。それ以外の行は、誤りとして記録する。"""
        deadline = time.monotonic() + ROUND_TIMEOUT
        while True:
            try:
                line = self.lines.get(timeout=max(0, deadline - time.monotonic()))
            except queue.Empty:
                self.failures.append(
                    f"{self.rounds} 周目の {self.load} で停止した (動作中: {self.running()})"
                )
                return False
            if line is None:
                self.failures.append(
                    f"{self.rounds} 周目の {self.load} で zsh が終わった"
                )
                return False
            if line == word:
                return True
            if line.startswith("at "):
                self.load = line[3:]
            else:
                self.failures.append(f"{self.rounds} 周目の {self.load}: {line}")

    def running(self) -> list[str]:
        return [f"{usage(pid)[2]}({pid})" for pid in self.job.pids()]

    def settle(self, limit: int) -> None:
        """終わりかけのプロセスが消えるまで待つ。"""
        deadline = time.monotonic() + SETTLE_SECONDS
        while self.job.accounting().active > limit and time.monotonic() < deadline:
            time.sleep(0.01)

    def check_broker(self, pid: int) -> None:
        """Broker は落ちると自動で起動し直されるため、入れ替わりを異常終了の証拠とする。"""
        if self.broker_pid and pid != self.broker_pid:
            self.failures.append(
                f"{self.rounds} 周目までに Broker が落ちて起動し直された ({self.broker_pid} -> {pid})"
            )
        self.broker_pid = pid

    def sample(self) -> None:
        table = shmdump.open_table(self.process.pid)
        if not table:
            self.failures.append("プロセス表を開けない")
            return
        self.check_broker(table.broker_pid)
        zsh, broker = usage(self.process.pid), usage(table.broker_pid)
        if "?" in (zsh[2], broker[2]):
            self.failures.append(
                f"zsh か Broker が動いていない (zsh {zsh[2]}、Broker {broker[2]})"
            )
        self.samples.append(
            {
                "zsh_handles": zsh[0],
                "zsh_kb": zsh[1],
                "broker_handles": broker[0],
                "broker_kb": broker[1],
                "slots": len(shmdump.slots_of(table)),
                "processes": self.job.accounting().active,
            }
        )
        shmdump.close_table(table)

    def run(self, deadline: float, interval: float) -> None:
        next_sample = 0.0
        while time.monotonic() < deadline and not self.failures:
            self.rounds += 1
            self.send("go")
            if not self.wait_for("done"):
                return
            if time.monotonic() >= next_sample:
                self.settle(IDLE_PROCESSES)
                self.sample()
                next_sample = time.monotonic() + interval
        # 最後の測定より後に Broker が落ちた場合も見つける
        self.settle(IDLE_PROCESSES)
        self.sample()
        self.finish()

    def finish(self) -> None:
        self.send("stop")
        self.wait_for("bye")
        self.settle(0)
        if left := self.running():
            self.failures.append(f"終了後も残っている: {left}")

    def close(self) -> int:
        """後始末をして、これまでに動いたプロセスの総数を返す。"""
        total = self.job.accounting().total
        self.job.close()
        shutil.rmtree(self.work, ignore_errors=True)
        return total


def growth(samples: list[dict[str, int]], key: str) -> int:
    """最初の 1/4 を暖機として除き、残りの前半と後半で最大値を比べる。"""
    values = [s[key] for s in samples][len(samples) // 4 :]
    half = len(values) // 2
    return max(values[half:]) - max(values[:half])


def report(worker: Worker) -> list[str]:
    """1 つ分の結果を表示し、見つかった問題を返す。"""
    problems, samples = list(worker.failures), worker.samples
    print(f"zsh {worker.number}: {worker.rounds} 周、測定 {len(samples)} 回")
    if len(samples) < 8:
        return problems + ["測定が少なく、増え方を判定できない (--time を延ばす)"]
    for key, limit in TOLERANCE.items():
        grown = growth(samples, key)
        values = [s[key] for s in samples]
        print(
            f"  {key:15} 最初 {values[0]:7} 最後 {values[-1]:7} 最大 {max(values):7} 増加 {grown:+6} (許容 {limit})"
        )
        if grown > limit:
            problems.append(f"{key} が増え続けている: {grown:+}")
    return problems


def write_csv(path: str, workers: list[Worker]) -> None:
    with open(path, "w", newline="", encoding="utf-8") as file:
        table = csv.DictWriter(file, ["zsh", "sample", *TOLERANCE])
        table.writeheader()
        for worker in workers:
            for i, sample in enumerate(worker.samples):
                table.writerow({"zsh": worker.number, "sample": i} | sample)


def seconds(text: str) -> float:
    unit = {"s": 1, "m": 60, "h": 3600}.get(text[-1])
    return float(text[:-1]) * unit if unit else float(text)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("exe", nargs="?", default=str(ROOT / "build/bin/zsh.exe"))
    parser.add_argument("--time", type=seconds, default="1m", help="60、10m、24h など")
    parser.add_argument("-j", type=int, default=3, help="並列に動かす zsh の数")
    parser.add_argument(
        "-k", default="", help="負荷の名前 (空白区切り。例: 'fork pipe')"
    )
    parser.add_argument("--csv", help="測定値を書き出すファイル")
    parser.add_argument(
        "--trace",
        default="",
        help="追跡ログ (WINZSH_TRACE) のファイル名。末尾に番号が付く",
    )
    args = parser.parse_args()
    ensure_offscreen()
    sys.stdout.reconfigure(encoding="utf-8")
    started = time.monotonic()
    exe, trace = Path(args.exe).resolve(), args.trace and os.path.abspath(args.trace)
    workers = [Worker(exe, n + 1, args.k, trace) for n in range(args.j)]
    threads = [
        # 長時間の実行でも、測定は 1 つあたり 1000 回程度に収める
        threading.Thread(target=w.run, args=(started + args.time, args.time / 1000))
        for w in workers
    ]
    try:
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        problems = [f"zsh {w.number}: {p}" for w in workers for p in report(w)]
    finally:
        total = sum(w.close() for w in workers)
    if args.csv:
        write_csv(args.csv, workers)
    print(f"{time.monotonic() - started:.0f} 秒間にプロセスを {total} 個動かした")
    for problem in problems:
        print(f"FAIL {problem}")
    print(f"失敗 {len(problems)} 件")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
