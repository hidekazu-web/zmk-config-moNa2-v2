#!/usr/bin/env python3
"""調査用ファーム (mona2_r-pmw3610-usblog) の USB ログを、Mac の時刻つきでファイルに追記し続ける。

  /usr/bin/python3 -I .local-tools/zmklog.py <出力ファイル>

- /dev/cu.usbmodem* のうち末尾が 4 (Studio 用) 以外を順に開き、ログの行 (<inf> など) が
  出るポートを選ぶ。ポートには何も書き込まない。
- 抜き差し・つなぎ直しで読めなくなったら「# port closed」を書いて探し直す。
- 行の形: 「Mac の時刻 [起動からの時間] <inf> m2dbg: ...」
印 (音量アップ→ダウン) を探すのは .local-tools/zmkmarks.py。
"""
import datetime
import fcntl
import glob
import os
import re
import select
import struct
import sys
import termios
import time
import tty

LOG_LINE = re.compile(rb"<(dbg|inf|wrn|err)>")
ANSI = re.compile(rb"\x1b\[[0-9;]*m")  # ログの色づけの記号。記録には残さない


def now():
    return datetime.datetime.now().strftime("%Y-%m-%d %H:%M:%S.%f")[:-3]


def open_port(path):
    fd = os.open(path, os.O_RDONLY | os.O_NOCTTY | os.O_NONBLOCK)
    try:
        tty.setraw(fd)
        # DTR を立てる (CDC ACM はこれで送り始める)
        fcntl.ioctl(fd, getattr(termios, "TIOCMBIS", 0x8004746C), struct.pack("I", 0x2))
    except Exception:
        os.close(fd)
        raise
    return fd


def find_log_port(wait=4.0):
    for path in sorted(glob.glob("/dev/cu.usbmodem*")):
        if path.endswith("4"):
            continue
        try:
            fd = open_port(path)
        except OSError:
            continue
        buf = b""
        end = time.time() + wait
        try:
            while time.time() < end:
                r, _, _ = select.select([fd], [], [], 0.2)
                if r:
                    buf += os.read(fd, 4096)
                    if LOG_LINE.search(buf):
                        return fd, path, buf
        except OSError:
            pass
        os.close(fd)
    return None


def main():
    out = open(sys.argv[1], "ab", buffering=0)
    while True:
        found = find_log_port()
        if not found:
            time.sleep(1.0)
            continue
        fd, path, buf = found
        out.write(f"{now()} # log port {path}\n".encode())
        try:
            while True:
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    line = ANSI.sub(b"", line.rstrip(b"\r"))
                    if line:
                        out.write(now().encode() + b" " + line + b"\n")
                r, _, _ = select.select([fd], [], [], 1.0)
                if r:
                    data = os.read(fd, 4096)
                    if not data:
                        raise OSError("EOF")
                    buf += data
                elif not os.path.exists(path):
                    raise OSError("port gone")
        except OSError as e:
            out.write(f"{now()} # port closed ({e})\n".encode())
        finally:
            try:
                os.close(fd)
            except OSError:
                pass
        time.sleep(1.0)


if __name__ == "__main__":
    main()
