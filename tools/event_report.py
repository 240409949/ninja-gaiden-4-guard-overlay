#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""event_report.py — 把 event_trace.py 的 CSV 拆成「哪个动作动了格挡槽」

归因规则（重要）：
  GV 的变化常常和动作状态切换落在同一帧，按「变化后」的 state 归属会把
  上一个动作的结算算到下一个动作头上。所以这里一律用**变化前一帧**的
  state 作为归属，并额外打出变化前 1 秒的 state 序列——即使结算有延迟，
  也能从序列里看出因果链。

回答三类问题：
  1. GV 台阶表 —— 每一次格挡值变化，当时是什么动作、格挡窗口是否开着
  2. 按 state 聚合 —— 每个动作的持续时长、引起的 GV 变化次数与净变化量。
     **某个 state 持续很久却一次都没变 GV，这就是「不影响」的证据**
  3. 防御窗口事件 —— gwin 跳升的每次，前后 GV 怎么走

用法：
  python event_report.py logs/evt_xxx_attack.csv
  python event_report.py logs/evt_xxx_attack.csv --map 0=idle,5=light,7=heavy
"""
import csv
import argparse
from collections import defaultdict

NUM = ['t', 'gv', 'state', 'gwin', 'clash', 'cthr',
       'prog', 'gdw', 'gdr', 't98', 'wait', 'recw', 'precise']
LOOKBACK = 1.0          # 台阶归因时回看多少秒的动作序列


def load(path):
    rows, marks = [], []
    with open(path, encoding='utf-8') as f:
        for r in csv.DictReader(f):
            rec = {}
            for k in NUM:
                try:
                    v = float(r.get(k, 'nan'))
                except (TypeError, ValueError):
                    v = float('nan')
                if v != v:
                    rec = None
                    break
                rec[k] = v
            if rec is None:
                continue
            rec['gv'] = int(rec['gv'])
            rec['state'] = int(rec['state'])
            rows.append(rec)
            if (r.get('mark') or '').strip():
                marks.append(rec['t'])
    return rows, marks


def parse_map(s):
    m = {}
    for part in (s or '').split(','):
        if '=' in part:
            k, v = part.split('=', 1)
            try:
                m[int(k, 0)] = v.strip()
            except ValueError:
                pass
    return m


def build_steps(rows):
    """台阶 = GV 相邻两帧不等。上下文取变化**前一帧**。"""
    steps = []
    for i in range(1, len(rows)):
        a, b = rows[i - 1], rows[i]
        if a['gv'] == b['gv']:
            continue
        # 取变化前 LOOKBACK 秒的窗口，正序记录每段的**开始**时间
        j = i - 1
        while j >= 0 and rows[j]['t'] >= a['t'] - LOOKBACK:
            j -= 1
        seq = []
        for r in rows[j + 1:i]:
            if not seq or seq[-1][0] != r['state']:
                seq.append((r['state'], r['t']))
        steps.append({
            't': b['t'], 'from': a['gv'], 'to': b['gv'], 'd': b['gv'] - a['gv'],
            'prev_state': a['state'], 'state': b['state'],
            'gwin': a['gwin'], 'clash': a['clash'], 'precise': a['precise'],
            'seq': seq,
        })
    return steps


def main():
    ap = argparse.ArgumentParser(description='格挡事件归因报告')
    ap.add_argument('csv')
    ap.add_argument('--map', default='', help='状态映射，如 0=idle,5=light,7=heavy')
    ap.add_argument('--top', type=int, default=60)
    ap.add_argument('--timeline', action='store_true',
                    help='额外输出按时间排序的事件时间线，用于对照录像')
    args = ap.parse_args()

    rows, marks = load(args.csv)
    mp = parse_map(args.map)
    if len(rows) < 5:
        print('[!] 有效帧太少：%d' % len(rows))
        return

    def nm(st):
        return mp.get(st, 'state%s' % st)

    dur = rows[-1]['t'] - rows[0]['t']
    print('=' * 78)
    print('文件 %s' % args.csv)
    print('有效帧 %d，时长 %.1f 秒，平均 %.0f Hz' % (len(rows), dur, len(rows) / max(dur, 1e-6)))
    if marks:
        print('标记点 %d 个：%s' % (len(marks), ', '.join('%.2fs' % m for m in marks[:24])))
    print('=' * 78)

    steps = build_steps(rows)

    # ---------------- 1. 台阶表 ----------------
    print('\n=== 1. 格挡值台阶（共 %d 次，归属=变化前一帧的动作）===' % len(steps))
    if not steps:
        print('  整段没有任何 GV 变化。')
    else:
        print('  %8s  %5s %5s %5s  %-9s %6s %6s | %s'
              % ('t(s)', 'from', 'to', 'Δ', '动作', 'gwin', 'clash', '前1s动作序列'))
        for s in steps[:args.top]:
            seq = ' → '.join('%s@%.2f' % (nm(st), t) for st, t in s['seq'])
            print('  %8.3f  %5d %5d %+5d  %-9s %6.2f %6.2f | %s'
                  % (s['t'], s['from'], s['to'], s['d'],
                     nm(s['prev_state']), s['gwin'], s['clash'], seq))
        if len(steps) > args.top:
            print('  ...（还有 %d 条）' % (len(steps) - args.top))

    # ---------------- 2. 按 state 聚合 ----------------
    segs = []
    start_t, start_gv, cur = rows[0]['t'], rows[0]['gv'], rows[0]['state']
    for r in rows[1:]:
        if r['state'] != cur:
            segs.append({'state': cur, 't0': start_t, 't1': r['t'], 'gv0': start_gv})
            cur = r['state']
            start_t, start_gv = r['t'], r['gv']
    segs.append({'state': cur, 't0': start_t, 't1': rows[-1]['t'], 'gv0': start_gv})

    agg = defaultdict(lambda: {'dur': 0.0, 'n': 0, 'steps': []})
    for sg in segs:
        a = agg[sg['state']]
        a['dur'] += sg['t1'] - sg['t0']
        a['n'] += 1
    for s in steps:
        agg[s['prev_state']]['steps'].append(s)

    print('\n=== 2. 按动作聚合（谁动了格挡槽）===')
    print('  %-10s %5s %9s %7s %9s %7s'
          % ('动作', '段数', '总时长s', '变化次数', '净Δ', '平均Δ'))
    for st, a in sorted(agg.items(), key=lambda kv: (-len(kv[1]['steps']), -kv[1]['dur'])):
        k = len(a['steps'])
        net = sum(s['d'] for s in a['steps'])
        avg = net / k if k else 0
        flag = '' if k else '   <- 整段无变化'
        print('  %-10s %5d %9.1f %7d %+9d %+7.1f%s'
              % (nm(st), a['n'], a['dur'], k, net, avg, flag))

    # ---------------- 3. 防御窗口 ----------------
    idxs = []
    prev_open = False
    for i, r in enumerate(rows):
        op = r['gwin'] >= 1.5
        if op and not prev_open:
            idxs.append(i)
        prev_open = op

    print('\n=== 3. 格挡窗口打开（+0xBB34 >= 1.5，共 %d 次）===' % len(idxs))
    if not idxs:
        print('  没有捕获到窗口打开。若本轮是防御测试，说明触发条件没命中。')
    else:
        print('  %8s  %5s  %-9s  %6s  %8s  %s'
              % ('t(s)', 'GV前', '动作', 'clash', 'precise', '这一击的 GV 走向'))
        for i in idxs[:args.top]:
            w = rows[i]
            base_gv = rows[i - 1]['gv'] if i > 0 else w['gv']
            win_rows = [x for x in rows
                        if w['t'] <= x['t'] <= w['t'] + 1.0]
            if not win_rows:
                continue
            clash = max(x['clash'] for x in win_rows)
            precise = max(x['precise'] for x in win_rows)
            seq = [base_gv] + [x['gv'] for x in win_rows]
            walk = [seq[0]] + [b for a, b in zip(seq, seq[1:]) if a != b]
            print('  %8.3f  %5d  %-9s  %6.2f  %8.3f  %s'
                  % (w['t'], base_gv, nm(w['state']), clash, precise,
                     ' → '.join(str(v) for v in walk)))

        # 按"这一击扣了多少"分组：基准取窗口打开**前一帧**的 GV，
        # 因为 GV 结算常常和窗口打开落在同一帧
        buckets = defaultdict(int)
        for i in idxs:
            w = rows[i]
            base_gv = rows[i - 1]['gv'] if i > 0 else w['gv']
            after = [x for x in rows if w['t'] <= x['t'] <= w['t'] + 1.0]
            if not after:
                continue
            d = after[-1]['gv'] - base_gv
            buckets[d] += 1
        print('\n  按「这一击的 GV 净变化」分组（基准 = 窗口打开前一帧）：')
        for d, c in sorted(buckets.items()):
            tag = '  <- 没扣格挡，可能是精防/免消耗' if d == 0 else ''
            print('    ΔGV %+5d : %3d 次%s' % (d, c, tag))

    # ---------------- 4. 相击 / 虎搏 ----------------
    cidx = []
    prev_c = 0.0
    for i, r in enumerate(rows):
        if r['clash'] >= 0.5 and prev_c < 0.5:
            cidx.append(i)
        prev_c = r['clash']

    print('\n=== 4. 相击事件（+0x6D18 置位，共 %d 次）===' % len(cidx))
    if not cidx:
        print('  没有捕获到相击。若本轮确实做了相击，说明 +0x6D18 不是这个标志。')
    else:
        print('  %8s  %5s  %-9s  %8s  %7s  %s'
              % ('t(s)', 'GV', '动作', 'precise峰', 'GVΔ', '相击后 1.5s 的 precise 走向'))
        for i in cidx[:args.top]:
            r = rows[i]
            after = [x for x in rows if r['t'] <= x['t'] <= r['t'] + 1.5]
            if not after:
                continue
            pmax = max(x['precise'] for x in after)
            base = rows[i - 1]['gv'] if i > 0 else r['gv']
            d = after[-1]['gv'] - base
            pseq = [after[0]['precise']] + \
                   [b['precise'] for a, b in zip(after, after[1:])
                    if a['precise'] != b['precise']]
            print('  %8.3f  %5d  %-9s  %8.3f  %+7d  %s'
                  % (r['t'], r['gv'], nm(r['state']), pmax, d,
                     ' → '.join('%.3f' % v for v in pseq[:7])))

        # 相击瞬间格挡窗口是否也打开 —— 用来判断相击走的是防御判定还是独立判定
        gw_open = sum(1 for i in cidx if rows[i]['gwin'] >= 1.5)
        print('\n  相击瞬间 +0xBB34 >= 1.5 的次数：%d / %d'
              % (gw_open, len(cidx)))
        print('  （全 0 = 相击是独立判定，不走格挡窗口；大量命中 = 走防御判定）')

    # ---------------- 5. 结论 ----------------
    touched = [nm(st) for st, a in agg.items() if a['steps']]
    clean = [nm(st) for st, a in agg.items() if not a['steps'] and a['dur'] > 2.0]
    print('\n=== 5. 结论 ===')
    print('  引起 GV 变化的动作：%s' % (', '.join(touched) if touched else '无'))
    print('  持续 >2s 但 GV 零变化：%s' % (', '.join(clean) if clean else '无'))
    print('  （GV 越大越空：净Δ 为正 = 消耗格挡次数，为负 = 回充）')

    # ---------------- 6. 时间线 ----------------
    if args.timeline:
        ev = []
        for s in steps:
            ev.append((s['t'], 'GV %+d' % s['d'],
                       'state=%s gwin=%.2f clash=%.2f precise=%.3f'
                       % (nm(s['prev_state']), s['gwin'], s['clash'], s['precise'])))
        for i in cidx:
            r = rows[i]
            ev.append((r['t'], '相击', 'GV=%d state=%s' % (r['gv'], nm(r['state']))))
        for i in idxs:
            r = rows[i]
            ev.append((r['t'], '格挡窗口', 'GV=%d state=%s' % (r['gv'], nm(r['state']))))
        for sg in segs:
            if sg['t1'] - sg['t0'] >= 0.3:
                ev.append((sg['t0'], '动作', nm(sg['state'])))
        ev.sort()
        print('\n=== 6. 时间线（按时间排序，对照录像用）===')
        for t, kind, detail in ev[:args.top * 6]:
            print('  %8.3f  %-10s %s' % (t, kind, detail))
        if len(ev) > args.top * 6:
            print('  ...（还有 %d 条，用 --top 放大）' % (len(ev) - args.top * 6))


if __name__ == '__main__':
    main()
