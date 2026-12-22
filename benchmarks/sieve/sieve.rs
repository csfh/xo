fn primes_up_to(limit: usize) -> Vec<i64> {
    let mut is_prime = Vec::with_capacity(limit + 1);
    for i in 0..=limit {
        is_prime.push(i >= 2);
    }

    let mut p = 2;
    while p * p <= limit {
        if is_prime[p] {
            let mut m = p * p;
            while m <= limit {
                is_prime[m] = false;
                m += p;
            }
        }
        p += 1;
    }

    let mut primes = Vec::new();
    for i in 0..=limit {
        if is_prime[i] {
            primes.push(i as i64);
        }
    }
    primes
}

fn main() {
    const LIMIT: usize = 5_000_000;
    let primes = primes_up_to(LIMIT);
    let mut total: i64 = 0;
    for &p in &primes {
        total += p;
    }
    let last = primes[primes.len() - 1];
    println!(
        "primes up to {}: count={} sum={} last={}",
        LIMIT,
        primes.len(),
        total,
        last
    );
}
