#!/usr/bin/env python3
"""Static equivalence oracle for `spu_lifter.py --local-branches`.

    spu_local_branches_oracle.py BASE.c NEW.c [--header BASE.h NEW.h]
    spu_local_branches_oracle.py --counts FILE.c [FILE.c ...]

BASE is the default lift of one SPU unit and NEW the lift of the same unit
with --local-branches. Both lifts must use the same --symbol-prefix. The
oracle reads the two texts and proves:

  1. both files carry the same set of guest PCs, each exactly once;
  2. each guest PC has the same statement text in the same order, except a
     direct cross-chunk transfer that became a `goto` to the same guest PC;
  3. each cross-chunk transfer of BASE has exactly one target in NEW that
     carries the same guest PC: the label it jumps to, or the entry function
     it still calls.

It also checks that every registered entry of NEW starts at its guest PC and
that the rest of the file (preamble, stubs, function table, registration) is
unchanged. The exit status is 0 for a pass, 1 for a failed check and 2 for a
file that the oracle cannot read.

A guest PC is the address of one guest instruction. The lifted text carries
it in the function name (first instruction), in the `loc_` labels, and in the
branch, call and return addresses of the statements. The oracle assigns the
PCs by order, 4 bytes per statement, and verifies them against each of these
addresses. A file that fails this verification is rejected.
"""
import argparse
import os
import re
import sys
from collections import Counter

LS_SIZE = 0x40000

FUNC = re.compile(r'^(?:__attribute__\(\(weak\)\) )?void (\w+)\(spu_context\* ctx\) \{$')
REGION_NOTE = re.compile(r'^/\* --local-branches region: (\d+) chunk\(s\), (\d+) guest instructions \*/$')
REGION = re.compile(r'^static void (\w+)\(spu_context\* ctx, unsigned entry\) \{$')
THUNK = re.compile(r'^    (\w+)\(ctx, (\d+)\);$')
STUB = re.compile(r'^    ctx->pc = 0x([0-9A-F]+)u; g_spu_trampoline_fn = spu_indirect_branch; return;$')
LABEL = re.compile(r'^\s*(loc_[0-9A-F]{8}):$')
LABEL_PC = re.compile(r'^\s*loc_([0-9A-F]{8}):$')
SWITCH = re.compile(r'^\s*switch \(entry\) \{$')
CASE = re.compile(r'^\s*case (\d+): goto (loc_[0-9A-F]{8});$')
TABLE_ENTRY = re.compile(r'^\s*\{ 0x([0-9A-F]+)u, (\w+), "\w+" \},$')
CHUNK_NAME = re.compile(r'spu_func_[0-9A-F]{8}$')
INDIRECT = re.compile(r'g_spu_trampoline_fn = spu_indirect_branch;')
CALL = re.compile(r'(\w+)\(ctx\); spu_drain_call\(ctx, 0x([0-9A-F]+)\)')
LINK = r'(?:(.+?) = spu_link\(0x([0-9A-F]+)\); )?'
TRAMP = re.compile(r'^' + LINK + r'\{ ctx->pc = 0x([0-9A-F]+); g_spu_trampoline_fn = (\w+); return; \}$')
CTRAMP = re.compile(r'^if \((.*)\) \{ ctx->pc = 0x([0-9A-F]+); g_spu_trampoline_fn = (\w+); return; \}$')
GOTO = re.compile(r'^' + LINK + r'(?:if \((.*)\) )?goto (loc_[0-9A-F]{8});$')
LGOTO = re.compile(r'^' + LINK + r'(?:if \((.*)\) )?\{ ctx->pc = 0x([0-9A-F]+); goto (loc_[0-9A-F]{8}); \}$')
LFALL = re.compile(r'^\{ ctx->pc = 0x([0-9A-F]+); \}$')
HALT_ASSERT = re.compile(r'HALT-ASSERT \w+ pc=0x([0-9A-F]+)')
HALT_IDIOM = ['/* infinite no-op self-loop (SPU halt idiom) -> abort */', 'spu_halt(ctx); return;']

# Statement kinds of a direct transfer between chunks. LOCAL are the three
# forms that stay inside the lifted function; a tramp, a ctramp and the
# fall-through of the base lift return to the host drain loop.
LOCAL = ('lgoto', 'clgoto', 'lfall')


