#!/usr/bin/env python3
"""zmklog.py のログから、印 (音量アップ=位置 15 → 音量ダウン=位置 27 を 1.5 秒以内) を探し、
各印の直前の並びを出す。

  /usr/bin/python3 -I .local-tools/zmkmarks.py <ログ> "2026-12-07 10:00:00" [直前の秒数=25]

音量を何回か続けて変えただけのもの (アップ 2 回以上・ダウン 2 回以上) は「音量の操作」として分ける。
"""
import datetime as dt
import re
import sys

PAT = re.compile(r"^(\S+ \S+) \[")


def ts(line):
    try:
        return dt.datetime.strptime(line[:23], "%Y-%m-%d %H:%M:%S.%f")
    except ValueError:
        return None


def main():
    path, since = sys.argv[1], dt.datetime.strptime(sys.argv[2], "%Y-%m-%d %H:%M:%S")
    before = float(sys.argv[3]) if len(sys.argv) > 3 else 25.0
    lines = []
    for line in open(path, errors="replace"):
        t = ts(line)
        if t and t >= since - dt.timedelta(seconds=before):
            lines.append((t, line.rstrip("\n")))
    if not lines:
        print("この時刻以降の行が無い")
        return
    closes = [l for t, l in lines if "# port closed" in l or "# log port" in l]
    print(f"ログの範囲: {lines[0][0]} 〜 {lines[-1][0]} / ポートの出来事 {len(closes)} 件")
    for c in closes[-10:]:
        print("  ", c[:110])

    marks, i, n = [], 0, len(lines)
    while i < n:
        t, l = lines[i]
        if t >= since and "key pos=15 down" in l:
            ups, downs, j, last = 1, 0, i + 1, t
            while j < n and (lines[j][0] - last).total_seconds() <= 1.5:
                lj = lines[j][1]
                if "key pos=15 down" in lj:
                    ups += 1
                    last = lines[j][0]
                elif "key pos=27 down" in lj:
                    downs += 1
                    last = lines[j][0]
                j += 1
            if downs >= 1:
                marks.append((i, t, ups, downs))
            i = j
        else:
            i += 1

    real = [m for m in marks if not (m[2] >= 2 and m[3] >= 2)]
    print(f"印の数: {len(real)} / 音量の操作と見たもの: {len(marks) - len(real)}")
    for i, t, ups, downs in marks:
        kind = "音量の操作" if (ups >= 2 and downs >= 2) else "印"
        print(f"\n=== {kind} {t} (アップ {ups} 回・ダウン {downs} 回) 直前 {before:.0f} 秒")
        for tt, l in lines[:i + 1]:
            if (t - tt).total_seconds() <= before and "m2dbg: hb " not in l:
                print("  ", l[11:140])


if __name__ == "__main__":
    main()
