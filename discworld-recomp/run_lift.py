#!/usr/bin/env python3
"""Discworld Noir lift driver: work/<module>.functions.json -> src/recomp/gen/.

Drives pcrecomp's shared `tools/lift/generate.py` + `lift32`, the shape of
shogo-recomp's run_lift.py, once per module (TIN3_DXD.EXE and Borland's
CW3220.DLL). Each module lifts into its own directory, src/recomp/gen/<module>/.
The declarations and the dispatch table cover every module and are rebuilt from
work/<module>.entries.json on every run. The modules are rebased first
(tools/rebase.py), so every sub_XXXXXXXX is unique across them.

    py -3 run_lift.py                       # every module
    py -3 run_lift.py tin3_dxd.exe          # just this one
"""
import argparse
import glob
import json
import os
import re
import shutil
import sys
import time

_HERE = os.path.dirname(os.path.abspath(__file__))
# PCRECOMP picks another toolkit checkout, the same knob CMakeLists.txt has:
# the lifter and the runtime header must come from the same tree.
_TOOLS = os.path.join(os.environ.get('PCRECOMP', os.path.join(_HERE, '..', 'pcrecomp')), 'tools')
sys.path.insert(0, os.path.join(_TOOLS, 'lift'))
sys.path.insert(0, os.path.join(_TOOLS, 'pe'))
sys.path.insert(0, os.path.join(_HERE, 'tools'))

from capstone import Cs, CS_ARCH_X86, CS_MODE_32          # noqa: E402
from generate import (EXTENT_REACH, find_splits, true_extent,  # noqa: E402
                      linear_disassemble_function, lift_function_linear, write_chunk)
from lift32 import Lifter                                  # noqa: E402
from eh32 import resume_points                             # noqa: E402
import pefile                                              # noqa: E402
from pe_analyze import analyze_pe, build_iat_map           # noqa: E402
from rebase import MODULES                                 # noqa: E402

WORK = os.path.join(_HERE, 'work')

# Tinsel's process scheduler switches coroutine stacks with a setjmp/longjmp
# pair of its own (pc\winsched.c): 0x0041ABD8 saves ebx..ebp, the return
# address and esp into a process context, 0x0041ABF5 loads one and returns
# into it, on that process's 2 KB stack. The host writes both bodies
# (src/runtime/sched.c, on host fibers), so they are not lifted.
HOST_BODIES = {'tin3_dxd.exe': {0x0041ABD8, 0x0041ABF5}}
SCHED_SAVE = 0x0041ABD8

OUT = os.path.join(_HERE, 'src', 'recomp', 'gen')


REGS = ('eax', 'ebx', 'ecx', 'edx', 'esi', 'edi', 'ebp')


# The sprite blitter's RLE runs (hand-written assembly, 0x00415B74 and the
# clipped 0x00415BE4): a fill of n pixels is `jmp [n*4 + 0x47EFD8]` into an
# unrolled store sequence, which comes back with `jmp [0x473110]` (the run
# loop, 0x00415BD3 or 0x00415CFB). No bound before the jump, so the table is
# given here: entries 1..128. With the fill code inside the blitter's own body
# both jumps are local gotos. Without it each run was a host call that
# returned only at the end of the sprite: a full-screen RLE picture (the
# intro's zoom, about 35 s in) nested thousands deep and ran the host stack
# down into the game's DATA, over the front buffer pointer at 0x005BDAAC.
FILL_TABLES = {'tin3_dxd.exe': {0x00415BCC: (0x0047EFD8, 1, 128),
                                0x00415CF4: (0x0047EFD8, 1, 128),
                                0x00415D15: (0x0047EFD8, 1, 128)}}


# Code reached only through a register the code loads with its address: the
# BMV fill (0x0041723B) sets `mov ebp, 0x41725C` and its unrolled stores end
# with `jmp ebp`. Nothing calls or jumps there directly, so the catalog has no
# entry and the jump was an unresolved ITAIL that fell through: the fill's
# pops never ran and the next fill cleared memory up to the image's end
# (the first movie a read thread decodes). Lifted as aliases (not walls).
EXTRA_ENTRIES = {'tin3_dxd.exe': [0x0041725C]}


