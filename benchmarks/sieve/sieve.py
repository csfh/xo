def primes_up_to(limit: int) -> list[int]:
    is_prime = [i >= 2 for i in range(limit + 1)]

    p = 2
    while p * p <= limit:
        if is_prime[p]:
            m = p * p
            while m <= limit:
                is_prime[m] = False
                m += p
        p += 1

    primes = [i for i in range(limit + 1) if is_prime[i]]
    return primes


LIMIT = 5_000_000
primes = primes_up_to(LIMIT)
total = sum(primes)
last = primes[-1]
print(f"primes up to {LIMIT}: count={len(primes)} sum={total} last={last}")
