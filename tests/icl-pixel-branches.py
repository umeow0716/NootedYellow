#!/usr/bin/env python3
"""Check the production pixel-branch rewrite, including fused partner semantics."""
import itertools
import pathlib
import re
import subprocess
import tempfile

source = (pathlib.Path(__file__).resolve().parents[1] / 'tools/iclmtl/ny_g11to12.cpp').read_text()
def function(signature):
    start = source.index(signature)
    brace = source.index('{', start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == '{') - (source[end] == '}')
        end += 1
    return source[start:end]

harness = '\n'.join(['#include <string>', '#include <vector>', '#include <regex>',
                     '#include <map>', '#include <sstream>', '#include <iostream>']) + '\n'
for signature in ['std::string trimRight(', 'std::string stripComment(', 'static std::string fuseSafePixelBranches(']:
    harness += function(signature) + '\n'
harness += 'int main(){std::ostringstream s;s<<std::cin.rdbuf();std::cout<<fuseSafePixelBranches(s.str());}\n'

# An independent, scalar-per-thread interpreter for the selection fixtures.
# SIMT runs two partners together; W ignores the current selection mask.
def execute(text, inputs):
    lines = [x.split('//')[0].strip() for x in text.splitlines() if x.strip()]
    labels = {line[:-1]: i for i, line in enumerate(lines) if line.endswith(':')}
    regs = [dict(r2=value, r4=7) for value in inputs]
    flags = [False] * len(inputs)
    mask = [True] * len(inputs)
    stack, pc, steps = [], 0, 0
    while pc < len(lines):
        steps += 1
        assert steps < 200
        line = lines[pc]
        pc += 1
        if line.endswith(':') or not line:
            continue
        pred = re.match(r'^\(([^)]*)\)\s+', line)
        qualifier = pred[1] if pred else ''
        if pred:
            line = line[pred.end():]
        op = line.split()[0]
        invert = '~' in qualifier
        decisions = [f != invert for f in flags]
        if op == 'jmpi':
            assert len(inputs) == 1
            if qualifier == 'W' or decisions[0]:
                pc = labels[line.split()[1]]
        elif op == 'if':
            stack.append((mask[:], decisions))
            mask = [m and d for m, d in zip(mask, decisions)]
        elif op == 'else':
            parent, decisions = stack[-1]
            mask = [m and not d for m, d in zip(parent, decisions)]
        elif op == 'endif':
            mask = stack.pop()[0]
        elif op == 'cmp':
            for t in range(len(inputs)):
                if qualifier == 'W' or mask[t]:
                    flags[t] = regs[t]['r2'] == 0
        elif op == 'mov':
            match = re.search(r'\b(r\d+)\.0<1>:d\s+(\d+):d', line)
            assert match, line
            for t in range(len(inputs)):
                if qualifier == 'W' or mask[t]:
                    regs[t][match[1]] = int(match[2])
        else:
            raise AssertionError(line)
    assert not stack
    return [r['r4'] for r in regs]

with tempfile.TemporaryDirectory(prefix='ny-pixel-branches-') as tmp:
    cpp, exe = pathlib.Path(tmp)/'test.cpp', pathlib.Path(tmp)/'test'
    cpp.write_text(harness)
    subprocess.run(['c++', '-std=c++17', '-O1', '-g', '-fsanitize=address,undefined',
                    '-fno-omit-frame-pointer', str(cpp), '-o', str(exe)], check=True)
    def rewrite(text):
        return subprocess.check_output([str(exe)], input=text, text=True)
    count = 0
    for width, inverse, has_else in itertools.product([8, 16], ['', '~'], [False, True]):
        text = f'(W) cmp ({width}|M0) (eq)f0.0 null<1>:d r2.0<0;1,0>:d 0:d\n'
        text += f'(W&{inverse}f0.0) jmpi L100\n(W) mov ({width}|M0) r4.0<1>:d 11:d\n'
        if has_else:
            text += f'(W) jmpi L200\nL100:\n(W) mov ({width}|M0) r4.0<1>:d 22:d\nL200:\n'
        else:
            text += 'L100:\n'
        result = rewrite(text)
        assert 'jmpi' not in result
        assert '(W) mov' not in result
        assert rewrite(result) == result
        for inputs in itertools.product([0, 1], repeat=2):
            expected = [execute(text, [value])[0] for value in inputs]
            assert execute(result, inputs) == expected, (text, result, inputs)
        count += 1
    base = '(W) cmp (16|M0) (eq)f0.0 null<1>:d r2.0<0;1,0>:d 0:d\n(W&f0.0) jmpi L100\n(W) mov (16|M0) r4.0<1>:d 11:d\nL100:\n'
    negatives = [
        base.replace('r2.0<0;1,0>', 'r2.0<8;8,1>'),
        base.replace('(W) cmp', 'cmp'),
        base.replace('(W&f0.0)', '(W&f1.0)'),
        base.replace('(W&f0.0)', '(W) mov (1|M0) f0.0<1>:uw 0:uw\n(W&f0.0)'),
        '(W) jmpi L100\n' + base,
        base.replace('11:d', '11:d {EOT}'),
        base.replace('(W) mov (16|M0)', '(W) mov (16|M8)'),
        base.replace('(W) mov (16|M0)', '(W) call (16|M0)'),
        '(f1.0) if (16|M0) L200 L200\n' + base + 'L200:\nendif (16|M0) L300\nL300:\n',
        base.replace('L100:\n', '(W) jmpi L100\nL100:\n'),
        'L100:\n' + base.replace('L100:\n', ''),
    ]
    for text in negatives:
        assert rewrite(text) == text, text
    assert 'jmpi' not in rewrite(base.replace('L100:\n', 'L100: // join\n'))
    print(f'PASS: {count} selections, 32 paired decisions, {len(negatives)} rejection cases, comments and idempotence')