def register_jump_tables(md, code, cs, ce, read):
    """Borland's switch: `cmp r, N; ja default; mov r, [r*4 + T]; jmp r`, the
    table in DATA. pcrecomp follows `jmp [r*4 + T]` through its table, but not
    this two-instruction form, so each arm was catalogued as a function of its
    own and every `jmp` back to the loop head became a host call: Tinsel's
    bytecode interpreter (0x004579E4) recursed once per opcode it ran and
    overflowed its stack in under a minute. Returns {jmp address: [arms]}."""
    out = {}
    ins = list(md.disasm(code, cs))
    for k in range(3, len(ins)):
        j, m = ins[k], ins[k - 1]
        if j.mnemonic != 'jmp' or j.op_str not in REGS or m.mnemonic != 'mov':
            continue
        pre = '%s, dword ptr [' % j.op_str
        if not m.op_str.startswith(pre) or '*4 + 0x' not in m.op_str:
            continue
        idx = m.op_str[len(pre):].split('*')[0]
        table = int(m.op_str.rsplit('+ ', 1)[1].rstrip(']'), 16)
        # The bound: `cmp idx, N` before the ja, or a biased index,
        # `lea r, [idx - K]; cmp r, N` (the opcode interpreter's second level,
        # 0x004581AC): entries K..K+N of the table.
        n, bias = None, 0
        window = ins[max(0, k - 6):k - 1]
        for q, p in enumerate(window):
            if p.mnemonic != 'cmp' or ', 0x' not in p.op_str:
                continue
            reg = p.op_str.split(', ')[0]
            if reg == idx:
                n, bias = int(p.op_str.split(', ')[1], 16), 0
            for l in window[:q]:
                if l.mnemonic == 'lea' and l.op_str.startswith(reg + ', [' + idx + ' - 0x'):
                    n, bias = int(p.op_str.split(', ')[1], 16), int(l.op_str.split('- ')[1].rstrip(']'), 16)
        if n is None or n > 1024:
            continue
        table += 4 * bias
        raw = read(table, 4 * (n + 1))
        if not raw or len(raw) < 4 * (n + 1):
            continue
        arms = [int.from_bytes(raw[4 * i:4 * i + 4], 'little') for i in range(n + 1)]
        if all(cs <= a < ce for a in arms):
            out[j.address] = sorted(set(arms))
    return out


