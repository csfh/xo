package main

import "fmt"

func main() {
	const n int64 = 100000
	m := make(map[int64]int64)

	for i := int64(0); i < n; i++ {
		k := (i * 2654435761) % 1000003
		m[k] = i*3 + 1
		if i%2 == 0 {
			m[k] = i*5 + 7
		}
	}

	var sum1 int64 = 0
	for i := int64(0); i < n; i++ {
		k := (i * 2654435761) % 1000003
		if v, ok := m[k]; ok {
			sum1 += v
		}
	}

	for i := int64(0); i < n; i++ {
		if i%3 == 0 {
			k := (i * 2654435761) % 1000003
			delete(m, k)
		}
	}

	var sum2 int64 = 0
	for i := int64(0); i < n; i++ {
		k := (i * 2654435761) % 1000003
		if v, ok := m[k]; ok {
			sum2 += v
		}
	}

	fmt.Printf("maps n=%d: sum1=%d sum2=%d len=%d\n", n, sum1, sum2, len(m))
}
