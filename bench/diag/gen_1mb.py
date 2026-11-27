#!/usr/bin/env python3
"""生成 ~1MB 的编译基准源码（§19.6 编译时间预算用）。

用法：python tools/../bench/diag/gen_1mb.py > build/bench_1mb.cc2
或用 gen_1mb.py <输出路径> [函数数]

内容：N 个 `(i64) -> i64` 小函数 + 50 处调用 + main。
函数名用 `fn<i>`（避开 `f32`/`f64` 这类内建类型名）。
"""
import sys

n = int(sys.argv[2]) if len(sys.argv) > 2 else 16000
lines = ['import std;\n']
for i in range(n):
    lines.append('fn%d: (x: i64) -> i64 = { return (x * %d + %d) %% 1000003; }\n'
                 % (i, (i % 97) + 3, i))
lines.append('main: () -> int = {\n    acc: i64 = 0;\n')
for i in range(50):
    lines.append('    acc = acc + fn%d(%d);\n' % (i * 300 % n, i))
lines.append('    std::println("(acc)$");\n    return 0;\n}\n')
text = ''.join(lines)
if len(sys.argv) > 1:
    with open(sys.argv[1], 'w', encoding='utf-8', newline='\n') as f:
        f.write(text)
else:
    sys.stdout.write(text)
