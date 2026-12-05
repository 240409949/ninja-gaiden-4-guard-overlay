#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""diff_scan2.py — 加"持续合法"过滤的差分扫描（只读）

上一版的漏洞：
  只在扫描那一刻校验一次 GV 是否在 {0,50,...,900}，噪声数据碰巧命中就混进来，
  盯的时候它们疯狂变化，把真玩家淹掉。

这一版多一层：
  对每个候选连续采样 N 次，GV **每一次**都必须是 50 的倍数、act 每次都在合法区间。
  噪声内存做不到这一点，会立刻被刷掉。

用法：
  python diff_scan2.py --settle 40 --watch 30
"""
import ctypes
import ctypes.wintypes as w
import struct
import sys
import time
import argparse

import numpy as np

try:
    from pymem import Pymem
except ImportError:
    print('[!] pip install pymem')
    sys.exit(1)

if hasattr(sys.stdout, 'reconfigure'):
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')

k32 = ctypes.WinDLL('kernel32', use_last_error=True)


class MBI(ctypes.Structure):
    _fields_ = [('BaseAddress', ctypes.c_ulonglong),
                ('AllocationBase', ctypes.c_ulonglong),
                ('AllocationProtect', w.DWORD), ('__a1', w.DWORD),
                ('RegionSize', ctypes.c_ulonglong),
                ('State', w.DWORD), ('Protect', w.DWORD),
                ('Type', w.DWORD), ('__a2', w.DWORD)]


READ = (0x02, 0x04, 0x08, 0x20, 0x40, 0x80)
BASE_OFF, SPAN = 0x5F00, 0x2400
F_LO = np.float32(0.5).view(np.int32)
F_HI = np.float32(1.5).view(np.int32)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--settle', type=int, default=40, help='持续合法采样次数')
    ap.add_argument('--watch', type=float, default=30.0)
    ap.add_argument('--target', default='NINJAGAIDEN4-Steam.exe')
    args = ap.parse_args()

    pm = Pymem(args.target)
    base = pm.base_address
    print('[+] pid=%d base=0x%X' % (pm.process_id, base), flush=True)

    h = k32.OpenProcess(0x0410, False, pm.process_id)
    mbi = MBI()
    addr, CH = 0x10000, 16 << 20
    buf = ctypes.create_string_buffer(CH)
    got = ctypes.c_size_t(0)
    chunks = []
    scanned = 0
    t0 = time.time()
    while addr < 0x7FFFFFFFFFFF:
        if not k32.VirtualQueryEx(ctypes.c_void_p(h), ctypes.c_void_p(addr),
                                  ctypes.byref(mbi), ctypes.sizeof(mbi)):
            break
        sz = mbi.RegionSize or 0x1000
        if (mbi.State == 0x1000 and mbi.Type == 0x20000
                and (mbi.Protect & 0xFF) in READ and not (mbi.Protect & 0x100)):
            off = 0
            while off < sz:
                n = min(CH, sz - off)
                if k32.ReadProcessMemory(ctypes.c_void_p(h),
                                         ctypes.c_void_p(addr + off),
                                         buf, n, ctypes.byref(got)):
                    scanned += got.value
                    m = (got.value // 4) * 4
                    if m >= 8:
                        a = np.frombuffer(buf.raw[:m], dtype=np.int32)
                        inr = (a >= F_LO) & (a <= F_HI)
                        eq = inr[:-1] & (a[:-1] == a[1:])
                        idx = np.nonzero(eq)[0]
                        if len(idx):
                            c = addr + off + idx.astype(np.uint64) * 4 - 0xB90
                            chunks.append(c[(c & 0xF) == 0])
                off += n
        addr += sz
    k32.CloseHandle(ctypes.c_void_p(h))
    allc = np.unique(np.concatenate(chunks)) if chunks else np.array([], dtype=np.uint64)
    print('[+] 扫描 %.2f GB / %.1fs，候选 %d' % (scanned / 1073741824.0,
                                                time.time() - t0, len(allc)), flush=True)

    cands = []
    for c in allc[:300000]:
        c = int(c)
        try:
            vt = struct.unpack('<Q', pm.read_bytes(c, 8))[0]
            if not (base <= vt < base + 0x2BE0000):
                continue
            blk = pm.read_bytes(c + BASE_OFF, SPAN)
        except Exception:
            continue
        gv = struct.unpack_from('<i', blk, 0x8190 - BASE_OFF)[0]
        if gv < 0 or gv > 900 or gv % 50:
            continue
        cands.append(c)
    print('[+] 过方法表/GV 初筛 %d 个' % len(cands), flush=True)

    # 持续合法过滤
    alive = list(cands)
    for it in range(args.settle):
        nxt = []
        for c in alive:
            try:
                gv = struct.unpack('<i', pm.read_bytes(c + 0x8190, 4))[0]
                act = struct.unpack('<i', pm.read_bytes(c + 0x8074, 4))[0]
            except Exception:
                continue
            if 0 <= gv <= 900 and gv % 50 == 0 and -1 <= act <= 0x400:
                nxt.append(c)
        if len(nxt) == len(alive) and it > 4:
            # 稳定了，多跑几轮确认
            pass
        alive = nxt
        if not alive:
            break
    print('[+] 持续 %d 轮合法后剩 %d 个' % (args.settle, len(alive)), flush=True)
    for c in alive:
        try:
            blk = pm.read_bytes(c + BASE_OFF, SPAN)
            gv = struct.unpack_from('<i', blk, 0x8190 - BASE_OFF)[0]
            act = struct.unpack_from('<i', blk, 0x8074 - BASE_OFF)[0]
            prog = struct.unpack_from('<f', blk, 0x5F34 - BASE_OFF)[0]
            hp = struct.unpack_from('<f', blk, 0x6C28 - BASE_OFF)[0]
            nz = sum(1 for b in blk if b)
            print('    0x%X gv=%d act=%d prog=%.3f hp=%.1f nz=%d'
                  % (c, gv, act, prog, hp, nz), flush=True)
        except Exception:
            pass

    print('\n[+] 盯 %.0f 秒' % args.watch, flush=True)
    state = {}
    for c in alive:
        try:
            state[c] = struct.unpack('<i', pm.read_bytes(c + 0x8190, 4))[0]
        except Exception:
            pass
    changed = {}
    t0 = time.time()
    while time.time() - t0 < args.watch:
        for c in list(state):
            try:
                gv = struct.unpack('<i', pm.read_bytes(c + 0x8190, 4))[0]
            except Exception:
                continue
            if gv != state[c]:
                if gv < 0 or gv > 900 or gv % 50:
                    del state[c]          # 变了之后不合法 → 噪声，直接剔除
                    continue
                changed[c] = changed.get(c, 0) + 1
                print('  >>> 0x%X  GV %d -> %d  (%.1fs)'
                      % (c, state[c], gv, time.time() - t0), flush=True)
                state[c] = gv
        time.sleep(0.05)

    print('\n=== 结论 ===', flush=True)
    for c, n in sorted(changed.items(), key=lambda x: -x[1])[:10]:
        print('  0x%X  GV 合法变化 %d 次' % (c, n), flush=True)
    if not changed:
        print('  无', flush=True)


if __name__ == '__main__':
    main()
