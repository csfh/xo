def fib_iter(n: int) -> int:
    if n < 2:
        return n
    prev = 0
    curr = 1
    for _ in range(2, n + 1):
        prev, curr = curr, prev + curr
    return curr


ROUNDS = 1_000_000
MOD = 1_000_000_007
acc = 0
for _ in range(ROUNDS):
    n = 40 + (acc % 36)
    acc = (acc + fib_iter(n)) % MOD

print(f"fib_iter({ROUNDS}) = {acc}")
