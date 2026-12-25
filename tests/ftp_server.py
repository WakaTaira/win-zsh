"""zsh/zftp の検査に使う、1 台の機械の中だけで動く小さな FTP サーバー。"""

from __future__ import annotations

import socket
import threading
import time
from pathlib import Path


class FtpServer:
    """root 以下を公開する。127.0.0.1 か ::1 の空いているポートで待ち受ける。"""

    def __init__(self, root: Path, host: str = "127.0.0.1") -> None:
        self.root, self.host = root, host
        self.log: list[str] = []
        family = socket.AF_INET6 if ":" in host else socket.AF_INET
        self.listener = socket.create_server((host, 0), family=family)
        self.port = self.listener.getsockname()[1]
        threading.Thread(target=self._accept_loop, daemon=True).start()

    def __enter__(self) -> FtpServer:
        return self

    def __exit__(self, *_: object) -> None:
        self.listener.close()

    def _accept_loop(self) -> None:
        while True:
            try:
                conn, _ = self.listener.accept()
            except OSError:
                return
            threading.Thread(target=self._serve, args=(conn,), daemon=True).start()

    def _serve(self, conn: socket.socket) -> None:
        self.passive: socket.socket | None = None
        self.active: tuple[str, int] | None = None
        with conn, conn.makefile("rb") as lines:
            self._reply(conn, "220 ready")
            for raw in lines:
                command, _, arg = raw.decode("latin-1").strip().partition(" ")
                self.log.append(command.upper())
                handler = getattr(self, f"_do_{command.lower()}", None)
                if command.upper() == "QUIT":
                    self._reply(conn, "221 bye")
                    return
                if handler:
                    handler(conn, arg)
                else:
                    self._reply(conn, "502 not implemented")

    def _reply(self, conn: socket.socket, text: str) -> None:
        conn.sendall(text.encode() + b"\r\n")

    def _do_user(self, conn, _arg) -> None:
        self._reply(conn, "331 password please")

    def _do_pass(self, conn, _arg) -> None:
        self._reply(conn, "230 logged in")

    def _do_syst(self, conn, _arg) -> None:
        self._reply(conn, "215 UNIX Type: L8")

    def _do_pwd(self, conn, _arg) -> None:
        self._reply(conn, '257 "/" is the current directory')

    def _do_type(self, conn, _arg) -> None:
        self._reply(conn, "200 ok")

    def _do_noop(self, conn, _arg) -> None:
        """応答を返さない (時間切れの検査用)。"""
        time.sleep(5)

    def _do_size(self, conn, arg) -> None:
        self._reply(conn, f"213 {(self.root / arg).stat().st_size}")

    def _open_passive(self) -> int:
        self.passive = socket.create_server((self.host, 0), family=self.listener.family)
        return self.passive.getsockname()[1]

    def _do_pasv(self, conn, _arg) -> None:
        port = self._open_passive()
        self._reply(conn, f"227 entering (127,0,0,1,{port >> 8},{port & 255})")

    def _do_epsv(self, conn, _arg) -> None:
        self._reply(conn, f"229 entering (|||{self._open_passive()}|)")

    def _do_port(self, conn, arg) -> None:
        n = list(map(int, arg.split(",")))
        self.active = (".".join(map(str, n[:4])), n[4] * 256 + n[5])
        self._reply(conn, "200 ok")

    def _data(self) -> socket.socket:
        if self.active:
            data, self.active = socket.create_connection(self.active, 5), None
            return data
        assert self.passive
        with self.passive:
            data, _ = self.passive.accept()
        return data

    def _send_file(self, conn, content: bytes) -> None:
        self._reply(conn, f"150 sending ({len(content)} bytes)")
        with self._data() as data:
            data.sendall(content)
        self._reply(conn, "226 done")

    def _do_nlst(self, conn, _arg) -> None:
        names = sorted(p.name for p in self.root.iterdir())
        self._send_file(conn, "".join(n + "\r\n" for n in names).encode())

    def _do_retr(self, conn, arg) -> None:
        self._send_file(conn, (self.root / arg).read_bytes())

    def _do_stor(self, conn, arg) -> None:
        self._reply(conn, "150 go ahead")
        with self._data() as data, data.makefile("rb") as stream:
            (self.root / arg).write_bytes(stream.read())
        self._reply(conn, "226 done")
