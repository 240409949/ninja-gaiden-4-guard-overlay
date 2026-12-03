#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""xref.py — 静态交叉引用索引（只读 .org，零风险）

对 .text 做一次线性反汇编（skipdata），把所有 rip 相对引用建成索引并缓存。
之后查询任意 RVA 被谁引用、任意偏移 [reg+off] 被谁访问，都是毫秒级。

用法:
  python xref.py --build                      # 建立索引（约 1 分钟，只需一次）
  python xref.py --to 0x2156B08               # 谁引用了这个 RVA（字符串/常量）
  python xref.py --to 0x2156B08 --code 20     # 并反汇编命中点前 20 字节
  python xref.py --field 0x6C6C               # 谁访问 [reg+0x6C6C]
  python xref.py --field 0x6C6C --base rbx     # 只 [rbx+0x6C6C]
  python xref.py --write 0x6C6C               # 只看"写"该字段的指令
"""
import io
import os
import sys
import pickle
import struct
import argparse
import collections

try:
    from capstone import Cs, CS_ARCH_X86, CS_MODE_64
    from capstone.x86 import X86_OP_MEM, X86_REG_RIP
except ImportError:
    print('[!] pip install capstone')
    sys.exit(1)

# ---- 游戏可执行文件路径解析（不含任何硬编码本机路径） ----
def pe_path(cli=None):
    """优先级：--exe 参数 > 环境变量 NG4_EXE > tools/game_path.txt"""
    p = cli or os.environ.get('NG4_EXE')
    if not p:
        for cand in (os.path.join(os.path.dirname(os.path.abspath(__file__)), 'game_path.txt'),):
            if os.path.isfile(cand):
                try:
                    v = io.open(cand, encoding='utf-8').read().strip()
                except Exception:
                    v = ''
                if v:
                    p = v
                    break
    if not p or not os.path.isfile(p):
        sys.exit('[!] 找不到游戏可执行文件。\n'
                 '    请任选一种方式指定：\n'
                 '      1) 命令行加 --exe "D:\\...\\NINJAGAIDEN4-Steam.exe"\n'
                 '      2) 设置环境变量 NG4_EXE\n'
                 '      3) 在 tools/game_path.txt 里写一行完整路径')
    return p

ORG = None
HERE = os.path.dirname(os.path.abspath(__file__))
IDX = os.path.join(HERE, 'xref.pkl')

if hasattr(sys.stdout, 'reconfigure'):
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')


class PE:
    def __init__(self, path):
        with open(path, 'rb') as f:
            self.d = f.read()
        d = self.d
        e = self.u32(0x3C)
        coff = e + 4
        nsec = self.u16(coff + 2)
        size_opt = self.u16(coff + 16)
        opt = coff + 20
        magic = self.u16(opt)
        self.image_base = self.u64(opt + 24) if magic == 0x20B else self.u32(opt + 28)
        sec = opt + size_opt
        self.sections = []
        for i in range(nsec):
            b = sec + i * 40
            name = d[b:b + 8].rstrip(b'\0').decode('ascii', 'replace')
            vsize = self.u32(b + 8)
            va = self.u32(b + 12)
            rawsize = self.u32(b + 16)
            rawptr = self.u32(b + 20)
            self.sections.append((name, va, vsize, rawptr, rawsize))

    def u16(self, o):
        return struct.unpack_from('<H', self.d, o)[0]

    def u32(self, o):
        return struct.unpack_from('<I', self.d, o)[0]

    def u64(self, o):
        return struct.unpack_from('<Q', self.d, o)[0]

    def rva2off(self, rva):
        for name, va, vsize, rawptr, rawsize in self.sections:
            if va <= rva < va + max(vsize, rawsize):
                delta = rva - va
                return rawptr + delta if delta < rawsize else None
        return None

    def read(self, rva, n):
        o = self.rva2off(rva)
        if o is None or o + n > len(self.d):
            return None
        return self.d[o:o + n]

    def text(self):
        for name, va, vsize, rawptr, rawsize in self.sections:
            if name == '.text':
                return va, min(vsize, rawsize)
        raise ValueError('no .text')

    def f32(self, rva):
        b = self.read(rva, 4)
        return None if b is None else struct.unpack('<f', b)[0]


def build(pe):
    tva, tsize = pe.text()
    code = pe.read(tva, tsize)
    md = Cs(CS_ARCH_X86, CS_MODE_64)
    md.detail = True
    md.skipdata = True
    to_map = collections.defaultdict(list)      # 目标RVA -> [(ins_rva, mn, ops)]
    field_map = collections.defaultdict(list)   # 偏移 -> [(ins_rva, mn, ops, base)]
    n = 0
    for ins in md.disasm(code, tva):
        n += 1
        if ins.id == 0 or ins.mnemonic.startswith('.'):
            continue          # skipdata 伪指令
        try:
            operands = ins.operands
        except Exception:
            continue
        for op in operands:
            if op.type != X86_OP_MEM:
                continue
            m = op.mem
            if m.base == X86_REG_RIP:
                tgt = ins.address + ins.size + m.disp
                to_map[tgt].append((ins.address, ins.mnemonic, ins.op_str))
            elif m.disp and abs(m.disp) < 0x400000:
                base = ins.reg_name(m.base) if m.base else ''
                field_map[m.disp].append((ins.address, ins.mnemonic, ins.op_str, base))
    print('[+] 反汇编 %d 条指令，rip 目标 %d 个，偏移 %d 个'
          % (n, len(to_map), len(field_map)))
    with open(IDX, 'wb') as f:
        pickle.dump({'to': dict(to_map), 'field': dict(field_map)}, f)
    print('[+] 索引 -> %s' % IDX)


def load():
    if not os.path.exists(IDX):
        build(PE(args.exe or pe_path()))
    with open(IDX, 'rb') as f:
        return pickle.load(f)


def show(pe, rva, code_bytes=0):
    b = pe.read(rva, max(code_bytes, 8))
    print('  0x%06X: %s' % (rva, b[:code_bytes or 8].hex(' ')))


def find_callers(pe, target, limit=200):
    """扫 .text 里的 E8/E9 rel32，找调用/跳转到 target 的位置。
    找到后反汇编校验，排除把数据当指令的误报。"""
    tva, tsize = pe.text()
    code = pe.read(tva, tsize)
    md = Cs(CS_ARCH_X86, CS_MODE_64)
    out = []
    for i in range(len(code) - 5):
        if code[i] not in (0xE8, 0xE9):
            continue
        disp = struct.unpack_from('<i', code, i + 1)[0]
        site = tva + i
        if site + 5 + disp != target:
            continue
        # 校验：从该位置反汇编必须是 call/jmp
        try:
            ins = next(md.disasm(code[i:i + 8], site))
        except StopIteration:
            continue
        if ins.mnemonic not in ('call', 'jmp'):
            continue
        out.append((site, ins.mnemonic))
        if len(out) >= limit:
            break
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--exe', default=None, help='游戏可执行文件路径')
    ap.add_argument('--build', action='store_true')
    ap.add_argument('--to', help='查询谁 rip 引用该 RVA')
    ap.add_argument('--callers', help='查询谁 call/jmp 到该 RVA')
    ap.add_argument('--field', help='查询谁访问 [reg+off]')
    ap.add_argument('--base', help='配合 --field')
    ap.add_argument('--write', action='store_true', help='只显示可能写该字段的指令')
    ap.add_argument('--code', type=int, default=0, help='反汇编命中点前 N 字节')
    ap.add_argument('--limit', type=int, default=300)
    args = ap.parse_args()

    pe = PE(args.exe or pe_path())
    if args.build:
        build(pe)
        return
    idx = load()

    if args.to:
        tgt = int(args.to, 16)
        hits = idx['to'].get(tgt, [])
        print('=== 引用 0x%X 的指令: %d 条 ===' % (tgt, len(hits)))
        for r, mn, ops in hits[:args.limit]:
            print('  exe+0x%06X  %-10s %s' % (r, mn, ops))
            if args.code:
                show(pe, r - args.code, args.code + 8)
        return

    if args.callers:
        tgt = int(args.callers, 16)
        hits = find_callers(pe, tgt)
        print('=== call/jmp 到 0x%X 的位置: %d 条 ===' % (tgt, len(hits)))
        for site, mn in hits[:args.limit]:
            print('  exe+0x%06X  %s 0x%X' % (site, mn, tgt))
            if args.code:
                show(pe, site - args.code, args.code + 8)
        return

    if args.field:
        off = int(args.field, 16)
        hits = idx['field'].get(off, [])
        if args.base:
            hits = [h for h in hits if h[3] == args.base]
        if args.write:
            # 目的操作数是 [reg+off] 的，mnemonic 以 v/mov/add/sub/inc/dec/or/and 开头且第一个操作数是内存
            def is_write(h):
                mn, ops = h[1], h[2]
                first = ops.split(',')[0].strip()
                return first.startswith('[') and not mn.startswith('cmp') \
                    and not mn.startswith('test') and mn != 'push'
            hits = [h for h in hits if is_write(h)]
        print('=== 访问 [reg+0x%X] 的指令: %d 条%s%s ==='
              % (off, len(hits), '' if not args.base else ' (base=%s)' % args.base,
                 ' [只写]' if args.write else ''))
        bymn = collections.Counter(h[1] for h in hits)
        print('  指令分布: %s' % dict(bymn.most_common(12)))
        for h in hits[:args.limit]:
            print('  exe+0x%06X  %-10s %s' % (h[0], h[1], h[2]))
        return

    ap.print_help()


if __name__ == '__main__':
    main()
