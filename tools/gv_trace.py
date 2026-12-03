#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""gv_trace.py — 高频追踪 player+0x8190（格挡值候选）。只读，零风险。

设计要点（针对上一版 6Hz 采样太低的问题）：
  * 一次 ReadProcessMemory 读 [player+0x6C90, +0x1600) 共 5.5KB
    一个 syscall 同时拿到 0x6C98 / 0x8190 / 0x8194，采样率可达 1kHz+
  * 一旦 0x8190 变化，立刻把整块 5.5KB 与上一帧差分，
    打印同一瞬间还有哪些字段在动 —— 用来找上限字段/格挡状态位
  * 变化写 CSV，事后可分析

用法:
  python gv_trace.py --secs 25
"""
import os
import sys
import time
import struct
import argparse

try:
    from pymem import Pymem
except ImportError:
    print('[!] pip install pymem')
    sys.exit(1)

PROC = 'NINJAGAIDEN4-Steam.exe'
HERE = os.path.dirname(os.path.abspath(__file__))
ADDR_FILE = os.path.join(HERE, 'guard_addr.txt')
LOG_DIR = os.path.join(HERE, 'logs')

BASE_OFF = 0x6C90
SPAN = 0x1600

GV = 0x8190 - BASE_OFF          # 0x1500
GWW = 0x8194 - BASE_OFF
T98 = 0x6C98 - BASE_OFF

if hasattr(sys.stdout, 'reconfigure'):
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')


def get_base():
    with open(ADDR_FILE, 'r', encoding='utf-8', errors='replace') as f:
        return int(f.read().strip(), 16)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--secs', type=float, default=25)
    ap.add_argument('--hz', type=float, default=2000, help='采样率上限，默认 2000')
    args = ap.parse_args()

    pm = Pymem(PROC)
    base = get_base()
    os.makedirs(LOG_DIR, exist_ok=True)
    stamp = time.strftime('%Y%m%d_%H%M%S')
    logpath = os.path.join(LOG_DIR, 'gvt_%s.csv' % stamp)
    log = open(logpath, 'w', encoding='utf-8')
    log.write('t,GV,GVWAIT,T6C98\n')

    addr = base + BASE_OFF
    print('[+] player=0x%X  区间 0x%X..0x%X  监视 %.0f 秒'
          % (base, BASE_OFF, BASE_OFF + SPAN, args.secs))
    print('[+] 日志: %s' % logpath)
    print('    t(ms)   GV    GVWAIT   T6C98   | 同帧其他变化字段')
    print('    ' + '-' * 78)

    prev_blk = pm.read_bytes(addr, SPAN)
    prev_gv = struct.unpack_from('<i', prev_blk, GV)[0]
    t0 = time.time()
    n = 0
    events = 0
    last_report = 0.0

    while True:
        now = time.time()
        if now - t0 > args.secs:
            break
        blk = pm.read_bytes(addr, SPAN)
        n += 1
        gv = struct.unpack_from('<i', blk, GV)[0]
        if gv != prev_gv:
            events += 1
            wait = struct.unpack_from('<f', blk, GWW)[0]
            t98 = struct.unpack_from('<f', blk, T98)[0]
            # 同帧差分（4 字节粒度）
            diffs = []
            for off in range(0, SPAN - 3, 4):
                a = prev_blk[off:off + 4]
                b = blk[off:off + 4]
                if a != b:
                    rva = BASE_OFF + off
                    if rva in (0x8190, 0x8194, 0x6C98):
                        continue
                    ai = struct.unpack('<i', a)[0]
                    bi = struct.unpack('<i', b)[0]
                    af = struct.unpack('<f', a)[0]
                    bf = struct.unpack('<f', b)[0]
                    diffs.append('0x%X:%d->%d/%.2f->%.2f' % (rva, ai, bi, af, bf))
            ms = (now - t0) * 1000
            print('  %8.1f  %4d -> %-4d  %7.2f  %6.2f  | %s'
                  % (ms, prev_gv, gv, wait, t98,
                     '  '.join(diffs[:6]) if diffs else '(仅 GV)'))
            log.write('%.4f,%d,%d,%.3f\n' % (now - t0, prev_gv, gv, t98))
            log.flush()
            prev_blk = blk
            prev_gv = gv
        else:
            prev_blk = blk
        # 每 3 秒报一次心跳，证明还在采
        if now - last_report > 3:
            last_report = now
            print('  %8.1f  [心跳] GV=%d  采样 %d 次 (%.0f Hz)'
                  % ((now - t0) * 1000, gv, n, n / max(now - t0, 1e-6)))
        dt = (1.0 / args.hz) - (time.time() - now)
        if dt > 0:
            time.sleep(dt)

    log.close()
    print('[+] 结束：采样 %d 次（%.0f Hz），GV 变化 %d 次'
          % (n, n / max(time.time() - t0, 1e-6), events))


if __name__ == '__main__':
    main()