def lift_module(name, split):
    img = os.path.join(WORK, 'rebased', name)
    catalog = os.path.join(WORK, name + '.functions.json')
    if not os.path.exists(catalog):
        sys.exit('no catalog for %s -- run tools/catalog.py first (README, Step by step)' % name)
    info = analyze_pe(img)
    iat = build_iat_map(info)
    cs, ce = info.code_start, info.code_end
    print('[*] %s base=0x%08X code=0x%08X-0x%08X IAT=%d' % (name, info.image_base, cs, ce, len(iat)))

    byaddr = {f['address']: f for f in json.load(open(catalog))['functions'] if cs <= f['address'] < ce}
    seeds = os.path.join(WORK, name + '.seeds.json')
    want = set()
    if os.path.exists(seeds):
        want = {e['address'] for e in json.load(open(seeds)) if cs <= e['address'] < ce} - set(byaddr)
    for a in want:
        byaddr[a] = {'address': a, 'entry_kind': 'start'}
    for a in EXTRA_ENTRIES.get(name, ()):
        byaddr.setdefault(a, {'address': a, 'entry_kind': 'alias'})

    md = Cs(CS_ARCH_X86, CS_MODE_32)
    md.detail = True
    # Borland names its code section CODE, not .text: take the executable one.
    text = [s for s in info.sections if s.characteristics & 0x20000000][0]
    code = open(img, 'rb').read()[text.raw_offset:text.raw_offset + text.raw_size]
    # The whole image as mapped, for any MSVC EH tables (a catch has to resume
    # inside the lifted body, pcrecomp eh32); Borland's have none of those.
    mapped = pefile.PE(img).get_memory_mapped_image()
    base = info.image_base
    read = lambda va, n: mapped[va - base:va - base + n] if 0 <= va - base < len(mapped) else None  # noqa: E731
    # precise carry: adc/sbb take their carry from the flag state that set it
    # (64-bit adds and subtracts; ra2's run_lift.py has the history).
    lifter = Lifter(iat_map=iat, lifted=set(byaddr), precise_carry=True, precise_sbb=True)

    out = os.path.join(OUT, os.path.splitext(name)[0])
    shutil.rmtree(out, ignore_errors=True)             # a smaller lift must not leave stale chunks
    os.makedirs(out)
    starts = {a for a in byaddr if byaddr[a].get('entry_kind') != 'alias'}
    starts -= find_splits(md, code, cs, ce, starts)   # still dispatchable, just not a wall
    entries, chunk, idx, errors, dirty, ehs, unimpl = [], [], 0, 0, 0, 0, {}
    # Where a function resumes after its own catch blocks. Nothing branches
    # there (the catch funclet returns the address), so the catalog often
    # starts a function at it and the parent's body stops short: the resume
    # point is not a wall, and it is walked as a root of its parent's body.
    eh_at = {}
    for a in byaddr:
        r = resume_points(md, read, list(md.disasm(read(a, 64) or b'', a))[:12])
        if r:
            eh_at[a] = r
    starts -= set().union(*eh_at.values()) if eh_at else set()
    tables = register_jump_tables(md, code, cs, ce, read)
    for site, (table, first, last) in FILL_TABLES.get(name, {}).items():
        tables[site] = sorted({int.from_bytes(read(table + 4 * i, 4), 'little') for i in range(first, last + 1)})
    arms_all = set().union(*tables.values()) if tables else set()
    starts -= arms_all                                # inside a body, not walls
    print('    %d register jump tables, %d arms' % (len(tables), len(arms_all)), flush=True)

    # A direct branch or call to an address nothing catalogued is a tail call
    # or shared code the catalog missed; it has to be dispatchable, so each
    # round's outside targets are lifted in the next, until none are new.
    todo, added = sorted(byaddr), 0
    while todo:
        outside = set()
        for addr in todo:
            fname = 'sub_%08X' % addr
            seeds = set()
            while True:   # walk again with the arms of every table the body reaches
                reached, behind, called = set(), set(), set()
                end, clean = true_extent(md, code, cs, addr, min(addr + EXTENT_REACH, ce), starts,
                                         reached=reached, behind=behind, called=called, seeds=sorted(seeds))
                more = {a for site, arms in tables.items() if site in reached for a in arms} - seeds
                more = {a for a in more if addr < a < min(addr + EXTENT_REACH, ce)}
                if not more:
                    break
                seeds |= more
            for r in eh_at.get(addr, ()):  # noqa: E501
                if cs <= r < ce:
                    e2, _ = true_extent(md, code, cs, r, min(r + EXTENT_REACH, ce), starts,
                                        reached=reached, behind=behind, called=called)
                    end = max(end, e2)
            outside |= {t for t in behind if t not in reached} | called
            dirty += not clean
            try:
                lo = min(reached) if reached else addr
                insns, leaders = (linear_disassemble_function(md, code, cs, lo, end, reached=reached)
                                  if end > addr else ([], None))
                if leaders is not None:
                    leaders.add(addr)
                eh = list(eh_at.get(addr) or ())
                # A landing pad after each call to the scheduler's save: a
                # process resumes there (sched.c, through eh32's frames).
                eh += [i.address + i.size for i in insns
                       if i.mnemonic == 'call' and i.op_str == '0x%x' % SCHED_SAVE]
                eh = eh or None
                ehs += bool(eh)
                body = (lift_function_linear(lifter, fname, insns, leaders, addr, eh_resume=eh) if insns
                        else 'void %s(void) { }\n' % fname)
            except Exception as e:                  # noqa: BLE001 -- counted, not hidden
                body = '/* ERROR %s: %s */\nvoid %s(void) { }\n' % (fname, e, fname)
                errors += 1
            for m in re.findall(r'UNIMPLEMENTED: (\w+)', body):   # lifted as a no-op: says so
                unimpl[m] = unimpl.get(m, 0) + 1
            # The lifted call pushes a dummy return address, so the save is told
            # where its caller continues: the address its landing pad has.
            body = re.sub(r'(RECOMP_CALL\w*\(sub_%08X\b[^;]*;) /\* 0x([0-9A-F]{8}): call' % SCHED_SAVE,
                          lambda m: '{ extern uint32_t g_sched_resume; g_sched_resume = 0x%08Xu; } %s /* 0x%s: call'
                          % (int(m.group(2), 16) + 5, m.group(1), m.group(2)), body)
            if addr in HOST_BODIES.get(name, ()):
                body = '/* %s: written by the host (src/runtime) */\n' % fname
            chunk.append((body, addr, fname))
            entries.append(addr)
            if len(chunk) >= split:
                write_chunk(out, idx, chunk)
                idx, chunk = idx + 1, []
        todo = sorted(t for t in outside if cs <= t < ce and t not in byaddr)
        for t in todo:
            byaddr[t] = {'address': t}
        added += len(todo)
    if chunk:
        write_chunk(out, idx, chunk)
        idx += 1
    json.dump(sorted(entries), open(os.path.join(WORK, name + '.entries.json'), 'w'))
    print('    %s: lifted %d (+%d outside the catalog), errors %d, no terminator %d, %d catch, %d files'
          % (name, len(entries), added, errors, dirty, ehs, idx), flush=True)
    if unimpl:
        print('      unimplemented: ' + ' '.join('%s %d' % kv for kv in sorted(unimpl.items(), key=lambda kv: -kv[1])))
    return {'lifted': len(entries), 'added': added, 'errors': errors, 'no_terminator': dirty,
            'catch': ehs, 'files': idx, 'unimplemented': unimpl}


