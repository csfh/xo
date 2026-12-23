n = 100_000
m: dict[int, int] = {}

for i in range(n):
    k = (i * 2_654_435_761) % 1_000_003
    m[k] = i * 3 + 1
    if i % 2 == 0:
        m[k] = i * 5 + 7

sum1 = 0
for i in range(n):
    k = (i * 2_654_435_761) % 1_000_003
    v = m.get(k)
    if v is not None:
        sum1 += v

for i in range(n):
    if i % 3 == 0:
        k = (i * 2_654_435_761) % 1_000_003
        m.pop(k, None)

sum2 = 0
for i in range(n):
    k = (i * 2_654_435_761) % 1_000_003
    v = m.get(k)
    if v is not None:
        sum2 += v

print(f"maps n={n}: sum1={sum1} sum2={sum2} len={len(m)}")
