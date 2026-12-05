#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""find_gv_writers.py — 穷举所有触碰 player+<off> 的指令，并区分读 / 写 / 取地址

为什么不用 disasm_static.py --field：
  1. 它的 search_field 没设 md.skipdata，capstone 遇到无法解码的字节就停，
     .text 里跳转表一多就扫不完，结论不可靠
  2. 它用字符串包含匹配 "0x8190"，会被立即数（mov eax,0x8190）误伤
  3. 它不区分读和写 —— 而"有没有遗漏的写点"才是关键

这里用 capstone detail 模式按 mem.disp 精确匹配，并把
  * 写（第 0 个操作数是内存）
  * 读（内存出现在第 1 个及以后操作数）
  * lea（取地址，后续可能经指针间接写）
分开列。

用法：
  python find_gv_writers.py --off 0x8190
  python find_gv_writers.py --off 0x8190 --base rbx     # 只看 [rbx+..]
  python find_gv_writers.py --off 0x8190 --exe "D:\\...\\NINJAGAIDEN4-steam.org"
"""
import os
import sys
import struct
import argparse

try:
    from capstone import Cs, CS_ARCH_X86, CS_MODE_64
    from capstone.x86 import X86_OP_MEM, X86_OP_REG
except ImportError:
    print('[!] 需要 capstone: pip install capstone')
    sys.exit(1)

if hasattr(sys.stdout, 'reconfigure'):
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')

# 明确不写目标操作数的指令
NON_WRITE = {'cmp', 'test', 'bt', 'ucomiss', 'comiss', 'vucomiss', 'vcomiss',
             'ptest', 'vptest'}


class PE:
    def __init__(self, path):
        with open(path, 'rb') as f:
            self.d = f.read()
        d = self.d
        if d[:2] != b'MZ':
            raise ValueError('不是 PE 文件')
        e = struct.unpack_from('<I', d, 0x3C)[0]
        if d[e:e + 4] != b'PE\0\0':
            raise ValueError('PE 签名不对')
        coff = e + 4
        nsec = struct.unpack_from('<H', d, coff + 2)[0]
        size_opt = struct.unpack_from('<H', d, coff + 16)[0]
        opt = coff + 20
        magic = struct.unpack_from('<H', d, opt)[0]
        self.image_base = struct.unpack_from('<Q', d, opt + 24)[0] if magic == 0x20B \
            else struct.unpack_from('<I', d, opt + 28)[0]
        sec = opt + size_opt
        self.sections = []
        for i in range(nsec):
            b = sec + i * 40
            name = d[b:b + 8].rstrip(b'\0').decode('ascii', 'replace')
            vsize, va, rawsize, rawptr = struct.unpack_from('<IIII', d, b + 8)
            self.sections.append((name, va, vsize, rawptr, rawsize))

    def text(self):
        for name, va, vsize, rawptr, rawsize in self.sections:
            if name == '.text':
                return va, rawptr, min(vsize, rawsize) or rawsize
        raise ValueError('找不到 .text')


def reg_name(ins, op):
    try:
        return ins.reg_name(op.mem.base)
    except Exception:
        return '?'


def main():
    ap = argparse.ArgumentParser(description='穷举 player+off 的读/写/lea 指令')
    ap.add_argument('--off', default='0x8190')
    ap.add_argument('--exe', default=None)
    ap.add_argument('--base', default=None, help='只统计某个基址寄存器，如 rbx')
    ap.add_argument('--limit', type=int, default=400)
    args = ap.parse_args()

    off = int(args.off, 16)
    exe = args.exe or os.environ.get('NG4_EXE')
    if not exe:
        cand = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'game_path.txt')
        if os.path.isfile(cand):
            exe = open(cand, encoding='utf-8').read().strip()
    if not exe or not os.path.isfile(exe):
        sys.exit('[!] 找不到 PE，用 --exe 指定明文 .org 文件')

    pe = PE(exe)
    tva, toff, tsize = pe.text()
    code = pe.d[toff:toff + tsize]
    print('[+] %s' % exe)
    print('[+] .text RVA 0x%X  %d 字节（%.1f MB）' % (tva, tsize, tsize / 1048576))

    md = Cs(CS_ARCH_X86, CS_MODE_64)
    md.detail = True
    md.skipdata = True          # 关键：否则遇无效字节即停

    writers, readers, leas = [], [], []
    n_ins = 0
    for ins in md.disasm(code, tva):
        if ins.id == 0:          # skipdata 产生的 .byte 伪指令
            continue
        try:
            ops = ins.operands
        except Exception:
            continue
        n_ins += 1
        if not ops:
            continue
        hit_mem = None
        for i, op in enumerate(ops):
            if op.type == X86_OP_MEM and op.mem.disp == off:
                hit_mem = (i, op)
                break
        if hit_mem is None:
            continue
        i, op = hit_mem
        base = reg_name(ins, op)
        if args.base and base != args.base:
            continue
        rec = (ins.address, ins.bytes.hex(' '), ins.mnemonic, ins.op_str, base, i)
        if ins.mnemonic == 'lea':
            leas.append(rec)
        elif i == 0 and ins.mnemonic not in NON_WRITE:
            writers.append(rec)
        else:
            readers.append(rec)

    print('[+] 反汇编 %d 条指令' % n_ins)

    def dump(title, items):
        print('\n=== %s（%d 条）===' % (title, len(items)))
        for addr, by, mn, ops, base, idx in items[:args.limit]:
            print('  exe+%06X  %-24s %-8s %-46s [%s]'
                  % (addr, by, mn, ops, base))
        if len(items) > args.limit:
            print('  ...（还有 %d 条）' % (len(items) - args.limit))

    dump('写 player+0x%X' % off, writers)
    dump('读 player+0x%X' % off, readers)
    dump('取地址 lea player+0x%X（可能被间接写）' % off, leas)

    # 按基址寄存器汇总，便于判断哪个是玩家对象
    from collections import Counter
    print('\n=== 按基址寄存器汇总 ===')
    for tag, items in (('写', writers), ('读', readers), ('lea', leas)):
        c = Counter(r[4] for r in items)
        print('  %-4s %s' % (tag, ', '.join('%s:%d' % kv for kv in c.most_common()) or '无'))


if __name__ == '__main__':
    main()