def write_tables(modules=None, suffix=''):
    """recomp_funcs.h over every module lifted so far (a union: declarations are
    harmless), and recomp_dispatch<SUFFIX>.c over `modules` (default: the
    client's MODULES). The suffix exists because a second target -- the
    dedicated server, whose ShogoSrv.exe sits at 0x00400000 like Client.exe --
    links its own dispatch over its own modules and would otherwise collide."""
    everything = set()
    for p in glob.glob(os.path.join(WORK, '*.entries.json')):
        everything.update(json.load(open(p)))
    everything = sorted(everything)
    put(os.path.join(OUT, 'recomp_funcs.h'),
        '/* AUTO-GENERATED by run_lift.py */\n#pragma once\n#include <stdint.h>\n\n'
        + ''.join('void sub_%08X(void);\n' % a for a in everything))
    entries = []
    for name in modules or MODULES:
        p = os.path.join(WORK, name + '.entries.json')
        if os.path.exists(p):
            entries += json.load(open(p))
    entries = sorted(set(entries))
    put(os.path.join(OUT, 'recomp_dispatch%s.c' % suffix),
        '/* AUTO-GENERATED by run_lift.py */\n#include "recomp_types.h"\n#include "recomp_funcs.h"\n\n'
        'const recomp_dispatch_entry_t recomp_dispatch_table[] = {\n'
        + ''.join('    { 0x%08Xu, sub_%08X },\n' % (a, a) for a in entries)
        + '};\nconst uint32_t recomp_dispatch_count = %d;\n' % len(entries))
    return len(entries)


def put(path, text):
    """Write only a change: every chunk includes recomp_funcs.h, so rewriting
    it unchanged would rebuild all ~120 files after lifting one module."""
    if not os.path.exists(path) or open(path, newline='').read() != text:
        with open(path, 'w', newline='\n') as f:
            f.write(text)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('modules', nargs='*', help='modules to lift (default: all in tools/rebase.py)')
    ap.add_argument('--split', type=int, default=400, help='functions per .c file')
    ap.add_argument('--dispatch-suffix', default='',
                    help="write recomp_dispatch<SUFFIX>.c over just these modules "
                         "(e.g. _server for the ShogoSrv.exe target)")
    args = ap.parse_args()
    t0 = time.time()
    stats_path = os.path.join(WORK, 'lift_stats.json')
    stats = json.load(open(stats_path)) if os.path.exists(stats_path) else {}
    os.makedirs(OUT, exist_ok=True)
    for name in args.modules or MODULES:
        stats[name] = lift_module(name, args.split)
    json.dump(stats, open(stats_path, 'w'), indent=1)
    # The dispatch covers every module (a relift of one must keep the others),
    # except for a suffixed table, which is over just the modules named.
    n = write_tables(args.modules if args.dispatch_suffix else None, args.dispatch_suffix)
    print('=' * 60)
    print('  %d functions in the dispatch table, lift errors %d, unimplemented instructions %d, %.0fs'
          % (n, sum(s['errors'] for s in stats.values()),
             sum(sum(s.get('unimplemented', {}).values()) for s in stats.values()), time.time() - t0))
    print('=' * 60)


if __name__ == '__main__':
    main()
