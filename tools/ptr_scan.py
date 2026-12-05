#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ptr_scan.py — 多级反向指针扫描，找从模块出发的静态指针链（只读）

用途：
  已知玩家对象地址（由 hook_player.py 抓到），向上找"谁指向它"，
  逐级回溯，直到某一级落在模块的 .data/.rdata 里 —— 那就是静态链。

实现：
  每级把所有可能的 (父对象基址, 偏移) 组合出来，用 numpy searchsorted
  在一次全内存遍历里匹配，比逐个 find 快几个数量级。

用法：
  python ptr_scan.py 0x28896692010
"""
import ctypes
import ctypes.wintypes as w
import struct
import sys
import time

import numpy as np
from pymem import Pymem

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
MAXOFF = 0x800


def regions(h):
    out = []
    mbi = MBI()
    addr = 0x10000
    while addr < 0x7FFFFFFFFFFF:
        if not k32.VirtualQueryEx(ctypes.c_void_p(h), ctypes.c_void_p(addr),
                                  ctypes.byref(mbi), ctypes.sizeof(mbi)):
            break
        sz = mbi.RegionSize or 0x1000
        if (mbi.State == 0x1000 and (mbi.Protect & 0xFF) in READ
                and not (mbi.Protect & 0x100)):
            out.append((addr, sz))
        addr += sz
    return out


def scan_for(h, regs, values):
    """一次遍历，返回所有存着 values 中某个值的地址"""
    if not len(values):
        return []
    sv = np.sort(np.array(sorted(values), dtype=np.uint64))
    CH = 16 << 20
    buf = ctypes.create_string_buffer(CH)
    got = ctypes.c_size_t(0)
    hits = []
    for addr, sz in regs:
        off = 0
        while off < sz:
            n = min(CH, sz - off)
            if k32.ReadProcessMemory(ctypes.c_void_p(h),
                                     ctypes.c_void_p(addr + off),
                                     buf, n, ctypes.byref(got)):
                m = (got.value // 8) * 8
                if m:
                    a = np.frombuffer(buf.raw[:m], dtype=np.uint64)
                    pos = np.searchsorted(sv, a)
                    pos[pos >= len(sv)] = 0
                    m2 = sv[pos] == a
                    if m2.any():
                        idx = np.nonzero(m2)[0]
                        for i in idx:
                            hits.append((addr + off + int(i) * 8, int(a[i])))
            off += n
    return hits


def main():
    target = int(sys.argv[1], 16)
    pm = Pymem("NINJAGAIDEN4-Steam.exe")
    pid, base = pm.process_id, pm.base_address
    print('[+] pid=%d base=0x%X target=0x%X' % (pid, base, target), flush=True)

    h = k32.OpenProcess(0x0410, False, pid)
    regs = regions(h)
    print('[+] %d 个可读区域' % len(regs), flush=True)

    mods = [(m.name, m.lpBaseOfDll, m.SizeOfImage) for m in pm.list_modules()
            if m.name and m.name.lower().endswith(('.exe', '.dll'))]

    cur = {target}
    chain = []          # [(storage_addr, offset_from_parent)]
    for level in range(1, 5):
        t0 = time.time()
        hits = scan_for(h, regs, cur)
        print('[L%d] 指向上一级的有 %d 处，用时 %.1fs'
              % (level, len(hits), time.time() - t0), flush=True)

        # 命中点是否在模块里 → 静态链
        stat = []
        for s, v in hits:
            for name, mb, ms in mods:
                if mb <= s < mb + ms:
                    stat.append((s, v, name, s - mb))
        if stat:
            print('\n=== 找到静态指针 ===', flush=True)
            for s, v, name, off in stat[:10]:
                print('  %s+0x%X -> 0x%X' % (name, off, v), flush=True)
            # 打印完整链
            print('\n链: %s+0x%X' % (stat[0][2], stat[0][3]), end='')
            for s, off in reversed(chain):
                print(' -> +0x%X' % off, end='')
            print(' -> +0x%X' % (target - 0) if False else '', flush=True)
            return

        # 构建下一级候选父对象
        nxt = set()
        pairs = []
        for s, v in hits:
            for off in range(0, MAXOFF + 1, 8):
                p = s - off
                if p < 0x10000 or p & 0xF:
                    continue
                nxt.add(p)
                pairs.append((p, off))
        print('     下一级候选父对象 %d 个' % len(nxt), flush=True)
        chain.append(('?', len(hits)))
        cur = nxt
        if len(nxt) > 400000:
            print('[!] 候选过多，停止')
            return
    print('[-] 4 级内没找到静态指针')


if __name__ == '__main__':
    main()
