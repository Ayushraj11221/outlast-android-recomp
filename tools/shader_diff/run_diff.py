#!/usr/bin/env python3
"""Differential test: SM3->SPIR-V translator (run on a Vulkan ICD) vs. an independent Python
reference interpreter of ps_3_0 semantics.  usage: run_diff.py <harness> <shader dir> [nvec]
Run with VK_ICD_FILENAMES pointing at SwiftShader."""
import struct, subprocess, sys, os, tempfile, glob
import numpy as np

f32 = np.float32
COORD_LOG = []
np.seterr(all='ignore')

def io_location(usage, index):
    if usage == 5: return index if index < 8 else 7
    if usage == 10: return 8 + (index if index < 2 else 1)
    return {11: 10, 3: 11, 6: 12, 7: 13, 4: 14}.get(usage, 15)

def rtype(t): return ((t >> 28) & 7) | ((t >> 8) & 0x18)

class Skip(Exception): pass

def sampler_color(s): return np.array([0.20 + 0.05 * s, 0.50, 0.30 + 0.03 * s, 0.70], f32)

def parse(path):
    d = open(path, 'rb').read()
    w = list(struct.unpack('<%dI' % (len(d) // 4), d))
    assert (w[0] >> 16) == 0xFFFF, 'not ps'
    ins = []
    i = 1
    while i < len(w):
        t = w[i]
        op = t & 0xFFFF
        if op == 0xFFFF: break
        if op == 0xFFFE:
            i += 1 + ((t >> 16) & 0x7FFF); continue
        ln = (t >> 24) & 15
        ins.append((op, t, w[i + 1:i + 1 + ln]))
        i += 1 + ln
    return ins

def run(ins, vec, samplers_swz_seen):
    f = vec['f'].copy(); bconst = vec['b']; iconst = vec['i']; inp = vec['in']
    defs = {}; defb = {}; defi = {}
    vreg = {}
    cube_samplers = set()
    r = {}; p0 = np.zeros(4, bool)
    outs = {}; written = {}
    # prepass
    for op, t, o in ins:
        if op == 81: defs[o[0] & 0x7FF] = np.array(struct.unpack('<4f', struct.pack('<4I', *o[1:5])), f32)
        elif op == 47: defb[o[0] & 0x7FF] = bool(o[1])
        elif op == 48: defi[o[0] & 0x7FF] = np.array([struct.unpack('<i', struct.pack('<I', x))[0] for x in o[1:5]], f32)
        elif op == 31:
            ty = rtype(o[1])
            if ty == 10 and ((o[0] >> 27) & 15) == 3: cube_samplers.add(o[1] & 0x7FF)
            if ty == 1:
                vreg[o[1] & 0x7FF] = inp[io_location(o[0] & 0x1F, (o[0] >> 16) & 0xF)].copy()
            elif ty == 17: raise Skip('misc reg')
    def getr(n): return r.setdefault(n, np.zeros(4, f32))
    def readraw(ty, n, tok):
        if ty == 0: return getr(n).copy()
        if ty == 1: return vreg.get(n, np.zeros(4, f32)).copy()
        if ty == 2: return defs[n].copy() if n in defs else f[n].astype(f32).copy()
        if ty == 7: return defi[n].copy() if n in defi else iconst[n].astype(f32).copy()
        raise Skip('src type %d' % ty)
    def mod(v, m):
        if m == 0: return v
        if m == 1: return -v
        if m == 2: return v - f32(0.5)
        if m == 3: return -(v - f32(0.5))
        if m == 4: return (v - f32(0.5)) * f32(2)
        if m == 5: return -((v - f32(0.5)) * f32(2))
        if m == 6: return f32(1) - v
        if m == 7: return v * f32(2)
        if m == 8: return -(v * f32(2))
        if m == 9: return v / v[2]
        if m == 10: return v / v[3]
        if m == 11: return np.abs(v)
        if m == 12: return -np.abs(v)
        raise Skip('srcmod %d' % m)
    def src(tok):
        v = readraw(rtype(tok), tok & 0x7FF, tok)
        if (tok >> 13) & 1: raise Skip('relative')
        sw = (tok >> 16) & 0xFF
        v = np.array([v[(sw >> (2 * k)) & 3] for k in range(4)], f32)
        return mod(v, (tok >> 24) & 15)
    def cmpf(c, a, b):
        return {1: a > b, 2: a == b, 3: a >= b, 4: a < b, 5: a != b, 6: a <= b}[c]
    def write(dtok, val, pred):
        ty = rtype(dtok); n = dtok & 0x7FF; mask = (dtok >> 16) & 15
        rm = (dtok >> 20) & 15; sh = (dtok >> 24) & 15
        val = np.array(val, f32)
        if sh:
            s = sh - 16 if sh > 7 else sh
            val = val * f32(2.0 ** s)
        if rm & 1: val = np.clip(val, 0, 1)
        if ty == 0: cur = getr(n)
        elif ty == 8: cur = outs.setdefault(n, np.zeros(4, f32))
        elif ty == 9: cur = outs.setdefault('z', np.zeros(4, f32))
        else: raise Skip('dst type %d' % ty)
        for k in range(4):
            if mask & (1 << k):
                if pred is not None and not pred[k]: continue
                cur[k] = val[k]
                if ty == 8: written.setdefault(n, set()).add(k)
    # structured control flow via a skip-stack
    stack = []  # entries: [active_before, cond, in_else]
    active = True
    killed = False
    for op, t, o in ins:
        if op in (81, 47, 48, 31, 0): continue
        if op == 40:
            tok = o[0]; ty = rtype(tok); n = tok & 0x7FF
            if ty == 14: c = defb[n] if n in defb else bool(bconst[n][0])
            elif ty == 19: c = bool(p0[(tok >> 16) & 3])
            else: raise Skip('if reg')
            if ((tok >> 24) & 15) == 13: c = not c
            stack.append([active, c]); active = active and c; continue
        if op == 41:
            a = src(o[0])[0]; b = src(o[1])[0]
            c = bool(cmpf((t >> 16) & 7, a, b))
            stack.append([active, c]); active = active and c; continue
        if op == 42:
            e = stack[-1]; active = e[0] and not e[1]; continue
        if op == 43:
            e = stack.pop(); active = e[0]; continue
        if not active: continue
        pred = None
        ops = list(o)
        if t & 0x10000000:
            ptok = ops.pop()
            pv = p0.copy()
            sw = (ptok >> 16) & 0xFF
            pv = np.array([pv[(sw >> (2 * k)) & 3] for k in range(4)])
            if ((ptok >> 24) & 15) == 13: pv = ~pv
            pred = pv
        if op == 65:
            v = readraw(rtype(ops[0]), ops[0] & 0x7FF, ops[0])  # texkill operand is a dst-style token (no swizzle)
            if np.any(v[:3] < 0): killed = True; break
            continue
        if op == 28: break
        d = ops[0]; s = [ops[k] for k in range(1, len(ops))]
        if op in (66, 95):
            coord = src(s[0]); stok = s[1]
            COORD_LOG.append((op, stok & 0x7FF, coord.copy()))
            if ((stok >> 16) & 0xFF) != 0xE4: samplers_swz_seen.add(1)
            sn = stok & 0x7FF
            if sn in cube_samplers: write(d, sampler_color(sn), pred); continue
            cc = coord.copy()
            if op == 66 and ((t >> 16) & 1): cc = cc / cc[3]   # texldp
            write(d, np.array([min(max(cc[0], 0), 1), min(max(cc[1], 0), 1), 0.1 * sn, 1.0], f32), pred); continue
        if op == 94:
            a = src(s[0]); b = src(s[1])
            res = cmpf((t >> 16) & 7, a, b)
            mask = (d >> 16) & 15
            for k in range(4):
                if mask & (1 << k): p0[k] = res[k]
            continue
        A = lambda k: src(s[k])
        if op == 1: v = A(0)
        elif op == 2: v = A(0) + A(1)
        elif op == 3: v = A(0) - A(1)
        elif op == 4: v = A(0) * A(1) + A(2)
        elif op == 5: v = A(0) * A(1)
        elif op == 6: v = np.full(4, f32(1) / A(0)[0], f32)
        elif op == 7: v = np.full(4, f32(1) / np.sqrt(np.abs(A(0)[0])), f32)
        elif op == 8:
            a = A(0); b = A(1); v = np.full(4, np.dot(a[:3], b[:3]), f32)
        elif op == 9:
            a = A(0); b = A(1); v = np.full(4, np.dot(a, b), f32)
        elif op == 10: v = np.minimum(A(0), A(1))
        elif op == 11: v = np.maximum(A(0), A(1))
        elif op == 12: v = (A(0) < A(1)).astype(f32)
        elif op == 13: v = (A(0) >= A(1)).astype(f32)
        elif op == 14: v = np.full(4, np.exp2(A(0)[0]), f32)
        elif op == 15: v = np.full(4, np.log2(np.abs(A(0)[0])), f32)
        elif op == 18:
            a = A(0); b = A(1); c = A(2); v = a * (b - c) + c
        elif op == 19: a = A(0); v = a - np.floor(a)
        elif op == 32: v = np.full(4, np.power(np.abs(A(0)[0]), A(1)[0]), f32)
        elif op == 35: v = np.abs(A(0))
        elif op == 36:
            a = A(0); l2 = max(float(np.dot(a[:3], a[:3])), 1e-30)
            v = a * f32(1.0 / np.sqrt(l2))
        elif op == 37:
            a = A(0)[0]; v = np.array([np.cos(a), np.sin(a), 0, 0], f32)
        elif op == 88: v = np.where(A(0) >= 0, A(1), A(2)).astype(f32)
        elif op == 90:
            a = A(0); b = A(1); c = A(2); v = np.full(4, a[0] * b[0] + a[1] * b[1] + c[0], f32)
        else:
            raise Skip('op %d' % op)
        write(d, v, pred)
    if killed: return None, None
    return outs, written

def main():
    harness, shdir = sys.argv[1], sys.argv[2]
    nvec = int(sys.argv[3]) if len(sys.argv) > 3 else 6
    rng = np.random.default_rng(1234)
    tot = {'ok': 0, 'bad': 0, 'skip': 0, 'tfail': 0}
    bad_list = []
    for path in sorted(glob.glob(os.path.join(shdir, 'ps_*.bin'))):
        name = os.path.basename(path)
        try: ins = parse(path)
        except Exception as e:
            tot['skip'] += 1; continue
        vecs = []
        buf = bytearray()
        for v in range(nvec):
            lo, hi = (-2, 2) if v < nvec // 2 else (0, 1)
            fc = rng.uniform(lo, hi, (256, 4)).astype(f32)
            bc = rng.integers(0, 2, (16, 4)).astype(np.uint32)
            ic = rng.integers(0, 4, (16, 4)).astype(np.int32)
            inn = rng.uniform(lo, hi, (16, 4)).astype(f32)
            vecs.append({'f': fc, 'b': bc, 'i': ic, 'in': inn})
            buf += fc.tobytes() + bc.tobytes() + ic.tobytes() + inn.tobytes()
        with tempfile.TemporaryDirectory() as td:
            vp = os.path.join(td, 'v.bin'); op_ = os.path.join(td, 'o.txt')
            open(vp, 'wb').write(buf)
            res = subprocess.run([harness, path, vp, str(nvec), op_], capture_output=True, text=True, timeout=300)
            if res.returncode == 5: tot['skip'] += 1; continue
            if res.returncode != 0:
                tot['tfail'] += 1; print(name, 'HARNESS', res.returncode, res.stdout.strip()[:200], res.stderr.strip()[:200]); continue
            gpu = [np.array(l.split(), f32).reshape(4, 4) for l in open(op_)]
        sw = set()
        shader_bad = []
        skipped = False
        for vi, vec in enumerate(vecs):
            try: outs, written = run(ins, vec, sw)
            except Skip as e:
                skipped = str(e); break
            g = gpu[vi]
            if outs is None:
                if not np.all(g == -777): shader_bad.append((vi, 'ref killed, gpu drew'))
                continue
            if np.all(g == -777):
                shader_bad.append((vi, 'gpu killed, ref drew')); continue
            for n, comps in written.items():
                for k in comps:
                    a = outs[n][k]; b = g[n][k]
                    if not np.isfinite(a) or not np.isfinite(b): continue
                    if abs(a - b) > 2e-2 + 2e-3 * abs(a):
                        shader_bad.append((vi, 'oC%d.%s ref=%.6g gpu=%.6g' % (n, 'xyzw'[k], a, b)))
        if skipped:
            tot['skip'] += 1; print(name, 'SKIP', skipped); continue
        if shader_bad:
            tot['bad'] += 1; print(name, 'MISMATCH', shader_bad[:4], ('(sampler swizzle used)' if sw else ''))
        else:
            tot['ok'] += 1
            if sw: print(name, 'ok but sampler swizzle used')
    print(tot)

if __name__ == "__main__":
    main()