class Rejected(Exception):
    """The file is not lifted text of the shape the oracle can read."""


class Stmt:
    """One statement line of a lifted function body."""

    def __init__(self, text):
        self.text = text
        self.labels = []
        self.pc = None
        self.kind = 'plain'
        self.target = None       # guest PC a transfer or call goes to
        self.fn = None           # entry function a trampoline or call names
        self.cond = None
        self.link = None         # guest PC of the link a statement writes

        if INDIRECT.search(text) and 'spu_drain_call' not in text:
            self.kind = 'indirect'
            return
        m = CALL.search(text)
        if m:
            self.fn, self.target = m.group(1), int(m.group(2), 16)    # callee, return PC
            self.kind = 'icall' if self.fn == 'spu_indirect_branch' else 'call'
            return
        m = TRAMP.match(text)
        if m:
            self.link = int(m.group(2), 16) if m.group(2) else None
            self.target, self.fn = int(m.group(3), 16), m.group(4)
            self.kind = 'tramp'
            return
        m = CTRAMP.match(text)
        if m:
            self.cond, self.target, self.fn = m.group(1), int(m.group(2), 16), m.group(3)
            self.kind = 'ctramp'
            return
        m = LGOTO.match(text)
        if m:
            self.link = int(m.group(2), 16) if m.group(2) else None
            self.cond, self.target = m.group(3), int(m.group(4), 16)
            if int(m.group(5)[4:], 16) != self.target:
                raise Rejected('goto label and pc differ: ' + text)
            self.kind = 'clgoto' if self.cond is not None else 'lgoto'
            return
        m = GOTO.match(text)
        if m:
            self.link = int(m.group(2), 16) if m.group(2) else None
            self.cond = m.group(3)
            self.kind = 'cgoto' if self.cond is not None else 'goto'
            self.target = int(m.group(4)[4:], 16)
            return
        m = LFALL.match(text)
        if m:
            self.kind, self.target = 'lfall', int(m.group(1), 16)
            return
        if 'SPU_RET' in text:
            self.kind = 'ret'
            return
        if re.search(r'\breturn;\s*\}?\s*$', text):
            self.kind = 'exit'


class Chunk:
    """The lifted statements of one guest address range [start, end)."""

    def __init__(self, start, container):
        self.start = start
        self.container = container      # name of the function or region holding it
        self.stmts = []                 # guest statements, in order
        self.fall = None                # synthetic fall-through statement, or None
        self.opaque = False             # True for the halt idiom: no guest PC in the text
        self.end = None                 # first address past the chunk


class Region:
    def __init__(self, name):
        self.name = name
        self.entries = []               # [(index, chunk start)] of the entry switch
        self.chunks = []                # Chunk list, address order


class Unit:
    """One lifted file."""

    def __init__(self, path):
        self.path = path
        self.chunks = {}                # start -> Chunk
        self.symbols = Counter()        # every defined entry function name
        self.stubs = 0                  # entry functions that only dispatch
        self.entry_of = {}              # entry function name -> guest PC it starts at
        self.regions = {}               # name -> Region
        self.table = []                 # [(addr, name)] of the function table
        self.other = []                 # every other non-blank line
        self.pc_index = {}              # guest PC -> Stmt


def read_block(lines, i):
    body = []
    while i < len(lines) and lines[i] != '}':
        body.append(lines[i])
        i += 1
    if i == len(lines):
        raise Rejected('a function body does not end with a line "}"')
    return body, i + 1


