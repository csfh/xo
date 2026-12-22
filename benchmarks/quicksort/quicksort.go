package main

import "fmt"

func partition(xs []int64, lo, hi int) int {
	pivot := xs[hi]
	i := lo
	for j := lo; j < hi; j++ {
		if xs[j] <= pivot {
			xs[i], xs[j] = xs[j], xs[i]
			i++
		}
	}
	xs[i], xs[hi] = xs[hi], xs[i]
	return i
}

func qsort(xs []int64, lo, hi int) {
	if lo < hi {
		p := partition(xs, lo, hi)
		qsort(xs, lo, p-1)
		qsort(xs, p+1, hi)
	}
}

func isSorted(xs []int64) bool {
	if len(xs) < 2 {
		return true
	}
	for i := 0; i < len(xs)-1; i++ {
		if xs[i] > xs[i+1] {
			return false
		}
	}
	return true
}

func main() {
	const n = 200000
	data := make([]int64, n)
	var state int64 = 1
	for i := 0; i < n; i++ {
		state = (state * 48271) % 2147483647
		data[i] = state
	}

	qsort(data, 0, len(data)-1)

	sortedStr := "false"
	if isSorted(data) {
		sortedStr = "true"
	}
	fmt.Printf("quicksort(%d): sorted=%s first=%d mid=%d last=%d\n",
		n, sortedStr, data[0], data[n/2], data[n-1])
}
