use std::collections::HashMap;

fn main() {
    let n: i64 = 100_000;
    let mut m: HashMap<i64, i64> = HashMap::new();

    for i in 0..n {
        let k = (i * 2_654_435_761) % 1_000_003;
        m.insert(k, i * 3 + 1);
        if i % 2 == 0 {
            m.insert(k, i * 5 + 7);
        }
    }

    let mut sum1: i64 = 0;
    for i in 0..n {
        let k = (i * 2_654_435_761) % 1_000_003;
        if let Some(&v) = m.get(&k) {
            sum1 += v;
        }
    }

    for i in 0..n {
        if i % 3 == 0 {
            let k = (i * 2_654_435_761) % 1_000_003;
            m.remove(&k);
        }
    }

    let mut sum2: i64 = 0;
    for i in 0..n {
        let k = (i * 2_654_435_761) % 1_000_003;
        if let Some(&v) = m.get(&k) {
            sum2 += v;
        }
    }

    println!("maps n={}: sum1={} sum2={} len={}", n, sum1, sum2, m.len());
}