def parse_chunk(start, container, body, unit):
    """Read the body of one chunk. Its first line may be its own label."""
    chunk = Chunk(start, container)
    own = LABEL_PC.match(body[0]) if body else None
    rest = body[1:] if own and int(own.group(1), 16) == start else body
    if [l.strip() for l in rest] == HALT_IDIOM:
        chunk.opaque = True
        unit.chunks[start] = chunk
        return chunk
    pending = []
    for line in body:
        m = LABEL.match(line)
        if m:
            if pending:
                raise Rejected('two labels in a row before %s' % m.group(1))
            pending.append(m.group(1))
            continue
        st = Stmt(line.strip())
        st.labels = pending
        pending = []
        chunk.stmts.append(st)
    if pending or not chunk.stmts:
        raise Rejected('chunk 0x%X: no statement follows its last label' % start)
    last = chunk.stmts[-1]
    if last.kind in ('tramp', 'lfall') and last.link is None \
            and last.target == start + 4 * (len(chunk.stmts) - 1):
        # The lifter's fall-through tail call to the next chunk. It is not a
        # guest instruction: the address it names is past the end of the chunk.
        chunk.stmts.pop()
        chunk.fall = last
    chunk.end = start + 4 * len(chunk.stmts)
    for k, st in enumerate(chunk.stmts):
        st.pc = start + 4 * k
        for label in st.labels:
            if int(label[4:], 16) != st.pc:
                raise Rejected('label %s does not precede the statement at 0x%X' % (label, st.pc))
        if st.pc in unit.pc_index:
            raise Rejected('guest PC 0x%X is lifted twice' % st.pc)
        if st.link is not None and st.link != (st.pc + 4) % LS_SIZE:
            raise Rejected('statement at 0x%X links to 0x%X' % (st.pc, st.link))
        if st.kind == 'call' and st.target != (st.pc + 4) % LS_SIZE:
            raise Rejected('call at 0x%X returns to 0x%X' % (st.pc, st.target))
        m = HALT_ASSERT.search(st.text)
        if m and int(m.group(1), 16) != st.pc:
            raise Rejected('halt assert at 0x%X names pc 0x%s' % (st.pc, m.group(1)))
        if st.kind in ('goto', 'cgoto') and not start <= st.target < chunk.end:
            raise Rejected('goto to 0x%X leaves function 0x%X at 0x%X' % (st.target, start, st.pc))
        if st.kind in ('lgoto', 'clgoto') and st.target == start + 4 * k:
            raise Rejected('statement at 0x%X jumps to itself' % st.pc)
        unit.pc_index[st.pc] = st
    unit.chunks[start] = chunk
    return chunk


def parse_region(name, note, body, unit):
    """Read a region function: its comment counts NOTE, the entry switch,
    then its chunks. Each chunk starts at its own label."""
    region = Region(name)
    if not body or not SWITCH.match(body[0]):
        raise Rejected('region %s does not start with the entry switch' % name)
    k = 1
    while k < len(body) and body[k].strip() != '}':
        m = CASE.match(body[k])
        if not m:
            raise Rejected('region %s: unexpected switch line: %s' % (name, body[k].strip()))
        region.entries.append((int(m.group(1)), int(m.group(2)[4:], 16)))
        k += 1
    starts = [t for _, t in region.entries]
    if [e[0] for e in region.entries] != list(range(len(starts))) or starts != sorted(set(starts)):
        raise Rejected('region %s: entries are not 0..n-1 in address order' % name)
    # Each chunk starts at its own label. That label ends the previous chunk.
    bounds = []
    for i, line in enumerate(body[k + 1:]):
        m = LABEL_PC.match(line)
        if m and int(m.group(1), 16) in starts:
            bounds.append((int(m.group(1), 16), i))
    if [b[0] for b in bounds] != starts:
        raise Rejected('region %s: the labels of its chunks are missing or out of order' % name)
    for j, (start, i) in enumerate(bounds):
        stop = bounds[j + 1][1] if j + 1 < len(bounds) else len(body) - k - 1
        region.chunks.append(parse_chunk(start, name, body[k + 1 + i:k + 1 + stop], unit))
    held = (len(region.chunks), sum(len(c.stmts) for c in region.chunks))
    if note != held:
        raise Rejected('region %s: its comment says %d chunk(s) and %d guest instructions, '
                       'the text holds %d and %d' % ((name,) + note + held))
    unit.regions[name] = region
    return region


