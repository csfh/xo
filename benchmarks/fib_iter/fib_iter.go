package main

import "fmt"

func fibIter(n int64) int64 {
	if n < 2 {
		return n
	}
	var prev int64 = 0
	var curr int64 = 1
	for i := int64(2); i <= n; i++ {
		next := prev + curr
		prev = curr
		curr = next
	}
	return curr
}

func main() {
	const rounds int64 = 1000000
	const mod int64 = 1000000007
	var acc int64 = 0
	for r := int64(1); r <= rounds; r++ {
		n := 40 + (acc % 36)
		acc = (acc + fibIter(n)) % mod
	}
	fmt.Printf("fib_iter(%d) = %d\n", rounds, acc)
}
