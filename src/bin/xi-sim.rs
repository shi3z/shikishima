//! Offline replay of a hybrid policy on oracle traces (xi-run --oracle): the same `Policy` code as the engine, with the
//! acceptance of every proposal taken from the trace (= the plain greedy output, since verification is exact) and costs from
//! a cost profile (xi-run --cost-profile) times XI_SIM_VSCALE (verify) / XI_SIM_DSCALE (draft). Simulated speeds are model
//! estimates, not measurements.
//! usage: xi-sim <cost log> <kmax_copy> <trace.json>...      (XI_SCHED=old|new, XI_NO_DSPARK=1, XI_MAX_COPY=0)
use xeinkling::spec::{make_policy, RoundInfo, RoundRec};

fn main() {
    let a: Vec<String> = std::env::args().collect();
    let cost = std::fs::read_to_string(&a[1]).unwrap();
    let kmax_copy: usize = a[2].parse().unwrap();
    let mut c = std::collections::HashMap::new();
    for l in cost.lines() {
        let w: Vec<&str> = l.split_whitespace().collect();
        if w.len() == 3 && w[0] == "COST" { c.insert(w[1].to_string(), w[2].parse::<f64>().unwrap() * 1e-3); }
    }
    let f = |k: &str, d: f64| std::env::var(k).ok().and_then(|v| v.parse().ok()).unwrap_or(d);
    let (vs, ds) = (f("XI_SIM_VSCALE", 1.0), f("XI_SIM_DSCALE", 1.0));
    let no_d = std::env::var("XI_NO_DSPARK").map(|v| v == "1").unwrap_or(false);
    let kmax_copy = if std::env::var("XI_MAX_COPY").map(|v| v == "0").unwrap_or(false) { 0 } else { kmax_copy };
    let mut logs = vec![];
    for p in &a[3..] {
        let j: serde_json::Value = serde_json::from_str(&std::fs::read_to_string(p).unwrap()).unwrap();
        let v = |k: &str| -> Vec<i32> { j[k].as_array().unwrap().iter().map(|x| x.as_i64().unwrap() as i32).collect() };
        let vv = |k: &str| -> Vec<Vec<i32>> { j[k].as_array().unwrap().iter().map(|r| r.as_array().unwrap().iter().map(|x| x.as_i64().unwrap() as i32).collect()).collect() };
        let (out, drafts, copies, cm) = (v("out"), vv("drafts"), vv("copies"), v("copy_match"));
        let conf: Vec<[f32; 7]> = j.get("conf").and_then(|c| c.as_array()).map(|a| a.iter().map(|r| { let mut x = [-1f32; 7]; for (q, y) in r.as_array().unwrap().iter().enumerate() { x[q] = y.as_f64().unwrap() as f32; } x }).collect()).unwrap_or_else(|| vec![[-1f32; 7]; out.len()]);
        let n = out.len();
        let marg: Vec<f64> = j.get("margin").and_then(|c| c.as_array()).map(|a| a.iter().map(|x| x.as_f64().unwrap()).collect()).unwrap_or_default();
        let mwin: usize = std::env::var("XI_SCHED_MWIN").ok().and_then(|v| v.parse().ok()).unwrap_or(4);
        let seeds: u64 = std::env::var("XI_SIM_SEEDS").ok().and_then(|v| v.parse().ok()).unwrap_or(1);
        let mut acc_t = 0f64; let mut last = String::new();
        for sd in 0..seeds {
        unsafe { std::env::set_var("XI_SCHED_SEED", sd.to_string()); }
        let mut pol = make_policy();
        let (mut i, mut t, mut rounds) = (0usize, 0f64, 0usize);
        let (mut np, mut nc, mut nd, mut ac, mut ad) = (0, 0, 0, 0, 0);
        while i + 1 < n {
            let cp: Vec<i32> = if kmax_copy > 0 { copies[i].iter().take(kmax_copy).cloned().collect() } else { vec![] };
            let info = RoundInfo { round: rounds, produced: i + 1, remaining: n - i - 1, copy: &cp, copy_match: if cp.is_empty() { 0 } else { cm[i] as usize }, pending: 0, has_dspark: !no_d, kmax_dspark: 7, kmax_copy,
                margin: if marg.is_empty() || i == 0 { f64::NAN } else { let w = &marg[i.saturating_sub(mwin)..i]; w.iter().sum::<f64>() / w.len() as f64 } };
            let (kind, k) = pol.decide(&info);
            let mut r = RoundRec { round: rounds, pos: i + 1, kind, ..Default::default() };
            let k = if kind == 1 { pol.trim(&conf[i], k.min(7)) } else { k };
            if kind == 1 && k == 0 {
                r.t_verify = c["plain"]; r.t_draft = c["draft"] * ds; r.t_ingest = 0.0002; r.committed = 1; nd += 1;
            } else if kind == 0 || k == 0 {
                r.kind = 0; r.t_verify = c["plain"]; r.committed = 1; np += 1;
            } else {
                let prop: &[i32] = if kind == 1 { &drafts[i][..k.min(7)] } else { &cp[..k.min(cp.len())] };
                let k = prop.len();
                let mut acc = 0;
                while acc < k && i + 1 + acc < n && prop[acc] == out[i + 1 + acc] { acc += 1; }
                r.k = k; r.acc = acc; r.committed = acc + 1;
                r.t_verify = c[&format!("verify{}", k + 1)] * vs; r.t_commit = c[&format!("commit{}", k + 1)];
                if kind == 1 { r.t_draft = c["draft"] * ds; r.t_ingest = 0.0002; nd += 1; ad += acc; } else { nc += 1; ac += acc; }
            }
            t += r.total();
            if let Ok(lp) = std::env::var("XI_SIM_LOG") { use std::io::Write; let mut f = std::fs::OpenOptions::new().create(true).append(true).open(lp).unwrap(); writeln!(f, "{}", r.json()).unwrap(); }
            i += r.committed;
            pol.observe(&r);
            rounds += 1;
        }
        acc_t += (n - 1) as f64 / t;
        last = format!("rounds plain {np} copy {nc} (acc {ac}) dspark {nd} (acc {ad})");
        }
        let name = std::path::Path::new(p).file_name().unwrap().to_string_lossy().replace(".oracle.json", "");
        let tps = acc_t / seeds as f64;
        logs.push(tps.ln());
        println!("{name:13} {tps:6.1} tok/s (simulated, mean of {seeds} seeds) | last seed: {last}");
    }
    println!("geo-mean {:.1}", (logs.iter().sum::<f64>() / logs.len() as f64).exp());
}