def parse(path):
    with open(path, encoding='utf-8', errors='replace') as f:
        text = f.read().replace('\r\n', '\n')
    if 'spu_trace_pc(' in text:
        raise Rejected('%s: --trace output is not supported' % path)
    lines = text.split('\n')
    unit = Unit(path)
    thunks = {}                # thunk name -> (region name, index)
    note = None                # (chunk count, instruction count) of the next region
    i = 0
    while i < len(lines):
        line = lines[i]
        m = FUNC.match(line)
        if m:
            name = m.group(1)
            body, i = read_block(lines, i + 1)
            unit.symbols[name] += 1
            one = body[0] if len(body) == 1 else ''
            m = STUB.match(one)
            if m:
                unit.stubs += 1
                unit.entry_of[name] = int(m.group(1), 16)
                continue
            m = THUNK.match(one)
            if m:
                thunks[name] = (m.group(1), int(m.group(2)))
                continue
            if not CHUNK_NAME.search(name):
                raise Rejected('%s: unexpected function %s' % (path, name))
            start = int(name[-8:], 16)
            if start in unit.chunks:
                raise Rejected('%s: chunk 0x%X is lifted twice' % (path, start))
            parse_chunk(start, name, body, unit)
            continue
        m = REGION_NOTE.match(line)
        if m:
            if note is not None:
                raise Rejected('%s: two region comment lines in a row' % path)
            note = (int(m.group(1)), int(m.group(2)))
            i += 1
            continue
        m = REGION.match(line)
        if m:
            if note is None:
                raise Rejected('%s: region %s has no comment line' % (path, m.group(1)))
            body, i = read_block(lines, i + 1)
            parse_region(m.group(1), note, body, unit)
            note = None
            continue
        if note is not None:
            raise Rejected('%s: a region comment line is not followed by its region' % path)
        tm = TABLE_ENTRY.match(line)
        if tm:
            unit.table.append((int(tm.group(1), 16), tm.group(2)))
        if line.strip():
            unit.other.append(line.rstrip())
        i += 1
    if note is not None:
        raise Rejected('%s: a region comment line is not followed by its region' % path)
    for name, (region_name, index) in thunks.items():
        # A thunk enters the chunk named by its own name.
        if not CHUNK_NAME.search(name):
            raise Rejected('%s: thunk %s has no chunk address' % (path, name))
        start = int(name[-8:], 16)
        region = unit.regions.get(region_name)
        if region is None or index >= len(region.entries) or region.entries[index][1] != start:
            raise Rejected('%s: thunk %s does not enter its own chunk' % (path, name))
        unit.entry_of[name] = start
    for start, chunk in unit.chunks.items():
        if chunk.container not in unit.regions:
            unit.entry_of[chunk.container] = start
    return unit


def localized(base, new):
    """True when NEW is the `goto` form of the direct transfer BASE."""
    return (base.kind in ('tramp', 'ctramp') and new.kind in ('lgoto', 'clgoto')
            and base.target == new.target and base.cond == new.cond and base.link == new.link)


def resolves(unit, target, fn, fail, label):
    """True when FN is one entry of UNIT that starts at guest PC TARGET."""
    if unit.symbols[fn] == 1 and unit.entry_of.get(fn) == target:
        return True
    fail('%s: transfer to 0x%X names %s: defined %d times, starts at 0x%X'
         % (label, target, fn, unit.symbols[fn], unit.entry_of.get(fn, -1)))
    return False


def lands(unit, start, target, fail):
    """True when chunk TARGET of UNIT has its own label and shares the
    function of chunk START, so a `goto` from START reaches guest PC TARGET."""
    chunk, home = unit.chunks.get(target), unit.chunks.get(start)
    if chunk is None or home is None or chunk.container != home.container:
        fail('NEW: transfer 0x%X -> 0x%X is a goto into another function' % (start, target))
        return False
    if chunk.opaque or 'loc_%08X' % target not in chunk.stmts[0].labels:
        fail('NEW: chunk 0x%X has no label loc_%08X' % (target, target))
        return False
    return True


