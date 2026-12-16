#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""gb_capture.py — 抓「崩防瞬间」的玩家对象快照，用来找可区分的事件字段（只读）

背景：日志里能看到的只有 gv / wait / cd98 三个字段。实测
  - 普通格挡：gv += 100，wait -> 180，cd98 -> 10
  - 精防 / 强攻击崩防：gv 不变，wait -> 180，cd98 -> 10   （三者完全同形）
  - 受伤：gv -> 0，wait 不动，cd98 -> 10
所以只看这三个字段分不出「精防」和「崩防」。这个脚本在每次格挡事件
（cd98 从 <1 跳到 >5）前后把玩家对象 [base, base+0x20000) 整块拍下来，
事后离线差分，找只在崩防时出现的字段（例如硬直计时器 / 状态 ID）。

用法：
  python gb_capture.py --secs 90
  python gb_capture.py --base 0x2D01492E010 --secs 60

基址默认取 logs/ 下最新的 hud_*.csv 里最后一行 #BASE（HUD 每次重新锁定都会写）。
"""
import ctypes
import ctypes.wintypes as w
import glob
import os
import struct
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
LOG_DIR = os.path.join(os.path.dirname(HERE), 'logs')
PROC = 'ninjagaiden4-steam.exe'

REGION = 0x20000            # 玩家对象快照范围
O_GV, O_WAIT, O_CD98 = 0x8190, 0x8194, 0x6C98
DELAYS = (0.05, 0.40, 0.90, 1.60, 2.60)   # 事件后各拍一张

k32 = ctypes.WinDLL('kernel32', use_last_error=True)
k32.CreateToolhelp32Snapshot.restype = ctypes.c_void_p
k32.OpenProcess.restype = ctypes.c_void_p
k32.ReadProcessMemory.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p,
                                  ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
k32.ReadProcessMemory.restype = ctypes.c_int


class PE32(ctypes.Structure):
    _fields_ = [('dwSize', w.DWORD), ('cntUsage', w.DWORD), ('th32ProcessID', w.DWORD),
                ('th32DefaultHeapID', ctypes.c_void_p), ('th32ModuleID', w.DWORD),
                ('cntThreads', w.DWORD), ('th32ParentProcessID', w.DWORD),
                ('pcPriClassBase', ctypes.c_long), ('dwFlags', w.DWORD),
                ('szExeFile', ctypes.c_wchar * 260)]


def find_pid():
    snap = k32.CreateToolhelp32Snapshot(2, 0)
    pe = PE32()
    pe.dwSize = ctypes.sizeof(PE32)
    ok = k32.Process32FirstW(ctypes.c_void_p(snap), ctypes.byref(pe))
    while ok:
        if pe.szExeFile.lower() == PROC:
            pid = pe.th32ProcessID
            k32.CloseHandle(ctypes.c_void_p(snap))
            return pid
        ok = k32.Process32NextW(ctypes.c_void_p(snap), ctypes.byref(pe))
    k32.CloseHandle(ctypes.c_void_p(snap))
    return None


def latest_base(max_age=3.0):
    """最新一份**仍在写入**的 hud_*.csv 的最后一行 #BASE。
    只看 3 秒内更新过的文件，避免拿到已关闭 HUD 的旧日志里的过期基址。"""
    files = sorted(glob.glob(os.path.join(LOG_DIR, 'hud_*.csv')))
    now = time.time()
    for f in reversed(files):
        try:
            if now - os.path.getmtime(f) > max_age:
                continue
        except OSError:
            continue
        base = None
        with open(f, 'r', encoding='utf-8', errors='ignore') as fh:
            for line in fh:
                if line.startswith('#BASE'):
                    try:
                        base = int(line.split()[1], 16)
                    except Exception:
                        pass
        if base:
            return base, f
    return None, None


def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument('--base', default=None)
    ap.add_argument('--secs', type=float, default=90)
    ap.add_argument('--wait-lock', type=float, default=0, help='基址无效时最多等多少秒让 HUD 重新锁定')
    ap.add_argument('--out', default=None)
    args = ap.parse_args()

    pid = find_pid()
    if not pid:
        print('[!] 游戏进程不在')
        return 1
    h = k32.OpenProcess(0x10 | 0x400, False, pid)
    if not h:
        print('[!] OpenProcess 失败')
        return 1

    def rpm(addr, n):
        buf = ctypes.create_string_buffer(n)
        got = ctypes.c_size_t(0)
        if not k32.ReadProcessMemory(ctypes.c_void_p(h), ctypes.c_void_p(addr),
                                     buf, n, ctypes.byref(got)) or got.value != n:
            return None
        return buf.raw

    # 取基址；--wait-lock 时基址无效就轮询等 HUD 重新锁定
    t_lock = time.time() + max(0.0, args.wait_lock)
    while True:
        if args.base:
            base = int(args.base, 16)
            src = '--base'
        else:
            base, src = latest_base()
        ok = False
        if base:
            head = rpm(base + O_GV, 8)
            cd0 = rpm(base + O_CD98, 4)
            if head and cd0:
                gv, wait = struct.unpack('<if', head)
                cd = struct.unpack('<f', cd0)[0]
                ok = (0 <= gv <= 4000 and gv % 50 == 0 and -5.0 <= cd <= 400.0)
        if ok:
            break
        if time.time() >= t_lock:
            print('[!] 没有有效基址（gv=%s）。先在游戏里格挡一次让 HUD 重新锁定，再跑本脚本。'
                  % (gv if base else 'n/a'))
            return 2
        time.sleep(0.4)
    print('[+] base 0x%X (来自 %s)  gv=%d wait=%.2f cd98=%.2f' % (base, src, gv, wait, cd))

    out = args.out or os.path.join(LOG_DIR, 'gbcap_' + time.strftime('%Y%m%d_%H%M%S'))
    os.makedirs(out, exist_ok=True)
    meta = open(os.path.join(out, 'events.csv'), 'w', encoding='utf-8')
    meta.write('#BASE 0x%X region 0x%X\n' % (base, REGION))
    meta.write('idx,t_ms,tick,gv_before,wait_before,cd_before,gv_after,wait_after,cd_after\n')
    meta.flush()

    def snap(addr, n):
        """分块读，失败返回 None"""
        outb = bytearray()
        step = 0x4000
        for off in range(0, n, step):
            b = rpm(addr + off, min(step, n - off))
            if b is None:
                return None
            outb += b
        return bytes(outb)

    t0 = time.time()
    t_end = t0 + args.secs
    last_cd = cd
    last_ev = -10.0
    ev_idx = 0
    before = snap(base, REGION)
    before_t = time.time()
    pending = []          # [(due_time, ev_idx, slot, base, gv_after, wait_after, cd_after)]
    ev_info = {}
    last_idle_snap = 0.0

    print('[+] 开始采集 %.0f 秒。请在游戏里依次做（每步间隔 4 秒以上）：' % args.secs)
    print('    1) 普通格挡一次   2) 精防一次   3) 吃强攻击崩防一次   4) 受伤一次')
    sys.stdout.flush()

    t_next_base_check = time.time() + 0.5

    while time.time() < t_end:
        now = time.time()
        # 跟随 HUD 的 #BASE（切场景 / 重新定位后基址会变）
        if now >= t_next_base_check and not args.base:
            t_next_base_check = now + 0.5
            nb, _src = latest_base()
            if nb and nb != base:
                hd0 = rpm(nb + O_GV, 8)
                cd0 = rpm(nb + O_CD98, 4)
                if hd0 and cd0:
                    g0, w0 = struct.unpack('<if', hd0)
                    c0 = struct.unpack('<f', cd0)[0]
                    if 0 <= g0 <= 4000 and g0 % 50 == 0 and -5.0 <= c0 <= 400.0:
                        base = nb
                        before = snap(base, REGION)
                        last_cd = c0
                        print('[base] 跟随 HUD 切到 0x%X (gv=%d wait=%.2f cd=%.2f)' % (base, g0, w0, c0))
                        sys.stdout.flush()
        hd = rpm(base + O_GV, 8)
        cdb = rpm(base + O_CD98, 4)
        if hd and cdb:
            gv, wait = struct.unpack('<if', hd)
            cd = struct.unpack('<f', cdb)[0]
            if cd > 5.0 and last_cd < 1.0 and now - last_ev > 0.8:
                # 事件
                last_ev = now
                ev_idx += 1
                ev_info[ev_idx] = dict(t=now - t0, tick=k32.GetTickCount() & 0xFFFFFFFF, gv_b=gv, wait_b=wait, cd_b=cd,
                                       gv_a=None, wait_a=None, cd_a=None)
                if before is not None:
                    with open(os.path.join(out, 'e%d_before.bin' % ev_idx), 'wb') as fh:
                        fh.write(before)
                for k, d in enumerate(DELAYS):
                    pending.append([now + d, ev_idx, k, None, None, None])
                print('[ev %d] t=%.2f gv=%d wait=%.2f cd=%.2f' % (ev_idx, now - t0, gv, wait, cd))
                sys.stdout.flush()
            # 事件后读一次 gv/wait/cd 记到 ev_info（第一次超过 0.05s 时）
            if ev_idx and ev_info[ev_idx]['gv_a'] is None and now - last_ev > 0.05:
                ev_info[ev_idx]['gv_a'] = gv
                ev_info[ev_idx]['wait_a'] = wait
                ev_info[ev_idx]['cd_a'] = cd
            last_cd = cd
            # 空闲时刷新 before 快照
            if cd < 0.5 and now - last_ev > 1.5 and now - last_idle_snap > 0.3:
                b = snap(base, REGION)
                if b is not None:
                    before = b
                    before_t = now
                    last_idle_snap = now
        # 处理到期快照
        for p in pending:
            if p[0] is not None and now >= p[0]:
                b = snap(base, REGION)
                if b is not None:
                    with open(os.path.join(out, 'e%d_%d.bin' % (p[1], p[2])), 'wb') as fh:
                        fh.write(b)
                p[0] = None
        pending = [p for p in pending if p[0] is not None]
        # 记录事件行
        for k in sorted(ev_info):
            if not ev_info[k].get('written') and ev_info[k]['gv_a'] is not None \
                    and now - last_ev > 0.2:
                e = ev_info[k]
                meta.write('%d,%.0f,%d,%d,%.2f,%.2f,%d,%.2f,%.2f\n' % (
                    k, e['t'] * 1000, e['tick'], e['gv_b'], e['wait_b'], e['cd_b'],
                    e['gv_a'], e['wait_a'], e['cd_a']))
                meta.flush()
                e['written'] = True
        time.sleep(0.004)

    meta.close()
    print('[+] 完成：%d 个事件，输出目录 %s' % (ev_idx, out))
    return 0


if __name__ == '__main__':
    sys.exit(main())
