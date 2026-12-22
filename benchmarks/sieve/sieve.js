function primesUpTo(limit) {
  const isPrime = new Array(limit + 1);
  for (let i = 0; i <= limit; i++) {
    isPrime[i] = i >= 2;
  }

  for (let p = 2; p * p <= limit; p++) {
    if (isPrime[p]) {
      for (let m = p * p; m <= limit; m += p) {
        isPrime[m] = false;
      }
    }
  }

  const primes = [];
  for (let i = 0; i <= limit; i++) {
    if (isPrime[i]) {
      primes.push(i);
    }
  }
  return primes;
}

const LIMIT = 5000000;
const primes = primesUpTo(LIMIT);
let total = 0;
for (let i = 0; i < primes.length; i++) {
  total += primes[i];
}
const last = primes[primes.length - 1];
console.log(`primes up to ${LIMIT}: count=${primes.length} sum=${total} last=${last}`);
