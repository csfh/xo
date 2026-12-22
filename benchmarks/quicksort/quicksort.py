import sys

sys.setrecursionlimit(100_000)


def partition(xs: list[int], lo: int, hi: int) -> int:
    pivot = xs[hi]
    i = lo
    for j in range(lo, hi):
        if xs[j] <= pivot:
            xs[i], xs[j] = xs[j], xs[i]
            i += 1
    xs[i], xs[hi] = xs[hi], xs[i]
    return i


def qsort(xs: list[int], lo: int, hi: int) -> None:
    if lo < hi:
        p = partition(xs, lo, hi)
        qsort(xs, lo, p - 1)
        qsort(xs, p + 1, hi)


def is_sorted(xs: list[int]) -> bool:
    if len(xs) < 2:
        return True
    for i in range(len(xs) - 1):
        if xs[i] > xs[i + 1]:
            return False
    return True


N = 200_000
data: list[int] = []
state = 1
for _ in range(N):
    state = (state * 48271) % 2_147_483_647
    data.append(state)

qsort(data, 0, len(data) - 1)

sorted_str = "true" if is_sorted(data) else "false"
print(
    f"quicksort({N}): sorted={sorted_str} first={data[0]} mid={data[N // 2]} last={data[N - 1]}"
)