def compare(base, new, headers):
    """Return (problems, stats, header state). No problem is a pass."""
    problems = []
    stats = Counter()

    def fail(text):
        problems.append(text)

    if base.table != new.table:
        fail('function table differs')
    if base.other != new.other:
        fail('text outside the lifted functions differs')

    # 1. The same guest PCs, each once, in the same chunks.
    gone = sorted(set(base.pc_index) - set(new.pc_index))
    added = sorted(set(new.pc_index) - set(base.pc_index))
    if gone or added:
        fail('guest PCs differ: %d missing (first 0x%X), %d added (first 0x%X)'
             % (len(gone), gone[0] if gone else 0, len(added), added[0] if added else 0))
    stats['pcs'] = len(base.pc_index)
    if set(base.chunks) != set(new.chunks):
        fail('chunk starts differ')
    for start, chunk in base.chunks.items():
        other = new.chunks.get(start)
        if other is None:
            continue
        if chunk.opaque != other.opaque:
            fail('halt idiom of chunk 0x%X differs' % start)
        elif not chunk.opaque and chunk.end != other.end:
            fail('chunk 0x%X ends at 0x%X in BASE and 0x%X in NEW' % (start, chunk.end, other.end))

    # 2. The same statement text for each guest PC, in the same order.
    for pc in sorted(set(base.pc_index) & set(new.pc_index)):
        b, n = base.pc_index[pc], new.pc_index[pc]
        if b.text == n.text:
            stats['statements_identical'] += 1
        elif localized(b, n):
            stats['transfers_localized'] += 1
        else:
            fail('statement at 0x%X differs:\n    BASE %s\n    NEW  %s' % (pc, b.text, n.text))

    # 3. One target per cross-chunk transfer of BASE, on the same guest PC.
    # The target is the entry function the transfer still names, or the label
    # of the chunk it jumps to. A transfer with another text is reported by
    # check 2.
    for start, chunk in base.chunks.items():
        other = new.chunks.get(start)
        if other is None or chunk.opaque:
            continue
        if (chunk.fall is None) != (other.fall is None):
            fail('fall-through of chunk 0x%X exists in one file only' % start)
        transfers = [st for st in chunk.stmts if st.kind in ('tramp', 'ctramp')]
        if chunk.fall is not None and other.fall is not None:
            transfers.append(chunk.fall)
        for b in transfers:
            n = other.fall if b is chunk.fall else new.pc_index.get(b.pc)
            if n is None:
                continue        # check 1 reports the missing statement
            if b.text == n.text:
                if resolves(new, b.target, b.fn, fail, 'NEW'):
                    stats['transfers_kept'] += 1
            elif n.kind in ('lgoto', 'clgoto', 'lfall') and n.target == b.target:
                if lands(new, start, b.target, fail):
                    stats['transfers_local'] += 1

    # Every registered entry starts at its guest PC and is defined once.
    for label, unit in (('BASE', base), ('NEW', new)):
        for addr, name in unit.table:
            if unit.symbols[name] != 1:
                fail('%s: entry %s is defined %d times' % (label, name, unit.symbols[name]))
            if unit.entry_of.get(name) != addr:
                fail('%s: entry %s starts at 0x%X, the table says 0x%X'
                     % (label, name, unit.entry_of.get(name, -1), addr))

    header = 'absent'
    if headers is None:
        headers = [os.path.join(os.path.dirname(os.path.abspath(p)), 'spu_recomp.h')
                   for p in (base.path, new.path)]
    present = [os.path.exists(p) for p in headers]
    if all(present):
        with open(headers[0], 'rb') as f:
            first = f.read()
        with open(headers[1], 'rb') as f:
            second = f.read()
        header = 'equal' if first == second else 'different'
        if first != second:
            fail('header differs: %s %s' % tuple(headers))
    elif any(present):
        header = 'present for one file only'
        fail(header)
    return problems, stats, header


