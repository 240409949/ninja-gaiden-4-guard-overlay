#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""gb_diff.py — 分析 gb_capture.py 拍的快照，找「只在崩防时变化」的字段

用法：
  python gb_diff.py logs/gbcap_20261216_235000
  python gb_diff.py logs/gbcap_... --event 3        # 只看某个事件
  python gb_diff.py logs/gbcap_... --common         # 各事件共有/独有的对比
"""
import argparse
import glob
import os
import struct
import sys


def load(p):
    with open(p, 'rb') as f:
        return f.read()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dir')
    ap.add_argument('--event', type=int, default=0)
    ap.add_argument('--common', action='store_true')
    ap.add_argument('--min', type=float, default=0.0)
    args = ap.parse_args()

    ev = []
    with open(os.path.join(args.dir, 'events.csv'), 'r', encoding='utf-8') as f:
        for line in f:
            if line.startswith('#') or line.startswith('idx'):
                continue
            p = line.strip().split(',')
            if len(p) < 8:
                continue
            ev.append(p)
    print('事件数 %d' % len(ev))
    for p in ev:
        print('  ev%s t=%.1fs  gv %s->%s  wait %s->%s  cd %s->%s' % (
            p[0], int(p[1]) / 1000.0, p[2], p[5], p[3], p[6], p[4], p[7]))

    if not ev:
        return 1

    NAMES = ['before', '+0.05s', '+0.40s', '+0.90s', '+1.60s', '+2.60s']
    res = {}
    for p in ev:
        idx = int(p[0])
        if args.event and idx != args.event:
            continue
        b = load(os.path.join(args.dir, 'e%d_before.bin' % idx))
        afters = []
        for k in range(5):
            fn = os.path.join(args.dir, 'e%d_%d.bin' % (idx, k))
            afters.append(load(fn) if os.path.exists(fn) else None)
        n = min([len(b)] + [len(a) for a in afters if a])
        d = {}
        for off in range(0, n - 3, 4):
            vb = struct.unpack_from('<I', b, off)[0]
            vals = [vb]
            for a in afters:
                vals.append(struct.unpack_from('<I', a, off)[0] if a else 0)
            if any(v != vb for v in vals[1:]):
                d[off] = vals
        res[idx] = d
        if not args.common:
            print('\n=== ev%d  变化字段 %d 个 ===' % (idx, len(d)))
            # 只列「事件后 0.4s 起稳定不变」的（状态/标志），再列持续变化的计时器
            stable = {o: v for o, v in d.items() if v[2] == v[3] == v[4] == v[5] and v[1] != v[0]}
            print('-- 0.4s 后保持不变（%d）--' % len(stable))
            for o, v in sorted(stable.items()):
                print('  +0x%05X  %08X -> %08X   (i32 %d -> %d,  f32 %.3f -> %.3f)' % (
                    o, v[0], v[1], struct.unpack('<i', struct.pack('<I', v[0]))[0],
                    struct.unpack('<i', struct.pack('<I', v[1]))[0],
                    struct.unpack('<f', struct.pack('<I', v[0]))[0],
                    struct.unpack('<f', struct.pack('<I', v[1]))[0]))
            print('-- 其余变化（%d）--' % (len(d) - len(stable)))
            for o, v in sorted(d.items()):
                if o in stable:
                    continue
                print('  +0x%05X  %s' % (o, ' '.join('%08X' % x for x in v)))
    if args.common:
        alloff = {}
        for idx, d in res.items():
            for o in d:
                alloff.setdefault(o, set()).add(idx)
        ids = sorted(res.keys())
        print('\n=== 各事件共有的变化字段（全部 %d 个事件都有） ===' % len(ids))
        for o in sorted(alloff):
            if len(alloff[o]) == len(ids):
                row = []
                for idx in ids:
                    v = res[idx][o]
                    row.append('%d:%.3g->%.3g' % (idx, struct.unpack('<f', struct.pack('<I', v[0]))[0],
                                                  struct.unpack('<f', struct.pack('<I', v[1]))[0]))
                print('  +0x%05X  %s' % (o, '  '.join(row)))
        print('\n=== 只在部分事件里变化的字段 ===')
        for o in sorted(alloff):
            if len(alloff[o]) != len(ids):
                print('  +0x%05X  出现于事件 %s' % (o, sorted(alloff[o])))
    return 0


if __name__ == '__main__':
    sys.exit(main())
