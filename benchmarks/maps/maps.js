const n = 100000;
const m = new Map();

for (let i = 0; i < n; i++) {
  const k = (i * 2654435761) % 1000003;
  m.set(k, i * 3 + 1);
  if (i % 2 === 0) {
    m.set(k, i * 5 + 7);
  }
}

let sum1 = 0;
for (let i = 0; i < n; i++) {
  const k = (i * 2654435761) % 1000003;
  const v = m.get(k);
  if (v !== undefined) {
    sum1 += v;
  }
}

for (let i = 0; i < n; i++) {
  if (i % 3 === 0) {
    const k = (i * 2654435761) % 1000003;
    m.delete(k);
  }
}

let sum2 = 0;
for (let i = 0; i < n; i++) {
  const k = (i * 2654435761) % 1000003;
  const v = m.get(k);
  if (v !== undefined) {
    sum2 += v;
  }
}

console.log(`maps n=${n}: sum1=${sum1} sum2=${sum2} len=${m.size}`);