def site_counts(unit):
    """Count the transfer sites of one lifted file."""
    c = Counter()
    c['chunks'] = len(unit.chunks)
    c['insns'] = sum(len(ch.stmts) for ch in unit.chunks.values())
    c['regions'] = len(unit.regions)
    c['chunks_in_regions'] = sum(len(r.chunks) for r in unit.regions.values())
    for r in unit.regions.values():
        c['max_region_insns'] = max(c['max_region_insns'],
                                    sum(len(ch.stmts) for ch in r.chunks))
    edges = set()
    for start, chunk in unit.chunks.items():
        if chunk.opaque:
            continue
        c['max_chunk_insns'] = max(c['max_chunk_insns'], len(chunk.stmts))
        if any(st.labels for st in chunk.stmts):
            c['chunks_with_label'] += 1
        for st in chunk.stmts:
            if st.kind in ('goto', 'cgoto'):
                c['goto_in_chunk'] += 1
            elif st.kind in ('tramp', 'ctramp', 'lgoto', 'clgoto'):
                count_transfer(c, start, chunk, st)
                if st.kind in LOCAL:
                    edges.add((start, st.target))
            elif st.kind in ('call', 'icall', 'ret', 'exit', 'indirect'):
                c[st.kind] += 1
        if chunk.fall is not None:
            count_transfer(c, start, chunk, chunk.fall, fall=True)
            if chunk.fall.kind == 'lfall':
                edges.add((start, chunk.fall.target))
    c['stubs'] = unit.stubs
    c['drain_sites'] = sum(c[k] for k in ('hop_next', 'hop_other', 'indirect', 'fall_hop'))
    c['local_sites'] = sum(c[k] for k in ('local_next', 'local_other', 'fall_local'))
    c['insns_between_drains'] = longest_path(unit, edges)[0]
    c['chunks_reached_from_local_cycle'] = longest_path(unit, edges)[1]
    return c


def count_transfer(c, start, chunk, st, fall=False):
    """Count one cross-chunk transfer: a drain hop or a local jump."""
    if fall:
        c['fall_local' if st.kind == 'lfall' else 'fall_hop'] += 1
        return
    local = st.kind in LOCAL
    where = 'next' if st.target == chunk.end else 'other'
    c['%s_%s' % ('local' if local else 'hop', where)] += 1
    if st.target < start:
        c['%s_backward' % ('local' if local else 'hop')] += 1


def longest_path(unit, edges):
    """Return the longest run of guest instructions that crosses only local
    transfers, and the number of chunks that a local-transfer cycle reaches.
    A local transfer never passes the drain loop."""
    def weight(start):
        return len(unit.chunks[start].stmts)

    best = {s: weight(s) for s in unit.chunks}
    followers = {s: [] for s in unit.chunks}
    incoming = Counter()
    for s, t in sorted(edges):
        followers[s].append(t)
        incoming[t] += 1
    ready = [s for s in sorted(unit.chunks) if not incoming[s]]
    done = 0
    while ready:
        s = ready.pop()
        done += 1
        for t in followers[s]:
            best[t] = max(best[t], best[s] + weight(t))
            incoming[t] -= 1
            if not incoming[t]:
                ready.append(t)
    return max(best.values()), len(unit.chunks) - done


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('files', nargs='+')
    ap.add_argument('--header', nargs=2, metavar=('BASE.h', 'NEW.h'))
    ap.add_argument('--counts', action='store_true',
                    help='print the site counts of each file and exit')
    args = ap.parse_args()
    try:
        if args.counts:
            units = [parse(p) for p in args.files]
            table = [site_counts(u) for u in units]
            names = []
            for p in args.files:
                name = os.path.basename(os.path.dirname(os.path.abspath(p))) or os.path.basename(p)
                names.append(name + ('' if names.count(name) == 0 else '#%d' % (names.count(name) + 1)))
            width = max([len(k) for t in table for k in t] + [len(n) for n in names] + [24])
            print('%-*s  %s' % (width, 'metric', '  '.join('%*s' % (width, n) for n in names)))
            for key in sorted(set(k for t in table for k in t)):
                print('%-*s  %s' % (width, key, '  '.join('%*d' % (width, t[key]) for t in table)))
            return 0
        if len(args.files) != 2:
            ap.error('give BASE.c and NEW.c')
        base, new = parse(args.files[0]), parse(args.files[1])
        problems, stats, header = compare(base, new, args.header)
    except Rejected as e:
        print('REJECTED ' + str(e))
        return 2
    print('guest PCs %d; statement text identical %d, localized %d; '
          'cross-chunk transfers kept %d, localized %d; header %s'
          % (stats['pcs'], stats['statements_identical'], stats['transfers_localized'],
             stats['transfers_kept'], stats['transfers_local'], header))
    for text in problems:
        print('FAIL ' + text)
    print('PASS' if not problems else 'FAIL: %d problem(s)' % len(problems))
    return 0 if not problems else 1


if __name__ == '__main__':
    sys.exit(main())
