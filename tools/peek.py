#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""peek.py — 一次性读取玩家对象若干字段，用于快速验证。只读，零风险。

用法:
  python peek.py                  # 读默认字段集
  python peek.py --watch 5        # 每 0.2 秒刷新 5 秒
  python peek.py --off 0x8190     # 读单个偏移（int/float 都打印）
"""
import os
import sys
import time
import struct
import argparse

try:
    from pymem import Pymem
    from pymem.process import module_from_name
except ImportError:
    print('[!] pip install pymem')
    sys.exit(1)

PROC = 'NINJAGAIDEN4-Steam.exe'
HERE = os.path.dirname(os.path.abspath(__file__))
ADDR_FILE = os.path.join(HERE, 'guard_addr.txt')

if hasattr(sys.stdout, 'reconfigure'):
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')

FIELDS = [
    (0x0B90, 'float', 'B90 帧步长'),
    (0x144,  'int',   '144 状态机ID'),
    (0x6C60, 'int',   '6C60 恢复计数'),
    (0x6C6C, 'float', '6C6C 恢复等待'),
    (0x6C98, 'float', '6C98 短计时器'),
    (0x8190, 'int',   '8190 ★格挡值'),
    (0x8194, 'float', '8194 ★恢复等待计时'),
    (0xBB0,  'int',   'BB0 标志'),
    (0xBB4,  'int',   'BB4 标志'),
    (0xBB34, 'float', 'BB34 格挡窗口'),
]


def get_base():
    with open(ADDR_FILE, 'r', encoding='utf-8', errors='replace') as f:
        s = f.read().strip()
    return int(s, 16)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--watch', type=float, default=0, help='持续观察秒数')
    ap.add_argument('--hz', type=float, default=10, help='采样频率')
    ap.add_argument('--off', help='只读一个偏移')
    args = ap.parse_args()

    pm = Pymem(PROC)
    base = get_base()
    print('[+] pid=%d  player=0x%X' % (pm.process_id, base))

    if args.off:
        off = int(args.off, 16)
        b = pm.read_bytes(base + off, 4)
        i = struct.unpack('<i', b)[0]
        f = struct.unpack('<f', b)[0]
        print('  +0x%X  int=%d  float=%.6g  hex=%s' % (off, i, f, b.hex(' ')))
        return

    if not args.watch:
        for off, kind, name in FIELDS:
            try:
                b = pm.read_bytes(base + off, 4)
            except Exception as e:
                print('  %-22s 读取失败 %s' % (name, e))
                continue
            i = struct.unpack('<i', b)[0]
            f = struct.unpack('<f', b)[0]
            print('  +0x%04X %-22s int=%-12d float=%.6g' % (off, name, i, f))
        return

    t0 = time.time()
    last = {}
    while time.time() - t0 < args.watch:
        row = []
        for off, kind, name in FIELDS:
            try:
                b = pm.read_bytes(base + off, 4)
            except Exception:
                row.append('ERR')
                continue
            i = struct.unpack('<i', b)[0]
            f = struct.unpack('<f', b)[0]
            if kind == 'int':
                v = i
                s = '%d' % i
            else:
                v = round(f, 3)
                s = '%.3f' % f
            mark = '*' if last.get(off) != v else ' '
            last[off] = v
            row.append('%s%s' % (s, mark))
        print('%6.2f  ' % (time.time() - t0) + '  '.join(
            '%-12s' % c for c in row))
        time.sleep(1.0 / args.hz)


if __name__ == '__main__':
    main()
