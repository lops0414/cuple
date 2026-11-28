import sys, statistics
c, n = sys.argv[1], int(sys.argv[2])
# 每个线程做同样多的工作：1 线程脚本 = 1 份工作、N 线程脚本 = N 份。
# 所以"串行做 N 份"= N × t1，加速比 = N × t1 / tN。
ratios = []
for line in sys.stdin:
    p = line.split()
    if len(p) == 2:
        t1, tn = float(p[0]), float(p[1])
        if tn > 0:
            ratios.append(n * t1 / tn)
if not ratios:
    print(f"{c},{n},NA,NA,NA")
else:
    ratios.sort()
    print(f"{c},{n},{statistics.median(ratios):.2f}x,{ratios[0]:.2f}x,{ratios[-1]:.2f}x")
