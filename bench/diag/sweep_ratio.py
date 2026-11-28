import sys, statistics
c, n = sys.argv[1], int(sys.argv[2])
# 同一份脚本：t_serial（1 核）/ t_parallel（N 核）= 加速比。
ratios = []
for line in sys.stdin:
    p = line.split()
    if len(p) == 2:
        a, b = float(p[0]), float(p[1])
        if b > 0:
            ratios.append(a / b)
if not ratios:
    print(f"{c},{n},NA,NA,NA")
else:
    ratios.sort()
    print(f"{c},{n},{statistics.median(ratios):.2f}x,{ratios[0]:.2f}x,{ratios[-1]:.2f}x")
