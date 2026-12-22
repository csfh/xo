function fibIter(n) {
  if (n < 2) {
    return n;
  }
  let prev = 0;
  let curr = 1;
  for (let i = 2; i <= n; i++) {
    const next = prev + curr;
    prev = curr;
    curr = next;
  }
  return curr;
}

const ROUNDS = 1000000;
const MOD = 1000000007;
let acc = 0;
for (let r = 1; r <= ROUNDS; r++) {
  const n = 40 + (acc % 36);
  acc = (acc + fibIter(n)) % MOD;
}
console.log(`fib_iter(${ROUNDS}) = ${acc}`);
