#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""event_trace.py — 动作事件与格挡值的同轴采集器（只读，不写内存）

为什么要它：
  想回答"某个动作对格挡槽有没有影响"，靠人手按 F4 打标记是不行的——
  手里剑、轻攻的节奏比人手快，UT/OT 又是连续动作。必须让工具自己把
  「动作状态」和「GV 变化」放在同一条时间轴上，事后按状态切分归因。

一次采样覆盖三个区间（共 3 次 ReadProcessMemory）：
  [0x5F00, 0x8290)  9 KB   gv / state / clash / prog / gdw / gdr / t98 / wait / recw
  [0xB000, 0xBC00)  3 KB   guard window (+0xBB34)，防御类事件的自动触发源
  0x1140            4 B    precise tiger-clash judge（不在上面两块里）

输出：每帧一行的时间序列 CSV，列见 COLS。
      F4 可在时间轴上打一个 #MARK 锚点（零依赖，GetAsyncKeyState）。

用法：
  python event_trace.py --secs 90 --tag attack
  python event_trace.py --secs 120 --hz 400 --tag defense

分析用同目录的 event_report.py。
"""
import os
import sys
import time
import struct
import argparse
import ctypes

try:
    from pymem import Pymem
except ImportError:
    print('[!] pip install pymem')
    sys.exit(1)

PROC = 'NINJAGAIDEN4-Steam.exe'
HERE = os.path.dirname(os.path.abspath(__file__))
ADDR_FILE = os.path.join(HERE, 'guard_addr.txt')
LOG_DIR = os.path.join(HERE, 'logs')

MAIN_OFF, MAIN_SPAN = 0x5F00, 0x2400
TAIL_OFF, TAIL_SPAN = 0xB000, 0x0C00
P_PRECISE = 0x1140

# (列名, RVA, struct 类型)  —— 全部落在 MAIN 块内
FIELDS = [
    ('gv',    0x8190, 'i'),   # 格挡值 0=满(9次) 900=空
    ('state', 0x8074, 'i'),   # 动作状态 ID，奇数=攻击类
    ('clash', 0x6D18, 'f'),   # 相击成功标志 1.0
    ('cthr',  0x6D14, 'f'),   # 相击判定阈值
    ('prog',  0x5F34, 'f'),   # 崩防恢复进度 0..1
    ('gdw',   0x5F38, 'f'),   # 崩防恢复前等待帧
    ('gdr',   0x5F3C, 'f'),   # 崩防填充速率
    ('t98',   0x6C98, 'f'),   # 崩防判定冷却
    ('wait',  0x8194, 'f'),   # 距下次 GV 变化的倒计时
    ('recw',  0x6C6C, 'f'),   # 恢复等待倒计时
]
GWIN = 0xBB34                 # 格挡窗口：<1.5 关闭，>=1.5 打开

COLS = ['t', 'gv', 'state', 'gwin', 'clash', 'cthr',
        'prog', 'gdw', 'gdr', 't98', 'wait', 'recw', 'precise']

VK_MARK = 0x73                # F4


def pressed(vk):
    return bool(ctypes.windll.user32.GetAsyncKeyState(vk) & 0x8000)


def get_base(pm):
    """优先读 guard_addr.txt；没有就现扫一次（复用 find_player_scan 的签名）。"""
    if os.path.exists(ADDR_FILE):
        try:
            with open(ADDR_FILE, encoding='utf-8') as f:
                return int(f.read().strip(), 16)
        except Exception:
            pass
    print('[!] 没有 guard_addr.txt，先跑一次 find_player_scan.py --save')
    print('    或者用 --player 0x... 直接指定')
    return None


def main():
    ap = argparse.ArgumentParser(description='动作事件 + 格挡值同轴采集（只读）')
    ap.add_argument('--secs', type=float, default=90.0)
    ap.add_argument('--hz', type=float, default=500.0, help='采样率上限，默认 500')
    ap.add_argument('--tag', default='run', help='写进文件名，便于分辨轮次')
    ap.add_argument('--player', type=lambda x: int(x, 0), default=None)
    args = ap.parse_args()

    pm = Pymem(PROC)
    base = args.player if args.player is not None else get_base(pm)
    if not base:
        sys.exit(1)

    os.makedirs(LOG_DIR, exist_ok=True)
    path = os.path.join(LOG_DIR, 'evt_%s_%s.csv'
                        % (time.strftime('%Y%m%d_%H%M%S'), args.tag))
    fh = open(path, 'w', encoding='utf-8', newline='')
    fh.write(','.join(COLS) + ',mark\n')

    main_addr = base + MAIN_OFF
    tail_addr = base + TAIL_OFF
    precise_addr = base + P_PRECISE

    def f32(addr):
        try:
            return struct.unpack('<f', pm.read_bytes(addr, 4))[0]
        except Exception:
            return float('nan')

    print('[+] 玩家对象 0x%X' % base)
    print('[+] 采样 %.0f Hz / %.0f 秒，F4 打标记' % (args.hz, args.secs))
    print('[+] 日志 %s' % path)
    print('     t(s)     GV  state  gwin   clash  | 变化')
    print('    ' + '-' * 66)

    interval = 1.0 / args.hz if args.hz > 0 else 0.0
    t0 = time.perf_counter()
    n = 0
    n_gv = 0
    prev_gv = None
    prev_state = None
    prev_gwin_open = False
    last_mark = 0.0
    buf = []
    FLUSH_EVERY = 250

    try:
        while True:
            t = time.perf_counter() - t0
            if t > args.secs:
                break

            # --- 主块 ---
            try:
                blk = pm.read_bytes(main_addr, MAIN_SPAN)
            except Exception:
                blk = None

            row = {'t': t}
            if blk is not None:
                for name, rva, ty in FIELDS:
                    row[name] = struct.unpack_from('<' + ty, blk, rva - MAIN_OFF)[0]
            else:
                for name, _, _ in FIELDS:
                    row[name] = float('nan')

            # --- 格挡窗口 ---
            try:
                tb = pm.read_bytes(tail_addr, TAIL_SPAN)
                row['gwin'] = struct.unpack_from('<f', tb, GWIN - TAIL_OFF)[0]
            except Exception:
                row['gwin'] = float('nan')

            # --- 精准虎搏判定 ---
            row['precise'] = f32(precise_addr)

            # --- 打标记 ---
            mark = ''
            if pressed(VK_MARK) and t - last_mark > 0.6:
                last_mark = t
                mark = 'MARK'
                print('  %8.3f  ---- MARK ----  GV=%s state=%s gwin=%.2f'
                      % (t, row['gv'], row['state'], row['gwin']), flush=True)

            buf.append('%s,%s\n' % (
                ','.join('%.4f' % row[c] if isinstance(row[c], float) else str(row[c])
                         for c in COLS),
                mark))
            n += 1

            # --- 控制台只报有意义的变化 ---
            gv = row['gv']
            st = row['state']
            gw = row['gwin']
            gwin_open = (gw == gw) and gw >= 1.5
            if prev_gv is not None and gv != prev_gv and gv == gv:
                n_gv += 1
                print('  %8.3f  %5d -> %-5d  state=%-4s gwin=%-6.2f clash=%-5.2f'
                      % (t, prev_gv, gv, st, gw, row['clash']), flush=True)
            if gwin_open and not prev_gwin_open:
                print('  %8.3f  [防御窗口打开]  GV=%d state=%s'
                      % (t, gv, st), flush=True)
            if prev_state is not None and st != prev_state:
                print('  %8.3f  [state %s -> %s]  GV=%d'
                      % (t, prev_state, st, gv), flush=True)
            prev_gv = gv if gv == gv else prev_gv
            prev_state = st
            prev_gwin_open = gwin_open

            if len(buf) >= FLUSH_EVERY:
                fh.write(''.join(buf))
                buf.clear()

            # --- 限速 ---
            if interval > 0:
                dt = interval - (time.perf_counter() - t0 - t)
                if dt > 0:
                    time.sleep(dt)
    except KeyboardInterrupt:
        print('\n[!] 中断')
    finally:
        fh.write(''.join(buf))
        fh.close()

    el = time.perf_counter() - t0
    print('\n[+] 结束：%d 帧 / %.1f 秒 = %.0f Hz，GV 变化 %d 次'
          % (n, el, n / max(el, 1e-6), n_gv))
    print('[+] %s' % path)
    print('    分析：python event_report.py "%s"' % path)


if __name__ == '__main__':
    main()
