#!/usr/bin/env python3
"""本体の「カスタム設定」(zmk-feature-custom-settings) を USB から読み書きする。

DYA Studio の画面に無い項目を、コマンドから変えるためのもの。書いた値は本体に保存される。

  # 読む
  /opt/homebrew/bin/python3 .local-tools/custom_setting.py get cormoran_rip temp_layer_min_move
  /opt/homebrew/bin/python3 .local-tools/custom_setting.py get cormoran__pmw3610 rest3_sample_ms@tball

  # 書く (int か bool)
  /opt/homebrew/bin/python3 .local-tools/custom_setting.py set cormoran_rip temp_layer_min_move int 10
  /opt/homebrew/bin/python3 .local-tools/custom_setting.py set cormoran__pmw3610 force_awake@tball bool 0

主な項目:
  cormoran_rip / temp_layer_min_move
      ボールが何目盛り動いたら MOUSE レイヤーに入るか。0 は 1 目盛りで入る (元の動き)。
      カーソルは 1 目盛りから動く。入るのを待つだけ。
  cormoran__pmw3610 / rest3_sample_ms@tball
      センサーのいちばん深い眠りで、ボールを見る間隔 (ms)。既定 500。100 にすると、
      しばらく触らなかったあとに数秒動かない症状が出なくなった (2026-12-01〜07 の記録)。
  cormoran__pmw3610 / force_awake@tball
      センサーを眠らせない。電池を食うので、ふだんは 0。

ポートは --port で指定できる。省略すると /dev/cu.usbmodem*4 (Studio 用) を使う。
ログ用のポート (末尾 1) には触らない。
"""
import glob
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import studio_rpc as s  # noqa: E402

SETTINGS_SUBSYSTEM = "cormoran_custom_settings"
MODE_PERSIST = 1


def find_port():
    ports = sorted(p for p in glob.glob("/dev/cu.usbmodem*") if p.endswith("4"))
    if len(ports) != 1:
        raise SystemExit(f"Studio 用のポートを 1 つに決められない: {ports}。--port で指定する")
    return ports[0]


def call(p, cs_idx, req_field, body, timeout=10.0):
    """custom_settings.Request の oneof (req_field) を送り、Response を返す"""
    payload = s.f_varint(1, cs_idx) + s.f_bytes(2, s.f_bytes(req_field, body))
    r = p.call(100, s.f_bytes(2, payload), timeout=timeout)
    outer = s.dec(r[2][0])
    if 2 not in outer:
        raise SystemExit(f"応答なし: {outer}")
    resp = s.dec(outer[2][0])
    if 1 in resp:
        raise SystemExit(f"error: {s.dec(resp[1][0])}")
    return resp


def setting_ref(sub_idx, key):
    return s.f_varint(1, sub_idx) + s.f_bytes(2, key.encode())


def decode_value(vb):
    v = s.dec(vb)
    if 2 in v:
        return "int", to_int32(v[2][0])
    if 3 in v:
        return "bool", int(bool(v[3][0]))
    if 1 in v:
        return "bytes", v[1][0].hex()
    if 4 in v:
        return "string", v[4][0].decode(errors="replace")
    if not v:
        # proto3 は 0 / false を送らない。型はここからは分からない
        return "zero", 0
    return "other", v


def to_int32(n):
    n &= 0xFFFFFFFF
    return n - (1 << 32) if n & 0x80000000 else n


def get(p, cs_idx, sub_idx, key):
    resp = call(p, cs_idx, 2, s.f_bytes(1, setting_ref(sub_idx, key)))
    if 3 not in resp:
        raise SystemExit(f"get: 想定外の応答 {resp}")
    setting = s.dec(s.dec(resp[3][0])[1][0])
    kind, value = decode_value(setting.get(9, [b""])[0])
    return {"key": setting.get(2, [b""])[0].decode(), "type": kind, "value": value,
            "unsaved": int(bool(setting.get(8, [0])[0]))}


def main():
    args = sys.argv[1:]
    port = None
    if "--port" in args:
        i = args.index("--port")
        port = args[i + 1]
        del args[i:i + 2]
    if len(args) < 3 or args[0] not in ("get", "set"):
        raise SystemExit(__doc__)
    cmd, subsystem, key = args[0], args[1], args[2]
    p = s.Port(port or find_port())
    try:
        cs_idx = s.subsystem_index(p, SETTINGS_SUBSYSTEM)
        sub_idx = s.subsystem_index(p, subsystem)
        before = get(p, cs_idx, sub_idx, key)
        if cmd == "get":
            print(before)
            return
        if len(args) != 5 or args[3] not in ("int", "bool"):
            raise SystemExit("set <subsystem> <key> <int|bool> <値>")
        want = int(args[4], 0)
        if args[3] == "int":
            value = s.f_varint(2, want & 0xFFFFFFFFFFFFFFFF if want < 0 else want)
        else:
            want = int(bool(want))
            value = s.f_varint(3, want)
        body = s.f_bytes(1, setting_ref(sub_idx, key)) + s.f_bytes(2, value) + s.f_varint(3, MODE_PERSIST)
        call(p, cs_idx, 3, body, timeout=15.0)
        after = get(p, cs_idx, sub_idx, key)
        print("before:", before)
        print("after :", after)
        if after["value"] != want or after["unsaved"]:
            raise SystemExit(f"verify failed: {after} (want {want}, 保存済み)")
        print("ok: 書き込んで、読み直して確かめた")
    finally:
        p.close()


if __name__ == "__main__":
    main()
