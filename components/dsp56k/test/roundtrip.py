#!/usr/bin/env python3
"""The decoder's fields against an independent assembler: random instruction
words through dsp56k_disassemble_words() (build/dsprun --dis-stdin), the text
back through a56 (Quinn C. Jensen's assembler, build/a56), the words compared.

a56's syntax differs from Motorola's in its forcing marks: '<<$' (I/O short)
and '>' (long) are dropped for it, so a56 picks the form itself. Where it
picks another legal encoding (a short immediate for a long one under $100,
the I/O short form for a long address >= $FFC0, ...), its words are
disassembled again and must give the same text: "other form". Words the
disassembler takes as invalid (DC) are counted, not assembled.

  roundtrip.py [count] [seed]
"""
import os
import random
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
A56 = os.path.join(HERE, 'build', 'a56')
RUN = os.path.join(HERE, 'build', 'dsprun')


def disassemble(pairs):
    inp = ''.join('%06X %06X\n' % p for p in pairs)
    r = subprocess.run([RUN, '--dis-stdin'], input=inp, capture_output=True, text=True)
    out = []
    for line in r.stdout.splitlines():
        n, text = line.split(' ', 1)
        out.append((int(n), text))
    return out


def to_a56(text):
    t = text.replace('<<$', '$').replace('#>$', '#$').replace('>$', '$')
    t = re.sub(r'^(\S+) ', r'\1\t', t)
    return t


def norm(text):
    return text.replace('<<$', '$').replace('#>$', '#$').replace('>$', '$')


def assemble(lines):
    """Each line at its own two-word slot: {index: [words]}, set of failed indexes"""
    with tempfile.TemporaryDirectory() as t:
        path = os.path.join(t, 'r.a56')
        with open(path, 'w') as f:
            for i, l in enumerate(lines):
                f.write('\torg\tp:$%X\n\t%s\n' % (0x1000 + 2 * i, l))
            f.write('\tend\n')
        r = subprocess.run([A56, path], cwd=t, capture_output=True, text=True, errors='replace')
        failed = set()
        for m in re.finditer(r'line (\d+): ', r.stdout + r.stderr):
            failed.add((int(m.group(1)) - 1) // 2)
        words = {}
        for line in open(os.path.join(t, 'a56.out')):
            p = line.split()
            if len(p) == 3 and p[0] == 'P':
                a = int(p[1], 16) - 0x1000
                words.setdefault(a // 2, {})[a % 2] = int(p[2], 16)
        return words, failed


def gen(rng, n):
    """Random words, weighted to the instruction space: half with bits 23-20
    0000 (the non-parallel instructions), half anything"""
    out = []
    for _ in range(n):
        if rng.random() < 0.5:
            w = rng.getrandbits(20)
        else:
            w = rng.getrandbits(24)
        out.append((w, rng.getrandbits(16)))
    return out


def main():
    count = int(sys.argv[1]) if len(sys.argv) > 1 else 20000
    rng = random.Random(int(sys.argv[2]) if len(sys.argv) > 2 else 56001)
    pairs = gen(rng, count)
    texts = disassemble(pairs)
    valid = [(p, t) for p, t in zip(pairs, texts) if not t[1].startswith('DC ')]
    lines = [to_a56(t[1]) for _, t in valid]
    words, failed = assemble(lines)
    exact = other = mismatch = a56err = 0
    shown = 0
    redo = []
    for i, ((w0, w1), (n, text)) in enumerate(valid):
        if i in failed:
            a56err += 1
            continue
        got = words.get(i, {})
        want = {0: w0} if n == 1 else {0: w0, 1: w1}
        if got == want:
            exact += 1
        else:
            redo.append((i, got, text, (w0, w1)))
    # a56 chose another encoding: the same text?
    if redo:
        again = disassemble([(g.get(0, 0), g.get(1, 0)) for _, g, _, _ in redo])
        for (i, got, text, ws), (n2, t2) in zip(redo, again):
            if norm(t2) == norm(text) and len(got) == n2:
                other += 1
            else:
                mismatch += 1
                if shown < 25:
                    shown += 1
                    print('MISMATCH %06X %06X: %-44s a56: %s -> %s' %
                          (ws[0], ws[1], text, ' '.join('%06X' % got[k] for k in sorted(got)), t2))
    invalid = len(pairs) - len(valid)
    print('roundtrip: %d words, %d invalid (DC), %d exact, %d other form, %d a56 syntax errors, %d mismatches'
          % (len(pairs), invalid, exact, other, a56err, mismatch))
    return 1 if mismatch else 0


if __name__ == '__main__':
    sys.exit(main())
