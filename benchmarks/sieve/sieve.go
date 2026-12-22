package main

import "fmt"

func primesUpTo(limit int64) []int64 {
	isPrime := make([]bool, limit+1)
	for i := int64(2); i <= limit; i++ {
		isPrime[i] = true
	}

	for p := int64(2); p*p <= limit; p++ {
		if isPrime[p] {
			for m := p * p; m <= limit; m += p {
				isPrime[m] = false
			}
		}
	}

	var primes []int64
	for i := int64(0); i <= limit; i++ {
		if isPrime[i] {
			primes = append(primes, i)
		}
	}
	return primes
}

func main() {
	const limit int64 = 5000000
	primes := primesUpTo(limit)
	var total int64 = 0
	for _, p := range primes {
		total += p
	}
	last := primes[len(primes)-1]
	fmt.Printf("primes up to %d: count=%d sum=%d last=%d\n", limit, len(primes), total, last)
}
