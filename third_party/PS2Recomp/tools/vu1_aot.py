#!/usr/bin/env python3
"""Ahead-of-time compiler for VU1 microprograms.

Finds the microcode embedded in a PS2 executable (VIF MPG chains) and writes C++ that does the same work as
Vu1FastEngine's interpreter. Every latency (Q, P, flags, interlocks) is resolved while generating: code is
specialised for each combination of basic block and pipeline state that can be reached.

usage: vu1_aot.py <elf> <output dir> [--entries file] [--files N]
"""
import hashlib, os, struct, sys
from collections import deque

LANES = 'xyzw'

def s32(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v

def bits(v, hi, lo): return (v >> lo) & ((1 << (hi - lo + 1)) - 1)

# ---- microcode discovery -------------------------------------------------------------------------------

def find_programs(blob):
    found = {}
    n, i = len(blob), 0
    word = lambda p: struct.unpack_from('<I', blob, p)[0]
    while i + 8 <= n:
        w = word(i)
        if (w >> 24) & 0x7F != 0x4A or w & 0xFFFF:
            i += 4
            continue
        code, p, count = b'', i, 0
        while p + 4 <= n:
            w = word(p)
            op = (w >> 24) & 0x7F
            if op == 0x4A and (w & 0xFFFF) * 8 == len(code):
                size = (((w >> 16) & 255) or 256) * 8
                if p + 4 + size > n: break
                code += blob[p + 4:p + 4 + size]
                p += 4 + size
                count += 1
                if len(code) >= 16384: break
            elif op == 0 and p - i < count * 2052 + count * 16 + 16:
                p += 4
            elif op != 0 and p % 16 == 0 and p - i <= len(code) + count * 64 + 64:
                p += 8
            else:
                break
        ends = any(struct.unpack_from('<I', code, k + 4)[0] & 0x40000000 for k in range(0, len(code), 8))
        if len(code) >= 64 and ends:
            found.setdefault(code[:16384], i)
            i = p
        else:
            i += 4
    return sorted(found, key=found.get)

# ---- instructions --------------------------------------------------------------------------------------

class Bad(Exception):
    pass

class Ins:
    __slots__ = ('up', 'lo', 'u', 'l', 'reads', 'vi_reads', 'alu', 'load_vi', 'kind', 'ibit', 'ebit', 'branch',
                 'up_reg', 'up_mask', 'lo_reg', 'lo_mask', 'uses_q', 'reads_flags', 'reads_clip', 'arith')

ARITH = ['Add', 'Sub', 'Madd', 'Msub', 'Max', 'Mini', 'Mul']
OTHER = {0x1C: ('Mul', 'Q'), 0x1E: ('Mul', 'I'), 0x20: ('Add', 'Q'), 0x21: ('Madd', 'Q'), 0x22: ('Add', 'I'),
         0x23: ('Madd', 'I'), 0x24: ('Sub', 'Q'), 0x25: ('Msub', 'Q'), 0x26: ('Sub', 'I'), 0x27: ('Msub', 'I'),
         0x28: ('Add', 'V'), 0x29: ('Madd', 'V'), 0x2A: ('Mul', 'V'), 0x2C: ('Sub', 'V'), 0x2D: ('Msub', 'V')}
VFONLY = {0x1D: ('Max', 'I'), 0x1F: ('Mini', 'I'), 0x2B: ('Max', 'V'), 0x2F: ('Mini', 'V')}

def lane_bit(c): return 8 >> (c & 3)

def decode(l, u):
    d = Ins()
    d.u, d.l = u, l
    d.reads, d.vi_reads = [], set()
    d.alu = d.load_vi = 0
    d.kind = d.branch = None
    d.up_reg = d.up_mask = d.lo_reg = d.lo_mask = 0
    d.uses_q = d.reads_flags = d.reads_clip = d.arith = False
    d.ibit, d.ebit = bool(u >> 31), bool(u >> 30 & 1)
    rd = lambda reg, mask: d.reads.append((reg, mask)) if reg and mask else None
    # upper
    op, dest, ft, fs, fd = u & 63, bits(u, 24, 21), bits(u, 20, 16), bits(u, 15, 11), bits(u, 10, 6)
    if op < 0x30:
        rd(fs, dest)
        if op < 0x1C:
            d.up = ('arith', ARITH[op >> 2], LANES[op & 3], False)
            rd(ft, lane_bit(op))
        elif op == 0x2E:
            d.up = ('opmsub',)
            rd(ft, 0xE)
        else:
            a = OTHER.get(op) or VFONLY.get(op)
            if not a: raise Bad('upper %08x' % u)
            d.up = ('arith', a[0], a[1], False)
            if a[1] == 'V': rd(ft, dest)
        d.up_reg, d.up_mask = fd, dest
    elif op < 0x3C:
        raise Bad('upper %08x' % u)
    else:
        sp = (u & 3) | ((u >> 4) & 0x7C)
        if sp in (0x2F, 0x30):
            d.up = None
        elif sp == 0x1F:
            d.up = ('clip',)
            rd(fs, 0xE); rd(ft, 1)
        elif 0x10 <= sp <= 0x17 or sp == 0x1D:
            d.up = ('abs',) if sp == 0x1D else (('itof', 'ftoi')[(sp - 0x10) >> 2], (0, 4, 12, 15)[sp & 3])
            rd(fs, dest)
            d.up_reg, d.up_mask = ft, dest
        else:
            rd(fs, dest)
            if sp < 0x10 or 0x18 <= sp <= 0x1B:
                d.up = ('arith', ARITH[sp >> 2], LANES[sp & 3], True)
                rd(ft, lane_bit(sp))
            elif sp == 0x2E:
                d.up = ('opmula',)
                rd(ft, 0xE)
            elif sp in OTHER:
                d.up = ('arith', OTHER[sp][0], OTHER[sp][1], True)
                if OTHER[sp][1] == 'V': rd(ft, dest)
            else:
                raise Bad('upper %08x' % u)
    if d.up:
        d.uses_q = d.up[0] == 'arith' and d.up[2] == 'Q'
        d.arith = d.up[0] in ('opmula', 'opmsub') or (d.up[0] == 'arith' and d.up[1] not in ('Max', 'Mini'))
    if d.up_reg == 0: d.up_mask = 0
    # lower
    d.lo = None
    if d.ibit or l in (0, 0x8000033C):
        return d
    vit, vis, vid = bits(l, 19, 16), bits(l, 14, 11), bits(l, 9, 6)
    vft, vfs, dest = bits(l, 20, 16), bits(l, 15, 11), bits(l, 24, 21)
    imm11 = s32(l, 11)
    imm15 = (l & 0x7FF) | ((l >> 10) & 0x7800)
    imm12 = ((l >> 10) & 0x800) | (l & 0x7FF)
    rv = lambda *regs: d.vi_reads.update(r for r in regs if r)
    def wv(reg):
        d.lo_reg, d.lo_mask = reg, dest if reg else 0
    op = l >> 25
    if op == 0x00: d.lo = ('lq', vis, imm11); rv(vis); wv(vft)
    elif op == 0x01: d.lo = ('sq', vit, imm11, vfs, dest); rv(vit); rd(vfs, dest)
    elif op == 0x04: d.lo = ('ilw', vit, vis, imm11, dest); rv(vis); d.load_vi = vit
    elif op == 0x05: d.lo = ('isw', vit, vis, imm11, dest); rv(vis, vit)
    elif op in (0x08, 0x09): d.lo = ('iaddi', vit, vis, imm15 if op == 8 else -imm15); d.alu = vit; rv(vis)
    elif op == 0x10: d.lo = ('fceq', l & 0xFFFFFF); d.reads_clip = True
    elif op == 0x11: d.lo = ('fcset', l & 0xFFFFFF)
    elif op == 0x12: d.lo = ('fcand', l & 0xFFFFFF); d.reads_clip = True
    elif op == 0x13: d.lo = ('fcor', l & 0xFFFFFF); d.reads_clip = True
    elif op == 0x1C: d.lo = ('fcget', vit); d.reads_clip = True
    elif op in (0x14, 0x16, 0x17): d.lo = ({0x14: 'fseq', 0x16: 'fsand', 0x17: 'fsor'}[op], vit, imm12); d.reads_flags = True
    elif op == 0x15: d.lo = ('fsset', imm12)
    elif op in (0x18, 0x1A, 0x1B): d.lo = ({0x18: 'fmeq', 0x1A: 'fmand', 0x1B: 'fmor'}[op], vit, vis); rv(vis); d.reads_flags = True
    elif op in (0x20, 0x21): d.branch = ('b', imm11, vit if op == 0x21 else None)
    elif op in (0x24, 0x25): d.branch = ('jr', vis, vit if op == 0x25 else None); rv(vis)
    elif op in (0x28, 0x29): d.branch = ('cmp', '==' if op == 0x28 else '!=', vis, vit, imm11); rv(vis, vit)
    elif op in (0x2C, 0x2D, 0x2E, 0x2F): d.branch = ('zero', {0x2C: '<', 0x2D: '>', 0x2E: '<=', 0x2F: '>='}[op], vis, imm11); rv(vis)
    elif op == 0x40:
        f = l & 63
        if f in (0x30, 0x31, 0x34, 0x35):
            d.lo = ('iop', {0x30: '+', 0x31: '-', 0x34: '&', 0x35: '|'}[f], vid, vis, vit); d.alu = vid; rv(vis, vit)
        elif f == 0x32: d.lo = ('iaddi', vit, vis, s32(l >> 6, 5)); d.alu = vit; rv(vis)
        elif f < 0x3C: raise Bad('lower %08x' % l)
        else:
            sp = (l & 3) | ((l >> 4) & 0x7C)
            fsf, ftf = bits(l, 22, 21), bits(l, 24, 23)
            if sp == 0x30: d.lo = ('move', vfs); rd(vfs, dest); wv(vft)
            elif sp == 0x31: d.lo = ('mr32', vfs); rd(vfs, 15); wv(vft)
            elif sp == 0x34: d.lo = ('lqi', vis); d.alu = vis; rv(vis); wv(vft)
            elif sp == 0x35: d.lo = ('sqi', vit, vfs, dest); d.alu = vit; rv(vit); rd(vfs, dest)
            elif sp == 0x36: d.lo = ('lqd', vis); d.alu = vis; rv(vis); wv(vft)
            elif sp == 0x37: d.lo = ('sqd', vit, vfs, dest); d.alu = vit; rv(vit); rd(vfs, dest)
            elif sp == 0x38: d.lo = ('div', vfs, fsf, vft, ftf); d.kind = 'fdiv'; rd(vfs, lane_bit(fsf)); rd(vft, lane_bit(ftf))
            elif sp == 0x39: d.lo = ('sqrt', vft, ftf); d.kind = 'fdiv'; rd(vft, lane_bit(ftf))
            elif sp == 0x3A: d.lo = ('rsqrt', vfs, fsf, vft, ftf); d.kind = 'fdiv'; rd(vfs, lane_bit(fsf)); rd(vft, lane_bit(ftf))
            elif sp == 0x3B: d.kind = 'waitq'
            elif sp == 0x3C: d.lo = ('mtir', vit, vfs, fsf); d.alu = vit; rd(vfs, lane_bit(fsf))
            elif sp == 0x3D: d.lo = ('mfir', vis); rv(vis); wv(vft)
            elif sp == 0x3E: d.lo = ('ilw', vit, vis, None, dest); rv(vis); d.load_vi = vit
            elif sp == 0x3F: d.lo = ('isw', vit, vis, None, dest); rv(vis, vit)
            elif sp == 0x40: d.lo = ('rnext',); wv(vft)
            elif sp == 0x41: d.lo = ('rget',); wv(vft)
            elif sp == 0x42: d.lo = ('rinit', vfs, fsf); rd(vfs, lane_bit(fsf))
            elif sp == 0x43: d.lo = ('rxor', vfs, fsf); rd(vfs, lane_bit(fsf))
            elif sp == 0x64: d.lo = ('mfp',); wv(vft)
            elif sp == 0x68: d.lo = ('xtop', vit)
            elif sp == 0x69: d.lo = ('xitop', vit)
            elif sp == 0x6C: d.lo = ('kick', vis); rv(vis)
            elif sp == 0x7B: d.kind = 'waitp'
            elif sp in EFU:
                lanes = EFU[sp][1] or lane_bit(fsf)
                d.lo = ('efu', sp, vfs, fsf, EFU[sp][0]); d.kind = 'efu'; rd(vfs, lanes)
            else: raise Bad('lower %08x' % l)
    else: raise Bad('lower %08x' % l)
    if d.up_reg and d.lo_reg == d.up_reg: d.lo_reg = d.lo_mask = 0
    return d

EFU = {0x70: (11, 14), 0x71: (18, 14), 0x72: (18, 14), 0x73: (24, 14), 0x74: (54, 12), 0x75: (54, 10), 0x76: (12, 15),
       0x78: (12, 0), 0x79: (18, 0), 0x7A: (12, 0), 0x7C: (29, 0), 0x7D: (54, 0), 0x7E: (44, 0)}

# ---- pipeline state ------------------------------------------------------------------------------------
# Times are relative to the current cycle; anything already visible is dropped, which makes states comparable.

class State:
    def __init__(self):
        self.vf = {}      # (reg, lane) -> cycles until readable
        self.vi = {}      # reg -> cycles until readable
        self.q = None     # cycles until the pending Q is visible
        self.p = ()       # same for up to two pending P values
        self.efu = 0
        self.clip = ()    # newest first: cycles until each queued value is visible
        self.flag = ()
        self.backup = 0   # VI register whose previous value a branch would still see
    def copy(self):
        o = State()
        o.vf, o.vi, o.q, o.p, o.efu, o.clip, o.flag, o.backup = dict(self.vf), dict(self.vi), self.q, self.p, self.efu, self.clip, self.flag, self.backup
        return o
    def key(self):
        return (tuple(sorted(self.vf.items())), tuple(sorted(self.vi.items())), self.q, self.p, self.efu, self.clip, self.flag, self.backup)

class Program:
    def __init__(self, code, name, entries):
        self.name, self.code = name, code
        self.count = len(code) // 8
        self.ins = []
        for k in range(self.count):
            l, u = struct.unpack_from('<II', code, k * 8)
            try: self.ins.append(decode(l, u))
            except Bad: self.ins.append(None)
        # An MSCNT continues after the pair that follows an E bit.
        self.entries = sorted({0} | {k + 2 for k, d in enumerate(self.ins) if d and d.ebit and k + 2 < self.count and self.ins[k + 2]} |
                              {e for e in entries if e < self.count and self.ins[e]})
        self.links = set()
        self.leaders = set(self.entries)
        for k, d in enumerate(self.ins):
            if d and d.branch:
                self.leaders.add(k + 2)
                if d.branch[0] != 'jr': self.leaders.add(self.target(k, d))
                if (d.branch[0] == 'b' or d.branch[0] == 'jr') and d.branch[2] is not None: self.links.add(k + 2)
        # An indirect jump goes to a constant the program loads into that register, or back to a caller.
        self.constants = {}
        for d in self.ins:
            if d and d.lo and d.lo[0] == 'iaddi' and d.lo[2] == 0 and 0 <= d.lo[3] < self.count and self.ins[d.lo[3]]:
                self.constants.setdefault(d.lo[1], set()).add(d.lo[3])
        for d in self.ins:
            if d and d.branch and d.branch[0] == 'jr': self.leaders |= self.constants.get(d.branch[1], set())
        self.reads_flags = any(d and d.reads_flags for d in self.ins)
        self.reads_status = any(d and d.lo and d.lo[0] in ('fseq', 'fsand', 'fsor') for d in self.ins)
        self.out = []
        self.labels = {}
        self.work = deque()

    def target(self, k, d): return (k + 1 + d.branch[1 if d.branch[0] == 'b' else -1]) % 2048

    # Drops latencies nobody can notice: registers that are not read before they are ready.
    def prune(self, pc, st):
        if st.vf or st.vi:
            horizon = max(list(st.vf.values()) + list(st.vi.values()))
            vf, vi = set(), set()
            stack, seen = [(pc, 0, None)], set()
            while stack:
                k, t, jump = stack.pop()
                if t >= horizon or (k, t, jump) in seen or not (0 <= k < self.count): continue
                seen.add((k, t, jump))
                d = self.ins[k]
                if not d: continue
                for reg, mask in d.reads:
                    for lane in range(4):
                        if mask & (8 >> lane) and st.vf.get((reg, lane), 0) > t: vf.add((reg, lane))
                for reg in d.vi_reads:
                    if st.vi.get(reg, 0) > t: vi.add(reg)
                if jump is not None:
                    stack.append((jump, t + 1, None))
                    if self.ins[k - 1].branch[0] == 'b': continue
                if d.branch:
                    if d.branch[0] == 'jr':
                        vf, vi = set(st.vf), set(st.vi)
                        break
                    stack.append((k + 1, t + 1, self.target(k, d)))
                else:
                    stack.append((k + 1, t + 1, None))
            st.vf = {r: t for r, t in st.vf.items() if r in vf}
            st.vi = {r: t for r, t in st.vi.items() if r in vi}
        if st.backup and pc < self.count and not (self.ins[pc] and self.ins[pc].branch and st.backup in self.ins[pc].vi_reads):
            st.backup = 0

    def label(self, pc, st):
        st = st.copy()
        if not (pc < self.count and self.ins[pc]): return None
        self.prune(pc, st)
        key = (pc, st.key())
        if key not in self.labels:
            self.labels[key] = 'L%x_%d' % (pc, sum(1 for k in self.labels if k[0] == pc))
            self.work.append((pc, st, self.labels[key]))
        return self.labels[key]

    def generate(self):
        entries = [(e, self.label(e, State())) for e in self.entries]
        while self.work:
            pc, st, name = self.work.popleft()
            self.block(pc, st, name)
            if len(self.labels) > 6000: raise Bad('%s: too many blocks' % self.name)
        used = '\n'.join(self.out)
        o = ['static bool %s(Vu1AotState &s, uint32_t entry)' % self.name, '{', '    VU1_AOT_ENTER;', '    switch (entry)', '    {']
        o += ['    case 0x%xu: goto %s;' % (e, l) for e, l in entries]
        o += ['    default: return false;', '    }']
        return '\n'.join(o) + '\n' + used + '\n}\n'

    # ---- one basic block
    def block(self, pc, st, name):
        e = Emitter(self, st)
        self.out.append('%s:;' % name)
        while True:
            d = self.ins[pc] if pc < self.count else None
            if d is None:
                e.leave(pc)
                break
            if d.ebit or d.branch:
                nxt = self.ins[pc + 1] if pc + 1 < self.count else None
                if nxt is None or nxt.branch or nxt.ebit:
                    e.leave(pc)
                    break
                e.pair(pc, d)
                e.pair(pc + 1, nxt)
                self.finish(pc, d, e)
                break
            e.pair(pc, d)
            pc += 1
            if pc in self.leaders:
                e.goto(pc)
                break
        self.out += ['    ' + x for x in e.lines]

    def finish(self, pc, d, e):
        after = pc + 2
        b = d.branch
        if d.ebit:
            if b is None: e.end('0x%xu' % (after * 8 % 16384))
            elif b[0] == 'jr': e.end('jump * 8u & 0x3FFFu')
            elif b[0] == 'b': e.end('0x%xu' % (self.target(pc, d) * 8))
            else: e.end('taken ? 0x%xu : 0x%xu' % (self.target(pc, d) * 8, after * 8 % 16384))
            return
        if b[0] == 'b':
            e.goto(self.target(pc, d), pc)
        elif b[0] == 'jr':
            e.out('switch (jump)')
            e.out('{')
            for link in sorted(self.links | set(self.entries) | self.constants.get(b[1], set())):
                l = self.label(link, e.st)
                if l: e.out('case 0x%xu: goto %s;' % (link, l))
            e.out('default: break;')
            e.out('}')
            e.leave(None)
        else:
            t = self.target(pc, d)
            l = self.label(t, e.st)
            if t <= pc: e.out('if (taken && --s.budget < 0) { VU1_AOT_LEAVE(0x%xu); }' % (t * 8))
            if l: e.out('if (taken) goto %s;' % l)
            else: e.out('if (taken) { VU1_AOT_LEAVE(0x%xu); }' % (t * 8))
            e.goto(after)

class Emitter:
    def __init__(self, prog, st):
        self.prog, self.st, self.lines = prog, st.copy(), []
        self.clean = {(0, k) for k in range(4)}

    def out(self, text): self.lines.append(text)

    def goto(self, pc, source=None):
        l = self.prog.label(pc, self.st)
        if source is not None and pc <= source: self.out('if (--s.budget < 0) { VU1_AOT_LEAVE(0x%xu); }' % (pc * 8))
        if l: self.out('goto %s;' % l)
        else: self.leave(pc)

    # Brings the queues to rest: the interpreter goes on from here, or the program is over.
    def drain(self):
        if self.st.q is not None: self.out('q = qn;')
        if len(self.st.p) == 2: self.out('p = pn1;')
        elif self.st.p: self.out('p = pn0;')
        if self.st.q is not None and self.prog.reads_status: self.out('st0 = (st0 & 0xFCFu) | qst | (qst << 6);')
    def leave(self, pc):
        self.drain()
        self.out('VU1_AOT_LEAVE(%s);' % ('jump * 8u & 0x3FFFu' if pc is None else '0x%xu' % (pc * 8 % 16384)))
    def end(self, pc):
        self.drain()
        self.out('VU1_AOT_END(%s);' % pc)

    # ---- time
    def advance(self, n):
        st = self.st
        if n <= 0: return
        st.vf = {k: t - n for k, t in st.vf.items() if t > n}
        st.vi = {k: t - n for k, t in st.vi.items() if t > n}
        if st.q is not None: st.q = max(0, st.q - n)
        st.p = tuple(max(0, t - n) for t in st.p)
        st.efu = max(0, st.efu - n)
        def flags(queue):
            out = []
            for t in queue:
                if t - n <= 0: break
                out.append(t - n)
            return tuple(out)
        st.clip, st.flag = flags(st.clip), flags(st.flag)
    def settle_q(self):
        if self.st.q is not None and self.st.q <= 0:
            self.out('q = qn;')
            self.st.q = None
            return True
        return False
    def settle_q_status(self):
        if self.settle_q() and self.prog.reads_status: self.out('st0 = (st0 & 0xFCFu) | qst | (qst << 6);')
    def settle_p(self):
        while self.st.p and self.st.p[0] <= 0:
            self.out('p = pn0;')
            if len(self.st.p) > 1: self.out('pn0 = pn1;')
            self.st.p = self.st.p[1:]

    # ---- values
    def vf(self, reg): return 'VF0' if reg == 0 else 'vf%d' % reg
    def vi(self, reg): return '0' if reg == 0 else 'vi%d' % reg
    def safe(self, reg, mask):
        return self.vf(reg) if all((reg, k) in self.clean for k in range(4) if mask & (8 >> k)) else 'huge(%s)' % self.vf(reg)
    def bcast(self, reg, lane):
        v = 'splat<%d>(%s)' % (lane, self.vf(reg))
        return v if (reg, lane) in self.clean else 'huge(%s)' % v
    def scalar(self, reg, lane): return 'operand<%d>(%s)' % (lane, self.vf(reg))
    def set_clean(self, reg, mask, clean):
        for k in range(4):
            if mask & (8 >> k):
                (self.clean.add if clean else self.clean.discard)((reg, k))
    def merge(self, old, new, mask):
        return new if mask == 15 else '_mm_blend_ps(%s, %s, %d)' % (old, new, sum(1 << k for k in range(4) if mask & (8 >> k)))
    def set_vi(self, reg, expr):
        if reg: self.out('vi%d = static_cast<int16_t>(%s);' % (reg, expr))
    def push_clip(self, expr):
        n = min(len(self.st.clip) + 1, 5)
        for k in range(n, 0, -1): self.out('cl%d = cl%d;' % (k, k - 1))
        self.out('cl0 = %s;' % expr)
        self.st.clip = ((4,) + self.st.clip)[:5]
    def push_flags(self, mac, status):
        n = min(len(self.st.flag) + 1, 5)
        for k in range(n, 0, -1): self.out('mc%d = mc%d;' % (k, k - 1) + (' st%d = st%d;' % (k, k - 1) if self.prog.reads_status else ''))
        if mac: self.out('mc0 = %s;' % mac)
        if self.prog.reads_status: self.out('st0 = %s;' % status)
        self.st.flag = ((4,) + self.st.flag)[:5]

    # ---- a pair
    def pair(self, pc, d):
        st = self.st
        wait = 0
        for reg, mask in d.reads:
            for lane in range(4):
                if mask & (8 >> lane): wait = max(wait, st.vf.get((reg, lane), 0))
        for reg in d.vi_reads: wait = max(wait, st.vi.get(reg, 0))
        self.advance(wait)
        if d.kind in ('fdiv', 'waitq') and st.q is not None:
            self.advance(st.q)
            self.settle_q_status()
        elif d.kind == 'efu':
            self.advance(st.efu)
            self.settle_p()
        elif d.kind == 'waitp':
            if st.p: self.advance(st.p[-1])
            self.settle_p()
        clean_up = self.upper(d)
        # The lower half reads what the registers held before the pair.
        lower = self.lower(pc, d)
        if d.ibit: self.out('fi = %s;' % self.floating(d.l))
        if d.lo_mask:
            value, clean = lower
            self.out('%s = %s;' % (self.vf(d.lo_reg), self.merge(self.vf(d.lo_reg), value, d.lo_mask)))
            for k in range(4):
                if d.lo_mask & (8 >> k):
                    (self.clean.add if clean(k) else self.clean.discard)((d.lo_reg, k))
                    st.vf[(d.lo_reg, k)] = 4
        if d.up_mask:
            self.out('%s = %s;' % (self.vf(d.up_reg), self.merge(self.vf(d.up_reg), 'up', d.up_mask)))
            self.set_clean(d.up_reg, d.up_mask, clean_up)
            for k in range(4):
                if d.up_mask & (8 >> k): st.vf[(d.up_reg, k)] = 4
        if d.load_vi: st.vi[d.load_vi] = 4
        st.backup = d.alu
        self.advance(1)

    def floating(self, word):
        if word & 0x7FFFFFFF > 0x7F7FFFFF: word = (word & 0x80000000) | 0x7F7FFFFF
        return 'fromBits(0x%08xu)' % word

    def upper(self, d):
        if not d.up: return True
        u = d.u
        dest, ft, fs = bits(u, 24, 21), bits(u, 20, 16), bits(u, 15, 11)
        kind = d.up[0]
        track = self.prog.reads_flags
        if kind == 'clip':
            self.push_clip('((cl0 << 6) | clipFlags(%s, %s)) & 0xFFFFFFu' % (self.vf(fs), self.vf(ft)))
            return True
        if kind == 'abs':
            self.out('up = magnitude(%s);' % self.safe(fs, dest))
            return True
        if kind == 'itof':
            self.out('up = itof<%d>(%s);' % (d.up[1], self.vf(fs)))
            return True
        if kind == 'ftoi':
            self.out('up = ftoi<%d>(%s);' % (d.up[1], self.safe(fs, dest)))
            return False
        if kind in ('opmula', 'opmsub'):
            self.out('raw = outer(%s, %s);' % (self.safe(fs, 14), self.safe(ft, 14)))
            if kind == 'opmsub': self.out('raw = _mm_blend_ps(_mm_sub_ps(acc, raw), _mm_setzero_ps(), 8);')
            to_acc = kind == 'opmula'
        else:
            _, arith, source, to_acc = d.up
            a = self.safe(fs, dest)
            if source == 'Q':
                self.settle_q()
                b = '_mm_set1_ps(q)'
            elif source == 'I': b = '_mm_set1_ps(fi)'
            elif source == 'V': b = self.safe(ft, dest)
            else: b = self.bcast(ft, LANES.index(source))
            if arith in ('Max', 'Mini'):
                self.out('up = _mm_%s_ps(%s, %s);' % ('max' if arith == 'Max' else 'min', a, b))
                return True
            self.out('raw = %s;' % {'Add': '_mm_add_ps(%s, %s)', 'Sub': '_mm_sub_ps(%s, %s)', 'Mul': '_mm_mul_ps(%s, %s)',
                                    'Madd': '_mm_add_ps(acc, _mm_mul_ps(%s, %s))', 'Msub': '_mm_sub_ps(acc, _mm_mul_ps(%s, %s))'}[arith] % (a, b))
        target = 'res' if to_acc else 'up'
        self.out('%s = huge(raw);' % target)
        if track:
            self.out('flags = macFlags(raw, %s, %d);' % (target, dest))
            self.push_flags('flags', '(st0 & 0xFF0u) | statusFlags(flags)')
        if to_acc: self.out('acc = %s;' % self.merge('acc', 'res', dest))
        return True

    def clip_visible(self): return 'cl%d' % len(self.st.clip)
    def flag_index(self): return len(self.st.flag)

    def lower(self, pc, d):
        st = self.st
        if d.branch:
            old = lambda r: ('bk' if r and r == st.backup else self.vi(r))
            b = d.branch
            if b[0] == 'jr': self.out('jump = static_cast<uint16_t>(%s) & 0x7FFu;' % old(b[1]))
            elif b[0] == 'cmp': self.out('taken = %s %s %s;' % (old(b[2]), b[1], old(b[3])))
            elif b[0] == 'zero': self.out('taken = %s %s 0;' % (old(b[2]), b[1]))
            if b[0] in ('b', 'jr') and b[2]: self.set_vi(b[2], '0x%x' % (pc + 2))
            return None
        if not d.lo: return None
        k, a = d.lo[0], d.lo[1:]
        V, X = self.vf, self.vi
        if d.alu: self.out('bk = vi%d;' % d.alu)
        never, always = (lambda lane: False), (lambda lane: True)
        same = lambda reg, shift=0: (lambda lane, c=set(self.clean): (reg, (lane + shift) & 3) in c)
        address = lambda base, off: 'at(%s%s)' % (X(base), ' + %d' % off if off else '')
        wrapped = lambda base: 'at(static_cast<uint16_t>(%s))' % X(base)
        store = lambda where, value, dest: 'storeQ<%d>(data + %s, %s);' % (sum(1 << i for i in range(4) if dest & (8 >> i)), where, value)
        if k == 'lq': return ('loadQ(data + %s)' % address(*a), never)
        if k == 'sq': self.out(store(address(a[0], a[1]), V(a[2]), a[3])); return None
        if k == 'lqi':
            self.out('load = loadQ(data + %s);' % wrapped(a[0]))
            self.set_vi(a[0], '%s + 1' % X(a[0]))
            return ('load', never)
        if k == 'lqd':
            self.set_vi(a[0], '%s - 1' % X(a[0]))
            self.out('load = loadQ(data + %s);' % wrapped(a[0]))
            return ('load', never)
        if k == 'sqi':
            self.out(store(wrapped(a[0]), V(a[1]), a[2]))
            self.set_vi(a[0], '%s + 1' % X(a[0]))
            return None
        if k == 'sqd':
            self.set_vi(a[0], '%s - 1' % X(a[0]))
            self.out(store(wrapped(a[0]), V(a[1]), a[2]))
            return None
        if k in ('ilw', 'isw'):
            reg, base, off, dest = a
            where = wrapped(base) if off is None else address(base, off)
            if k == 'ilw':
                lane = 0 if dest & 8 else 1 if dest & 4 else 2 if dest & 2 else 3
                self.set_vi(reg, 'loadHalf(data + %s + %d)' % (where, lane * 4))
            else:
                self.out(store(where, 'integers(static_cast<uint16_t>(%s))' % X(reg), dest))
            return None
        if k == 'iaddi': self.set_vi(a[0], '%s + %d' % (X(a[1]), a[2])); return None
        if k == 'iop': self.set_vi(a[1], '%s %s %s' % (X(a[2]), a[0], X(a[3]))); return None
        if k == 'mtir': self.set_vi(a[0], '_mm_extract_epi32(_mm_castps_si128(%s), %d)' % (V(a[1]), a[2])); return None
        if k == 'mfir': return ('integers(%s)' % X(a[0]), never)
        if k == 'fceq': self.set_vi(1, '%s == 0x%xu' % (self.clip_visible(), a[0])); return None
        if k == 'fcand': self.set_vi(1, '(%s & 0x%xu) != 0u' % (self.clip_visible(), a[0])); return None
        if k == 'fcor': self.set_vi(1, '(%s | 0x%xu) == 0xFFFFFFu' % (self.clip_visible(), a[0])); return None
        if k == 'fcget': self.set_vi(a[0], '%s & 0xFFFu' % self.clip_visible()); return None
        if k == 'fcset': self.push_clip('0x%xu' % a[0]); return None
        if k in ('fseq', 'fsand', 'fsor'):
            self.settle_q_status()
            v = '(st%d & 0xFFFu)' % self.flag_index()
            self.set_vi(a[0], {'fseq': '%s == 0x%xu', 'fsand': '%s & 0x%xu', 'fsor': '%s | 0x%xu'}[k] % (v, a[1]))
            return None
        if k == 'fsset':
            if self.prog.reads_flags: self.push_flags(None, '(st0 & 0x3Fu) | 0x%xu' % (a[0] & 0xFC0))
            return None
        if k in ('fmeq', 'fmand', 'fmor'):
            v = 'mc%d' % self.flag_index()
            o = 'static_cast<uint16_t>(%s)' % X(a[1])
            self.set_vi(a[0], {'fmeq': '(%s & 0xFFFFu) == %s', 'fmand': '%s & %s', 'fmor': '%s | %s'}[k] % (v, o))
            return None
        if k == 'move': return (V(a[0]), same(a[0]))
        if k == 'mr32': return ('_mm_shuffle_ps(%s, %s, _MM_SHUFFLE(0, 3, 2, 1))' % (V(a[0]), V(a[0])), same(a[0], 1))
        if k == 'mfp':
            self.settle_p()
            return ('_mm_set1_ps(p)', never)
        if k == 'rget': return ('integers(static_cast<int>(rnd))', always)
        if k == 'rnext':
            self.out('rnd = nextRandom(rnd);')
            return ('integers(static_cast<int>(rnd))', always)
        if k == 'rinit': self.out('rnd = 0x3F800000u | (laneBits<%d>(%s) & 0x7FFFFFu);' % (a[1], V(a[0]))); return None
        if k == 'rxor': self.out('rnd = 0x3F800000u | ((rnd ^ laneBits<%d>(%s)) & 0x7FFFFFu);' % (a[1], V(a[0]))); return None
        if k == 'xtop': self.set_vi(a[0], 's.top & 0x3FFu'); return None
        if k == 'xitop': self.set_vi(a[0], 's.itop & 0x3FFu'); return None
        if k == 'kick': self.out('s.kick(s.owner, static_cast<uint16_t>(%s));' % X(a[0])); return None
        if k in ('div', 'sqrt', 'rsqrt'):
            track = self.prog.reads_flags
            if k == 'sqrt': args = self.scalar(a[0], a[1])
            else: args = '%s, %s' % (self.scalar(a[0], a[1]), self.scalar(a[2], a[3]))
            self.out('qn = %s(%s%s);' % ({'div': 'vuDiv', 'sqrt': 'vuSqrt', 'rsqrt': 'vuRsqrt'}[k], args, ', qst'))
            st.q = 13 if k == 'rsqrt' else 7
            return None
        if k == 'efu':
            op, reg, fsf, latency = a
            self.settle_p()
            args = ', '.join(self.scalar(reg, i) for i in range(4)) if op <= 0x76 else self.scalar(reg, fsf)
            slot = min(len(st.p), 1)
            self.out('pn%d = efu%02X(%s);' % (slot, op, args))
            st.p = (st.p + (latency,)) if len(st.p) < 2 else (st.p[0], latency)
            st.efu = latency - 1
            return None
        raise Bad(k)

# ---- output --------------------------------------------------------------------------------------------

def main():
    args = sys.argv[1:]
    options = {}
    while len(args) >= 2 and args[-2].startswith('--'):
        options[args[-2]] = args[-1]
        args = args[:-2]
    elf, out = args
    entries = {int(x, 16) // 8 for x in open(options['--entries']).read().split()} if '--entries' in options else set()
    programs = find_programs(open(elf, 'rb').read())
    os.makedirs(out, exist_ok=True)
    files = int(options.get('--files', 16))
    bodies = [[] for _ in range(files)]
    weight = [0] * files
    table, total, blocks = [], 0, 0
    for i, code in enumerate(programs):
        prog = Program(code, 'vu1_%03d' % i, entries)
        text = prog.generate()
        where = weight.index(min(weight))
        weight[where] += len(text)
        words = ', '.join('0x%08xu' % w for w in struct.unpack('<%dI' % (len(code) // 4), code))
        bodies[where].append('static constexpr uint32_t code_%03d[] = {%s};\n%s' % (i, words, text) +
                             'extern const Vu1AotProgram kVu1Aot%03d = {code_%03d, %du, vu1_%03d};\n' % (i, i, len(code), i))
        table.append(i)
        total += prog.count
        blocks += len(prog.labels)
        if '--verbose' in options: print(prog.name, prog.count, len(prog.labels), 'flags' if prog.reads_flags else '', [hex(x * 8) for x in prog.entries])
    head = '// Generated by tools/vu1_aot.py. Do not edit.\n#include "runtime/vu1_aot.h"\n\n'
    def write(path, text):
        if not os.path.exists(path) or open(path).read() != text: open(path, 'w').write(text)
    for i, body in enumerate(bodies): write('%s/vu1_aot_%02d.cpp' % (out, i), head + '\n'.join(body))
    text = head + ''.join('extern const Vu1AotProgram kVu1Aot%03d;\n' % i for i in table)
    text += '\nstatic const Vu1AotProgram *const kPrograms[] = {%s};\n' % ', '.join('&kVu1Aot%03d' % i for i in table)
    text += '\nstatic const bool kRegistered = (registerVu1Aot(kPrograms, %du), true);\n' % len(table)
    text += 'bool vu1AotLinked() { return kRegistered; }\n'
    write('%s/vu1_aot_table.cpp' % out, text)
    print('%d programs, %d pairs, %d specialised blocks' % (len(programs), total, blocks))

if __name__ == '__main__':
    main()
