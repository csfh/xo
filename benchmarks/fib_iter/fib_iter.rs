fn fib_iter(n: i64) -> i64 {
    if n < 2 {
        return n;
    }
    let mut prev: i64 = 0;
    let mut curr: i64 = 1;
    for _ in 2..=n {
        let next = prev + curr;
        prev = curr;
        curr = next;
    }
    curr
}

fn main() {
    const ROUNDS: i64 = 1_000_000;
    const MOD: i64 = 1_000_000_007;
    let mut acc: i64 = 0;
    for _ in 1..=ROUNDS {
        let n = 40 + (acc % 36);
        acc = (acc + fib_iter(n)) % MOD;
    }
    println!("fib_iter({}) = {}", ROUNDS, acc);
}
