//! Plain (T = 1) vs speculative (T > 1) divergence analysis.
//! usage: XIK_TOP2=1 XI_DIAG_PASS=1 XIK_DIAG_ROUTE=1 xi-diverge <model_dir> <prompt> <n_new>
//!  1. determinism: two plain T = 1 runs, every row's top-1 / top-2 logits bit-compared
//!  2. pass error with identical state: after m plain steps, one verify pass of the next k plain tokens (T = k), rows compared with the T = 1 rows; dropped (commit 0)
//!  3. state drift: the first M plain tokens fed as T = 8 verify blocks (all committed), then K / V cache, conv state, routing and the next T = 1 row compared
//!  4. hybrid run: first token that differs from plain, the top-1 / top-2 margin there in both runs, and |delta| of every shared-prefix row by pass width
use std::path::PathBuf;
use xeinkling::Engine;
use xeinkling::spec::{PassRow, generate_hybrid, plain_logged};

const KVD: usize = 1024;
const RING: usize = 2048;
const NSLOT: i32 = 48;
fn is_local(l: i32) -> bool { !(l == 5 || l == 11 || l == 17 || l == 23) }
fn slot_layer(s: i32) -> (i32, i32) { if s < 24 { (s, 0) } else { (6 + (s - 24) % 12, 1 + (s - 24) / 12) } }

fn stats(v: &[f64]) -> String {
    if v.is_empty() { return "n 0".into(); }
    let mut s = v.to_vec(); s.sort_by(|a, b| a.partial_cmp(b).unwrap());
    let mean = s.iter().sum::<f64>() / s.len() as f64;
    format!("n {} mean {:.5} p50 {:.5} p99 {:.5} max {:.5}", s.len(), mean, s[s.len() / 2], s[(s.len() * 99 / 100).min(s.len() - 1)], s[s.len() - 1])
}

