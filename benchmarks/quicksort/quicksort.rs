fn partition(xs: &mut [i64], lo: isize, hi: isize) -> isize {
    let pivot = xs[hi as usize];
    let mut i = lo;
    for j in lo..hi {
        if xs[j as usize] <= pivot {
            xs.swap(i as usize, j as usize);
            i += 1;
        }
    }
    xs.swap(i as usize, hi as usize);
    i
}

fn qsort(xs: &mut [i64], lo: isize, hi: isize) {
    if lo < hi {
        let p = partition(xs, lo, hi);
        qsort(xs, lo, p - 1);
        qsort(xs, p + 1, hi);
    }
}

fn is_sorted(xs: &[i64]) -> bool {
    if xs.len() < 2 {
        return true;
    }
    for i in 0..xs.len() - 1 {
        if xs[i] > xs[i + 1] {
            return false;
        }
    }
    true
}

fn main() {
    const N: usize = 200_000;
    let mut data = Vec::with_capacity(N);
    let mut state: i64 = 1;
    for _ in 0..N {
        state = (state * 48271) % 2_147_483_647;
        data.push(state);
    }

    let len = data.len() as isize;
    qsort(&mut data, 0, len - 1);

    let sorted_str = if is_sorted(&data) { "true" } else { "false" };
    println!(
        "quicksort({}): sorted={} first={} mid={} last={}",
        N,
        sorted_str,
        data[0],
        data[N / 2],
        data[N - 1]
    );
}
