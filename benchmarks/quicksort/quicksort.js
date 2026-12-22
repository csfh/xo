function partition(xs, lo, hi) {
  const pivot = xs[hi];
  let i = lo;
  for (let j = lo; j < hi; j++) {
    if (xs[j] <= pivot) {
      const tmp = xs[i];
      xs[i] = xs[j];
      xs[j] = tmp;
      i++;
    }
  }
  const tmp = xs[i];
  xs[i] = xs[hi];
  xs[hi] = tmp;
  return i;
}

function qsort(xs, lo, hi) {
  if (lo < hi) {
    const p = partition(xs, lo, hi);
    qsort(xs, lo, p - 1);
    qsort(xs, p + 1, hi);
  }
}

function isSorted(xs) {
  if (xs.length < 2) {
    return true;
  }
  for (let i = 0; i < xs.length - 1; i++) {
    if (xs[i] > xs[i + 1]) {
      return false;
    }
  }
  return true;
}

const N = 200000;
const data = new Array(N);
let state = 1;
for (let i = 0; i < N; i++) {
  state = (state * 48271) % 2147483647;
  data[i] = state;
}

qsort(data, 0, data.length - 1);

const sortedStr = isSorted(data) ? "true" : "false";
console.log(
  `quicksort(${N}): sorted=${sortedStr} first=${data[0]} mid=${data[Math.trunc(N / 2)]} last=${data[N - 1]}`
);