fn main() {
    let a: Vec<String> = std::env::args().collect();
    let dir = PathBuf::from(&a[1]);
    let n: usize = a[3].parse().unwrap();
    let tok = tokenizers::Tokenizer::from_file(dir.join("tokenizer.json")).unwrap();
    let ids: Vec<i32> = tok.encode(a[2].as_str(), false).unwrap().get_ids().iter().map(|&x| x as i32).collect();
    let mt: usize = std::env::var("XI_MAX_TOKENS").ok().and_then(|v| v.parse().ok()).unwrap_or(64);
    let mut e = Engine::new(&dir, 4096, mt).expect("engine");
    let l0 = ids.len();
    let sec = std::env::var("XI_DIV_SECTIONS").unwrap_or("1234".into());
    let ks: Vec<usize> = std::env::var("XI_DIV_KS").unwrap_or("2,4,8,16,32".into()).split(',').map(|x| x.parse().unwrap()).collect();
    let mstep: usize = std::env::var("XI_DIV_MSTEP").ok().and_then(|v| v.parse().ok()).unwrap_or(24);
    let dec = |t: &[i32]| tok.decode(&t.iter().map(|&x| x as u32).collect::<Vec<_>>(), false).unwrap_or_default();

    // 1. determinism
    e.reset(); e.diag_route_clear();
    let (p, plog) = plain_logged(&mut e, &ids, n).unwrap();
    e.reset();
    let (p2, plog2) = plain_logged(&mut e, &ids, n).unwrap();
    let bit_same = p == p2 && plog.iter().zip(&plog2).all(|(x, y)| x.v1.to_bits() == y.v1.to_bits() && x.v2.to_bits() == y.v2.to_bits());
    println!("[1] plain T=1 run twice: tokens identical {} | all top-1/top-2 logits bit-identical {}", p == p2, bit_same);
    let prow = |pos: usize| -> Option<PassRow> { plog.iter().find(|r| r.pos == pos).copied() };
    let margins: Vec<f64> = plog.iter().map(|r| (r.v1 - r.v2) as f64).collect();
    println!("    plain margins (top1 - top2, softcapped logits): {}", stats(&margins));
    for th in [0.01f64, 0.03, 0.1, 0.3] { println!("    rows with margin <= {th}: {}", margins.iter().filter(|&&m| m <= th).count()); }

    // 2. single-pass error from an identical state
    println!("[2] one T=k verify pass from the identical state reached by T=1 steps (rows vs the T=1 rows at the same positions)");
    for &k in ks.iter().filter(|_| sec.contains('2')) {
        let (mut d0, mut dr, mut flips, mut det, mut exact0) = (vec![], vec![], 0, true, 0);
        for m in (8..n.saturating_sub(k + 1)).step_by(mstep) {
            e.reset();
            let mut cur = e.prefill(&ids).unwrap();
            for i in 1..m { cur = e.forward(&[p[i - 1]], false, true).unwrap()[0]; let _ = cur; if e.pending() > 128 { e.discard_pending(); } }
            // state now: prompt + p[..m-1]; the T=1 row at pos l0+m-1 predicted p[m]
            let blk: Vec<i32> = p[m - 1..m - 1 + k].to_vec();
            let pos = e.pos();
            let am = e.verify(&blk).unwrap();
            let t = e.top2(k).unwrap();
            let again = { e.commit(0).unwrap(); let am2 = e.verify(&blk).unwrap(); let t2 = e.top2(k).unwrap(); am2 == am && t.iter().zip(&t2).all(|(x, y)| x[0].to_bits() == y[0].to_bits() && x[1].to_bits() == y[1].to_bits()) };
            det &= again;
            e.commit(0).unwrap();
            for r in 0..k {
                if let Some(pr) = prow(pos + r) {
                    let d = (t[r][0] - pr.v1).abs() as f64;
                    if r == 0 { d0.push(d); if t[r][0].to_bits() == pr.v1.to_bits() && t[r][1].to_bits() == pr.v2.to_bits() { exact0 += 1; } } else { dr.push(d); }
                    if am[r] != pr.tok { flips += 1; }
                }
            }
        }
        println!("    T={k:2}: |d top1| row 0 (same input state): {} (bit-identical rows {exact0}) | rows 1.. : {} | argmax flips {flips} | T=k pass bit-reproducible {det}", stats(&d0), stats(&dr));
    }

    if sec.contains('5') {
        // 5. state after a hybrid run (scheduler from XI_SCHED, default new) vs the same tokens fed by T = 1 steps: K / V of every slot at every
        // position still held, conv state of every slot, routing of every (layer, pass, position) visit, and the next row (top-1 / top-2)
        let snap_all = |e: &mut Engine, pos: usize| -> (Vec<f32>, Vec<f32>, Vec<f32>) {
            let (mut k, mut v, mut c) = (vec![], vec![], vec![]);
            for s in 0..NSLOT {
                let (l, _) = slot_layer(s);
                let cap = if is_local(l) { RING } else { 4096 };
                for q in pos.saturating_sub(cap)..pos { let o = (q % cap) * KVD; k.extend(e.diag_copy(1, s, o, KVD).unwrap()); v.extend(e.diag_copy(2, s, o, KVD).unwrap()); }
                c.extend(e.diag_copy(3, s, 0, 3 * (2 * KVD + 2 * 2304)).unwrap());
            }
            (k, v, c)
        };
        let routes = |e: &mut Engine, pos: usize| -> Vec<Option<[i32; 8]>> {
            (0..NSLOT).flat_map(|s| { let (l, ps) = slot_layer(s); (l0..pos).map(move |q| (l, ps, q)) }).collect::<Vec<_>>().into_iter().map(|(l, ps, q)| e.diag_route(l, ps, q as i32)).collect()
        };
        e.reset(); e.diag_route_clear();
        let mc: usize = std::env::var("XI_MAX_COPY").ok().and_then(|v| v.parse().ok()).unwrap_or(63);
        let (h, _st, hs) = generate_hybrid(&mut e, &ids, n, 8, mc, true).unwrap();
        let pos_h = e.pos();
        let probe_tok = ids[0]; // the same arbitrary next input for both states
        let (kh, vh, ch) = snap_all(&mut e, pos_h);
        let rh = routes(&mut e, pos_h);
        let _ = e.forward(&[probe_tok], false, true).unwrap();
        let nh = e.top2(1).unwrap()[0];
        e.reset(); e.diag_route_clear();
        // plain greedy chain over the same positions (the last hybrid round may commit past n: h is truncated, the chain is not)
        let mut cur = e.prefill(&ids).unwrap();
        let fed = pos_h - l0;
        let mut chain = vec![];
        for _ in 0..fed { chain.push(cur); cur = e.forward(&[cur], false, true).unwrap()[0]; if e.pending() > 128 { e.discard_pending(); } }
        let same_prefix = chain.iter().zip(&h).all(|(a, b)| a == b);
        let pos_p = e.pos();
        let (kp, vp, cp) = snap_all(&mut e, pos_p);
        let rp = routes(&mut e, pos_h);
        let _ = e.forward(&[probe_tok], false, true).unwrap();
        let np_ = e.top2(1).unwrap()[0];
        let neq = |x: &[f32], y: &[f32]| x.iter().zip(y).filter(|(a, b)| a.to_bits() != b.to_bits()).count();
        let rsame = rh.iter().zip(&rp).filter(|(a, b)| a.is_some() && a == b).count();
        println!("[5] hybrid ({} rounds: plain {} copy {} dspark {}, output == plain: {}, == plain chain fed: {}) then state vs T=1 steps over the same {} positions:",
            hs.plain.rounds + hs.copy.rounds + hs.dspark.rounds, hs.plain.rounds, hs.copy.rounds, hs.dspark.rounds, h == p, same_prefix, fed);
        println!("    K values differing {} of {} | V {} of {} | conv state {} of {} | routing visits identical {} of {} | next row top1 {:?} vs {:?} (bit-identical {})",
            neq(&kh, &kp), kh.len(), neq(&vh, &vp), vh.len(), neq(&ch, &cp), ch.len(), rsame, rh.len(), nh[0], np_[0], nh[0].to_bits() == np_[0].to_bits() && nh[1].to_bits() == np_[1].to_bits());
    }
    if !sec.contains('3') && !sec.contains('4') { return; }
    // 3. state drift: M plain tokens fed as T = 8 blocks
    let blk: usize = std::env::var("XI_DIV_BLK").ok().and_then(|v| v.parse().ok()).unwrap_or(8);
    let partial = std::env::var("XI_DIV_PARTIAL").is_ok();  // commit a pseudo-random 1..k of every verify (rejection + rollback of the rest)
    let mm = (n - 1).min(128);
    let snap = |e: &mut Engine| -> (Vec<Vec<f32>>, Vec<Vec<f32>>, Vec<Vec<f32>>) {
        let (mut kk, mut vv, mut cc) = (vec![], vec![], vec![]);
        for s in 0..NSLOT {
            let (l, _) = slot_layer(s);
            let cap = if is_local(l) { RING } else { 4096 };
            let mut kv = vec![]; let mut vvv = vec![];
            for q in l0..l0 + mm { let o = (q % cap) * KVD; kv.extend(e.diag_copy(1, s, o, KVD).unwrap()); vvv.extend(e.diag_copy(2, s, o, KVD).unwrap()); }
            kk.push(kv); vv.push(vvv); cc.push(e.diag_copy(3, s, 0, 3 * (2 * KVD + 2 * 2304)).unwrap());
        }
        (kk, vv, cc)
    };
    e.reset(); e.diag_route_clear();
    let _ = e.prefill(&ids).unwrap();
    for i in 0..mm { let _ = e.forward(&[p[i]], false, true).unwrap(); if e.pending() > 128 { e.discard_pending(); } }
    let (ka, va, ca) = snap(&mut e);
    let ra: Vec<_> = (0..NSLOT).flat_map(|s| { let (l, ps) = slot_layer(s); (l0..l0 + mm).map(move |q| (l, ps, q)) }).collect();
    let route_a: Vec<_> = ra.iter().map(|&(l, ps, q)| e.diag_route(l, ps, q as i32)).collect();
    let _ = e.forward(&[p[mm]], false, true).unwrap();
    let next_a = e.top2(1).unwrap()[0];
    e.reset(); e.diag_route_clear();
    let _ = e.prefill(&ids).unwrap();
    let (mut bi, mut seed, mut rows_cmp, mut rows_exact, mut passes, mut rollbacks) = (0usize, 12345u64, 0usize, 0usize, 0usize, 0usize);
    while bi < mm {
        let k = blk.min(mm - bi);
        let pos = e.pos();
        let am = e.verify(&p[bi..bi + k]).unwrap();
        let t = e.top2(k).unwrap();
        seed = seed.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        let j = if partial { 1 + ((seed >> 33) as usize) % k } else { k };
        for r in 0..j { if let Some(pr) = prow(pos + r) { rows_cmp += 1; if pr.tok == am[r] && pr.v1.to_bits() == t[r][0].to_bits() && pr.v2.to_bits() == t[r][1].to_bits() { rows_exact += 1; } } }
        e.commit(j).unwrap();
        passes += 1; if j < k { rollbacks += 1; }
        bi += j;
        if e.pending() > 128 { e.discard_pending(); }
    }
    println!("    verify blocks of {blk}{}: {passes} passes, {rollbacks} with rollback; committed rows bit-identical to T=1 (token, top-1, top-2): {rows_exact} of {rows_cmp}", if partial { " with random partial commits" } else { "" });
    let (kb, vb, cb) = snap(&mut e);
    let route_b: Vec<_> = ra.iter().map(|&(l, ps, q)| e.diag_route(l, ps, q as i32)).collect();
    let _ = e.forward(&[p[mm]], false, true).unwrap();
    let next_b = e.top2(1).unwrap()[0];
    let rel = |x: &[f32], y: &[f32]| -> (f64, f64, usize) {
        let (mut num, mut den, mut mx, mut neq) = (0f64, 0f64, 0f64, 0usize);
        for (a, b) in x.iter().zip(y) { let d = (*a - *b) as f64; num += d * d; den += (*a as f64).powi(2); mx = mx.max(d.abs()); if a.to_bits() != b.to_bits() { neq += 1; } }
        ((num / den.max(1e-30)).sqrt(), mx, neq)
    };
    println!("[3] first {mm} generated tokens fed as T={blk} verify blocks vs T=1 steps (same tokens), state compared:");
    let mut worst = (0f64, 0f64, 0f64);
    for s in 0..NSLOT as usize {
        let (rk, _, nk) = rel(&ka[s], &kb[s]); let (rv, _, nv) = rel(&va[s], &vb[s]); let (rc, _, nc) = rel(&ca[s], &cb[s]);
        worst.0 = worst.0.max(rk); worst.1 = worst.1.max(rv); worst.2 = worst.2.max(rc);
        if s % 6 == 5 || s < 2 { println!("    slot {s:2}: K rel.err {rk:.2e} ({nk} of {} values differ) | V {rv:.2e} ({nv}) | conv state {rc:.2e} ({nc} of {})", ka[s].len(), ca[s].len()); }
    }
    println!("    worst slot: K {:.2e} V {:.2e} conv {:.2e}", worst.0, worst.1, worst.2);
    let (mut rsame, mut rset, mut rdiff, mut rmiss) = (0, 0, 0, 0);
    for (x, y) in route_a.iter().zip(&route_b) {
        match (x, y) {
            (Some(x), Some(y)) => { if x == y { rsame += 1; } else { let mut a2 = *x; let mut b2 = *y; a2.sort(); b2.sort(); if a2 == b2 { rset += 1; } else { rdiff += 1; } } }
            _ => rmiss += 1,
        }
    }
    println!("    routing (layer, pass, position) visits: identical {rsame} | same expert set, other order {rset} | different expert set {rdiff} | not recorded {rmiss}");
    println!("    next T=1 row after both: top1 {:.5} / {:.5} (|d| {:.5}), margin {:.5} / {:.5}", next_a[0], next_b[0], (next_a[0] - next_b[0]).abs(), next_a[0] - next_a[1], next_b[0] - next_b[1]);

    // 4. hybrid
    e.reset();
    let (h, _st, hs) = generate_hybrid(&mut e, &ids, n, 8, 31, true).unwrap();
    let j = p.iter().zip(&h).position(|(x, y)| x != y);
    println!("[4] hybrid: {} tokens, copy acc {} / dspark acc {}, plain rounds {}, fallbacks {} (changed {})", h.len(), hs.copy_diag.acc_sum, hs.dspark_diag.acc_sum, hs.plain.rounds, hs.fallbacks, hs.fallback_changed);
    let mut by_t: std::collections::BTreeMap<usize, Vec<f64>> = Default::default();
    let lim = j.map(|j| l0 + j - 1).unwrap_or(usize::MAX);
    for r in &hs.passlog { if r.pos < lim { if let Some(pr) = prow(r.pos) { if pr.tok == r.tok { by_t.entry(r.t).or_default().push((r.v1 - pr.v1).abs() as f64); } } } }
    for (t, v) in &by_t { println!("    shared prefix, hybrid rows of pass width {t:2}: |d top1| vs plain {}", stats(v)); }
    match j {
        None => println!("    hybrid output identical to plain ({} tokens)", p.len()),
        Some(j) => {
            let q = l0 + j - 1;
            let pr = prow(q).unwrap();
            let hr: Vec<_> = hs.passlog.iter().filter(|r| r.pos == q).collect();
            println!("    first different token: index {j} (position {q}): plain {:?} vs hybrid {:?}", dec(&[p[j]]), dec(&[h[j]]));
            println!("    context: ...{:?}", dec(&p[j.saturating_sub(12)..j]));
            println!("    plain T=1 row: top1 {:.5} top2 {:.5} margin {:.5}", pr.v1, pr.v2, pr.v1 - pr.v2);
            for r in hr { println!("    hybrid row (pass width {}, row {}): token {:?} top1 {:.5} top2 {:.5} margin {:.5}", r.t, r.row, dec(&[r.tok]), r.v1, r.v2, r.v1 - r.v2); }
        }
    }
}
