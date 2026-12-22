def fib(n: int) -> int:
    if n < 2:
        return n
    return fib(n - 1) + fib(n - 2)


n = 36
print(f"fib({n}) = {fib(n)}")
