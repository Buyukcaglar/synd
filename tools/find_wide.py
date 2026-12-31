"""Find, in every recompiled game program, the functions and variables the widescreen mission view needs
(src/game/wide.c), by matching the code of SYNDICAT/MAIN.EXE, where they were found by hand.

    python tools/find_wide.py          prints the table for src/game/wide.c and the --hook options

A function is matched by its instructions with every address replaced by a placeholder; a variable is the
address at the same place in the matched function.
"""
import difflib
import glob
import os
import re

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MODULES = ['syn_main', 'syn_smain', 'syn_gmain', 'ar_main', 'ar_smain', 'ar_gmain']
PAT = re.compile(r'/\* ([0-9a-f]{6}): (.*) \*/')
ADDR = re.compile(r'0x[0-9a-f]{6}\b')

# name -> function in syn_main
FUNCS = {'update': 0x40d2c0, 'cells': 0x40df10, 'sprites': 0x40d450, 'jump': 0x40e300, 'row': 0x438842,
         'dirty': 0x40d180, 'blit': 0x43f96c, 'labels': 0x40dcb0, 'finish': 0x401ea0, 'pointer': 0x43165e,
         'ptrpos': 0x431323}
# name -> (function it is read from, address in syn_main)
VARS = {'cam_x': ('jump', 0x470000), 'cam_y': ('jump', 0x470002), 'ring_x': ('jump', 0x450ab8),
        'ring_y': ('jump', 0x450ab4), 'buffer': ('blit', 0x445368), 'cache': ('blit', 0x445370),
        'min_x': ('jump', 0x48be32), 'min_y': ('jump', 0x48be34), 'max_x': ('jump', 0x48be36),
        'max_y': ('jump', 0x48be38), 'grid': ('sprites', 0x47010e),
        'mouse_x': ('ptrpos', 0x445390), 'mouse_y': ('ptrpos', 0x445392), 'shape': ('pointer', 0x445324),
        'ptr_x': ('pointer', 0x44505c), 'ptr_y': ('pointer', 0x445060),
        'rows': ('sprites', 0x44a8bc)}


def load(mod):
    """entry -> list of instructions"""
    funcs, cur = {}, None
    for f in sorted(glob.glob(os.path.join(ROOT, 'gen', mod, mod + '_[0-9]*.c'))):
        for line in open(f):
            if line.startswith('void %s_' % mod):
                cur = funcs.setdefault(int(line[len(mod) + 6:len(mod) + 12], 16), [])
            m = PAT.search(line)
            if m and cur is not None:
                cur.append(m.group(2))
    return funcs


def shape(ins):
    return tuple(ADDR.sub('A', i) for i in ins)


def main():
    ref = load('syn_main')
    rows, notes = {}, []
    for mod in MODULES:
        funcs = load(mod)
        by_shape = {}
        for a, ins in funcs.items():
            by_shape.setdefault(shape(ins), []).append(a)
        row = {}
        for name, a in FUNCS.items():
            hit = by_shape.get(shape(ref[a]), [])
            if not hit:
                # changed code (American Revolt): the most similar function, when it is clearly the one
                want = shape(ref[a])
                near = sorted(((difflib.SequenceMatcher(None, want, s, autojunk=False).ratio(), v[0])
                               for s, v in by_shape.items() if abs(len(s) - len(want)) < len(want) // 2),
                              reverse=True)[:2]
                if near and near[0][0] > 0.6 and (len(near) < 2 or near[1][0] < near[0][0] - 0.3):
                    notes.append('%s: %s is %06x by likeness %.2f (next %.2f)'
                                 % (mod, name, near[0][1], near[0][0], near[1][0] if len(near) > 1 else 0))
                    hit = [near[0][1]]
            if len(hit) != 1:
                raise SystemExit('%s: %s matched %d functions' % (mod, name, len(hit)))
            row[name] = hit[0]
        for name, (fn, a) in VARS.items():
            want = '0x%06x' % a
            found = set()
            for i, ins in enumerate(ref[FUNCS[fn]]):
                for k, tok in enumerate(ADDR.findall(ins)):
                    if tok == want:
                        found.add(int(ADDR.findall(funcs[row[fn]][i])[k], 16))
            if len(found) != 1:
                raise SystemExit('%s: %s found %d times' % (mod, name, len(found)))
            row[name] = found.pop()
        rows[mod] = row
    for mod in MODULES:
        r = rows[mod]
        print('    {&%s_module, %s,\n     %s},' % (
            mod, ', '.join('%s_%06x' % (mod, r[n]) for n in ('cells', 'sprites', 'row', 'dirty', 'labels', 'pointer')),
            ', '.join('0x%06xu' % r[n] for n in VARS)))
    print()
    for n in notes:
        print(n)
    for mod in MODULES:
        print('%-10s --hook %06x=1,%06x=2,%06x=3,%06x=4' % (mod, rows[mod]['update'], rows[mod]['cells'],
                                                           rows[mod]['labels'], rows[mod]['finish']))


if __name__ == '__main__':
    main()
