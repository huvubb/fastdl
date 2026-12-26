#!/usr/bin/env python3
"""fastdl-cpp 自动化端到端测试套件。"""
from __future__ import annotations

import hashlib
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

EXE = r"C:\github\fastdl-cpp\build\fastdl.exe"
SIZE = 4 << 20  # 4 MiB
DATA = (bytes(range(256)) * (SIZE // 256 + 1))[:SIZE]
SHA = hashlib.sha256(DATA).hexdigest()


def run_exe(args: list[str], stdin_text: str | None = None, timeout: int = 60):
    return subprocess.run(
        [EXE] + args,
        input=stdin_text,
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=timeout,
    )


def main() -> int:
    tmp = tempfile.mkdtemp(prefix="fastdl_cpp_test_")
    print(f"测试临时目录: {tmp}")
    try:
        # 1) --version / --help
        r = run_exe(["--version"])
        assert r.returncode == 0 and "fastdl" in r.stdout, f"version failed: {r.stdout} {r.stderr}"
        print(f"[PASS] --version: {r.stdout.strip()}")

        # 启动测试服务器 1：支持 Range + 记录请求头
        received: list[dict[str, str]] = []
        lock = threading.Lock()

        class RangeHandler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def do_GET(self):
                with lock:
                    received.append({k.lower(): v for k, v in self.headers.items()})
                if self.path == "/norang.bin":
                    self.send_response(200)
                    self.send_header("Content-Length", str(SIZE))
                    self.end_headers()
                    self.wfile.write(DATA)
                    return
                rng = self.headers.get("Range")
                if rng and rng.startswith("bytes="):
                    a, b = rng[len("bytes="):].split("-", 1)
                    start = int(a)
                    end = (int(b) + 1) if b else SIZE
                    self.send_response(206)
                    self.send_header("Content-Range", f"bytes {start}-{end - 1}/{SIZE}")
                else:
                    start, end = 0, SIZE
                    self.send_response(200)
                self.send_header("Content-Length", str(end - start))
                self.send_header("Accept-Ranges", "bytes")
                self.send_header("ETag", '"test-etag-1"')
                self.end_headers()
                pos = start
                while pos < end:
                    chunk = DATA[pos:min(pos + 65536, end)]
                    self.wfile.write(chunk)
                    pos += len(chunk)

            def log_message(self, *a):
                pass

        srv1 = ThreadingHTTPServer(("127.0.0.1", 0), RangeHandler)
        p1 = srv1.server_address[1]
        threading.Thread(target=srv1.serve_forever, daemon=True).start()

        # 2) --header / --referer / --cookie / --ua + 多线程 Range
        out1 = os.path.join(tmp, "t_hdr")
        r = run_exe([
            "direct", f"http://127.0.0.1:{p1}/sample.bin",
            "-o", out1, "-t", "4",
            "--header", "X-Test: hello-cpp",
            "--referer", "https://example.com/ref",
            "--cookie", "sid=12345",
            "--ua", "FastDLTestUA",
        ])
        assert r.returncode == 0, f"hdr download failed: {r.returncode}\n{r.stdout}\n{r.stderr}"
        got = open(os.path.join(out1, "sample.bin"), "rb").read()
        assert hashlib.sha256(got).hexdigest() == SHA, "sample.bin sha256 mismatch"
        assert received and all(h.get("x-test") == "hello-cpp" for h in received), f"X-Test missing: {received}"
        assert all(h.get("referer") == "https://example.com/ref" for h in received), "Referer missing"
        assert all(h.get("cookie") == "sid=12345" for h in received), "Cookie missing"
        assert all(h.get("user-agent") == "FastDLTestUA" for h in received), "UA missing"
        print(f"[PASS] 多线程分片 + 自定义请求头 ({len(received)} 个请求全部携带，SHA256 一致)")

        # 3) 已存在完整文件自动跳过
        received.clear()
        r = run_exe(["direct", f"http://127.0.0.1:{p1}/sample.bin", "-o", out1, "-t", "4"])
        assert r.returncode == 0 and "跳过" in r.stdout, f"skip failed: {r.stdout}"
        print("[PASS] 已存在完整文件自动跳过")

        # 4) 不支持 Range → 单流回退
        out_nr = os.path.join(tmp, "t_norang")
        r = run_exe([f"http://127.0.0.1:{p1}/norang.bin", "-o", out_nr])
        assert r.returncode == 0, f"norang failed: {r.stdout}\n{r.stderr}"
        got_nr = open(os.path.join(out_nr, "norang.bin"), "rb").read()
        assert hashlib.sha256(got_nr).hexdigest() == SHA, "norang sha256 mismatch"
        print("[PASS] 不支持 Range 自动单流回退 + 省略 direct 子命令")

        # 5) --limit 全局限速（4MB @ 1M ≈ 4s）
        out_lim = os.path.join(tmp, "t_lim")
        t0 = time.monotonic()
        r = run_exe(["direct", f"http://127.0.0.1:{p1}/sample.bin", "-o", out_lim, "-t", "4", "--limit", "1M"])
        el = time.monotonic() - t0
        assert r.returncode == 0, f"limit failed: {r.stdout}\n{r.stderr}"
        assert el >= 2.8, f"limit too fast: {el:.2f}s"
        assert hashlib.sha256(open(os.path.join(out_lim, "sample.bin"), "rb").read()).hexdigest() == SHA
        print(f"[PASS] --limit 1M 全局限速生效 (4MB 耗时 {el:.2f}s)")

        # 6) --proxy 指向死端口 9
        out_px = os.path.join(tmp, "t_px")
        r = run_exe(["direct", f"http://127.0.0.1:{p1}/sample.bin", "-o", out_px,
                     "--proxy", "http://127.0.0.1:9", "--timeout", "2"])
        text = (r.stdout + r.stderr).lower()
        assert r.returncode != 0 and "port=9" in text, f"proxy check failed: rc={r.returncode} text={text}"
        print("[PASS] --proxy 生效（连接发往代理端口 9）")

        srv1.shutdown()

        # 7) 抖动/断流测试：前 3 次直接掐断，第 4~6 次发一半掐断
        cnt = {"n": 0}
        flaky_lock = threading.Lock()

        class FlakyHandler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def _abort(self):
                try:
                    self.connection.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                try:
                    self.connection.close()
                except OSError:
                    pass

            def do_GET(self):
                with flaky_lock:
                    cnt["n"] += 1
                    n = cnt["n"]
                if n <= 3:
                    self._abort()
                    return
                rng = self.headers.get("Range")
                if rng and rng.startswith("bytes="):
                    a, b = rng[len("bytes="):].split("-", 1)
                    start = int(a)
                    end = (int(b) + 1) if b else SIZE
                    self.send_response(206)
                    self.send_header("Content-Range", f"bytes {start}-{end - 1}/{SIZE}")
                else:
                    start, end = 0, SIZE
                    self.send_response(200)
                length = end - start
                self.send_header("Content-Length", str(length))
                self.send_header("Accept-Ranges", "bytes")
                self.end_headers()
                half = n <= 6
                limit = length // 2 if half else length
                pos = start
                sent = 0
                while sent < limit:
                    chunk = DATA[pos:pos + min(65536, limit - sent)]
                    try:
                        self.wfile.write(chunk)
                    except OSError:
                        return
                    pos += len(chunk)
                    sent += len(chunk)
                if half:
                    self._abort()

            def log_message(self, *a):
                pass

        srv2 = ThreadingHTTPServer(("127.0.0.1", 0), FlakyHandler)
        p2 = srv2.server_address[1]
        threading.Thread(target=srv2.serve_forever, daemon=True).start()

        out_flaky = os.path.join(tmp, "t_flaky")
        r = run_exe(["direct", f"http://127.0.0.1:{p2}/flaky.bin", "-o", out_flaky, "-t", "8"])
        srv2.shutdown()
        assert r.returncode == 0, f"flaky failed: {r.returncode}\n{r.stdout}\n{r.stderr}"
        got_flaky = open(os.path.join(out_flaky, "flaky.bin"), "rb").read()
        assert hashlib.sha256(got_flaky).hexdigest() == SHA, "flaky sha256 mismatch"
        print(f"[PASS] 3次连接重置 + 3次中途断流自动重连续传成功 (总请求 {cnt['n']})")

        # 8) 交互菜单：查看网卡 + 查看连接 + 退出
        r = run_exe([], stdin_text="menu\n2\n\n4\n0\nq\n")
        assert r.returncode == 0 and "本机网卡" in r.stdout and "本机 TCP 连接" in r.stdout, f"menu failed:\n{r.stdout}"
        print("[PASS] 交互菜单（网卡枚举 + TCP 连接扫描 + 退出）")

        print("\n=== 全部 8 项端到端测试通过！ ===")
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
