use std::{path::PathBuf, time::Instant};
use xeinkling::Engine;

fn main() {
    let a: Vec<String> = std::env::args().collect();
    if a.len() < 4 {
        eprintln!("usage: xi-run <model_dir> <prompt|ids:1,2,3> <n_new> [--max-ctx N]");
        std::process::exit(2);
    }
    let dir = PathBuf::from(&a[1]);
    let n: usize = a[3].parse().unwrap();
    let tok = tokenizers::Tokenizer::from_file(dir.join("tokenizer.json")).expect("tokenizer");
    let ids: Vec<i32> = if let Some(l) = a[2].strip_prefix("ids:") {
        l.split(',').map(|x| x.parse().unwrap()).collect()
    } else {
        tok.encode(a[2].as_str(), false).unwrap().get_ids().iter().map(|&x| x as i32).collect()
    };
    let t0 = Instant::now();
    let max_ctx: usize = std::env::var("XI_MAX_CTX").ok().and_then(|v| v.parse().ok()).unwrap_or(4096); // up to 8192 (log-scaling limit)
    let max_tokens: usize = std::env::var("XI_MAX_TOKENS").ok().and_then(|v| v.parse().ok()).unwrap_or(64); // widest forward pass (prefill chunk), up to 1024
    let mut e = Engine::new(&dir, max_ctx, max_tokens).expect("engine");
    eprintln!("load {:.1}s", t0.elapsed().as_secs_f64());
    e.reset();
    if let Some(i) = a.iter().position(|x| x == "--batch") {
        // greedy generation of n new tokens for every prompt of a file (one prompt per line, "\\n" = newline, "\\\\" = backslash); output blocks
        // "=====BEGIN <i>" / text / "=====END" on stdout.  Used by the quality benchmarks (GSM8K / MMLU / code), one model load for all prompts.
        let text = std::fs::read_to_string(&a[i + 1]).unwrap();
        for (pi, line) in text.lines().enumerate() {
            let prompt = line.replace("\\n", "\n").replace("\\\\", "\\");
            let pids: Vec<i32> = tok.encode(prompt.as_str(), false).unwrap().get_ids().iter().map(|&x| x as i32).collect();
            e.reset();
            let mut cur = e.prefill(&pids).unwrap();
            let mut out = vec![cur];
            for _ in 1..n { cur = e.forward(&[cur], false, true).unwrap()[0]; out.push(cur); if e.pending() > 128 { e.discard_pending(); } }
            println!("=====BEGIN {pi}\n{}\n=====END", tok.decode(&out.iter().map(|&x| x as u32).collect::<Vec<_>>(), false).unwrap());
        }
        if let Ok(p) = std::env::var("XIK_ROUTE_DUMP") { e.route_dump(&p).unwrap(); }
        return;
    }
    // Teacher-forced logits study (approximate-mode research).  --tf g BASE: greedy-generate n tokens with the current engine
    // configuration, store ids + full logits.  --tf r BASE: replay the stored ids through the current configuration (e.g.
    // XIK_PASSES=2) and compare its logits with the stored ones (draft = this run, target = stored).
    if a.iter().any(|x| x == "--time-verify") {
        // wall time of verify(T)+commit(1) vs plain forward(1): cost model inputs for speculative decoding
        let c0 = e.prefill(&ids).unwrap();
        for &t in &[1usize, 2, 3, 5, 8, 9, 12, 17, 24, 32] {
            let blk: Vec<i32> = std::iter::repeat(c0).take(t).collect();
            let mut v = vec![];
            for r in 0..12 {
                let t0 = Instant::now();
                if t == 1 { e.forward(&blk, false, true).unwrap(); } else { e.verify(&blk).unwrap(); e.commit(1).unwrap(); }
                if e.pending() > 128 { e.discard_pending(); }
                if r > 1 { v.push(t0.elapsed().as_secs_f64() * 1e3); }
            }
            v.sort_by(|a, b| a.partial_cmp(b).unwrap());
            eprintln!("TV T={t:2} median {:.2} ms (min {:.2})", v[v.len() / 2], v[0]);
        }
        return;
    }
    if let Some(i) = a.iter().position(|x| x == "--trace-dump") {
        // teacher-forced pass over BASE.ids; writes the residual stream after visits 29..41 (input of visit 30 .. output of visit 41,
        // i.e. the 12 layers of pass 3) for every token: f32 [token][13][2304]
        use std::io::Write;
        let base = a[i + 1].clone();
        let outp = a[i + 2].clone();
        let txt = std::fs::read_to_string(format!("{base}.ids")).unwrap();
        let mut ls = txt.lines();
        let _plen: usize = ls.next().unwrap().parse().unwrap();
        let all: Vec<i32> = ls.next().unwrap().split(',').map(|x| x.parse().unwrap()).collect();
        let nmax = n.min(all.len());
        let mut f = std::io::BufWriter::new(std::fs::File::create(&outp).unwrap());
        let mut buf = vec![0f32; 48 * 32 * 2304];
        let mut pos = 0;
        while pos < nmax {
            let t = 32.min(nmax - pos);
            e.set_trace(buf.as_mut_ptr());
            e.forward(&all[pos..pos + t], false, false).unwrap();
            e.set_trace(std::ptr::null_mut());
            if e.pending() > 128 { e.discard_pending(); }
            for tk in 0..t {
                for vi in 29..42 {
                    let off = (vi * t + tk) * 2304;
                    let bytes: Vec<u8> = buf[off..off + 2304].iter().flat_map(|x| x.to_le_bytes()).collect();
                    f.write_all(&bytes).unwrap();
                }
            }
            pos += t;
        }
        eprintln!("trace-dump {} tokens", nmax);
        return;
    }
    if let Some(i) = a.iter().position(|x| x == "--free") {
        // free-running greedy generation of n tokens compared with the stored reference ids (BASE.ids)
        let base = a[i + 1].clone();
        let txt = std::fs::read_to_string(format!("{base}.ids")).unwrap();
        let mut ls = txt.lines();
        let plen: usize = ls.next().unwrap().parse().unwrap();
        let all: Vec<i32> = ls.next().unwrap().split(',').map(|x| x.parse().unwrap()).collect();
        let refg = &all[plen..];
        let mut cur = e.prefill(&all[..plen]).unwrap();
        let mut out = vec![cur];
        for _ in 1..n.min(refg.len()) { cur = e.forward(&[cur], false, true).unwrap()[0]; out.push(cur); if e.pending() > 128 { e.discard_pending(); } }
        let first = out.iter().zip(refg.iter()).position(|(x, y)| x != y).unwrap_or(out.len());
        let same = out.iter().zip(refg.iter()).filter(|(x, y)| x == y).count();
        eprintln!("FREE n={} first_divergence={} positionwise_match={:.3}", out.len(), first, same as f64 / out.len() as f64);
        println!("{}", tok.decode(&out.iter().map(|&x| x as u32).collect::<Vec<_>>(), false).unwrap());
        return;
    }
    if let Some(i) = a.iter().position(|x| x == "--tf") {
        use std::io::{Read, Write};
        let mode = a[i + 1].clone();
        let base = a[i + 2].clone();
        let v = xeinkling::engine::VOCAB_U;
        let lsm = |l: &[f32]| -> (f64, Vec<f64>) {
            let m = l.iter().cloned().fold(f32::MIN, f32::max) as f64;
            let z: f64 = l.iter().map(|&x| (x as f64 - m).exp()).sum();
            let lz = m + z.ln();
            (lz, vec![])
        };
        if mode == "g" {
            let mut lf = std::io::BufWriter::new(std::fs::File::create(format!("{base}.logits")).unwrap());
            e.prefill(&ids[..ids.len() - 1]).unwrap();
            let mut cur = e.forward(&[*ids.last().unwrap()], true, true).unwrap()[0];
            let mut out = vec![];
            for _ in 0..n {
                let bytes: Vec<u8> = e.logits[..v].iter().flat_map(|x| x.to_le_bytes()).collect();
                lf.write_all(&bytes).unwrap();
                out.push(cur);
                cur = e.forward(&[cur], true, true).unwrap()[0];
                if e.pending() > 128 { e.discard_pending(); }
            }
            let mut f = std::fs::File::create(format!("{base}.ids")).unwrap();
            writeln!(f, "{}", ids.len()).unwrap();
            writeln!(f, "{}", ids.iter().chain(out.iter()).map(|x| x.to_string()).collect::<Vec<_>>().join(",")).unwrap();
            eprintln!("generated {} tokens", out.len());
            return;
        }
        let txt = std::fs::read_to_string(format!("{base}.ids")).unwrap();
        let mut ls = txt.lines();
        let plen: usize = ls.next().unwrap().parse().unwrap();
        let all: Vec<i32> = ls.next().unwrap().split(',').map(|x| x.parse().unwrap()).collect();
        let gtok = &all[plen..];
        let nn = gtok.len().min(n);
        let mut lf = std::io::BufReader::new(std::fs::File::open(format!("{base}.logits")).unwrap());
        e.prefill(&all[..plen - 1]).unwrap();
        e.forward(&[all[plen - 1]], true, false).unwrap();
        let (mut t1, mut t5a, mut t5b, mut klsum) = (0usize, 0usize, 0usize, 0f64);
        let mut flags = String::new();
        let mut marg: Vec<(f64, bool)> = vec![];
        let mut buf = vec![0u8; v * 4];
        let mut tl = vec![0f32; v];
        for step in 0..nn {
            lf.read_exact(&mut buf).unwrap();
            for (j, c) in buf.chunks_exact(4).enumerate() { tl[j] = f32::from_le_bytes([c[0], c[1], c[2], c[3]]); }
            let dl = &e.logits[..v];
            let am = |l: &[f32]| l.iter().enumerate().fold((0usize, f32::MIN), |b, (i, &x)| if x > b.1 { (i, x) } else { b });
            let top = |l: &[f32], k: usize| { let mut ix: Vec<usize> = (0..v).collect(); ix.select_nth_unstable_by(k, |&a, &b| l[b].partial_cmp(&l[a]).unwrap()); ix.truncate(k); ix };
            let (ta, tv) = am(&tl);
            let (da, _) = am(dl);
            let t5 = top(&tl, 5);
            let d5 = top(dl, 5);
            let ok = ta == da;
            if ok { t1 += 1; }
            if t5.contains(&da) { t5a += 1; }
            if d5.contains(&ta) { t5b += 1; }
            flags.push(if ok { '1' } else { '0' });
            // target second-best for margin
            let second = tl.iter().enumerate().filter(|(i, _)| *i != ta).fold(f32::MIN, |m, (_, &x)| m.max(x));
            marg.push(((tv - second) as f64, ok));
            // KL(target || draft)
            let (lzt, _) = lsm(&tl);
            let (lzd, _) = lsm(dl);
            let mut kl = 0f64;
            for j in 0..v { let lp = tl[j] as f64 - lzt; let lq = dl[j] as f64 - lzd; let p = lp.exp(); if p > 1e-12 { kl += p * (lp - lq); } }
            klsum += kl;
            if step + 1 < nn { e.forward(&[gtok[step]], true, false).unwrap(); if e.pending() > 128 { e.discard_pending(); } }
        }
        let nf = nn as f64;
        // consecutive-agreement run lengths (accepted-draft-length distribution for K = infinity)
        let mut runs = vec![0usize; 18];
        let mut cur = 0usize;
        for ch in flags.chars() { if ch == '1' { cur += 1; } else { runs[cur.min(17)] += 1; cur = 0; } }
        runs[cur.min(17)] += 1;
        marg.sort_by(|a, b| a.0.partial_cmp(&b.0).unwrap());
        let q = |f: f64| marg[((marg.len() - 1) as f64 * f) as usize].0;
        let hi: Vec<&(f64, bool)> = marg.iter().filter(|m| m.0 >= 2.0).collect();
        eprintln!("TF n={nn} top1 {:.3} | draft-top1 in target-top5 {:.3} | target-top1 in draft-top5 {:.3} | KL(t||d) {:.4} nats/token", t1 as f64 / nf, t5a as f64 / nf, t5b as f64 / nf, klsum / nf);
        eprintln!("TF margin(target top1-top2) quantiles 10/50/90 = {:.2}/{:.2}/{:.2}; margin>=2.0: {} tokens, agree {:.3}", q(0.1), q(0.5), q(0.9), hi.len(), hi.iter().filter(|m| m.1).count() as f64 / hi.len().max(1) as f64);
        eprintln!("TF runs (consecutive agreeing tokens before a miss, 0..17+): {:?}", runs);
        std::fs::write(format!("{base}.agree"), flags).unwrap();
        return;
    }
    if let Some(i) = a.iter().position(|x| x == "--profile-cycles") {
        let k: usize = a[i + 1].parse().unwrap();
        let cyc: usize = a[i + 2].parse().unwrap();
        eprintln!("{}", xeinkling::spec::profile_cycles(&mut e, &ids, cyc, k).unwrap());
        return;
    }
    if a.iter().any(|x| x == "--bench-submit") {
        let c0 = e.prefill_drafting(&ids).unwrap();
        let mut cur = c0;
        for _ in 0..8 { cur = e.forward(&[cur], false, true).unwrap()[0]; }
        e.prof(false);
        let n = 60;
        let before = e.prof_us();
        let t = Instant::now();
        for _ in 0..n { cur = e.forward(&[cur], false, true).unwrap()[0]; }
        let wall = t.elapsed().as_secs_f64() * 1e3 / n as f64;
        let after = e.prof_us();
        if let Ok(p) = std::env::var("XIK_ROUTE_DUMP") { e.route_dump(&p).unwrap(); }
        if let Ok(p) = std::env::var("XIK_TANH_DUMP") { e.tanh_dump(&p).unwrap(); }
        eprintln!("T=1 step: wall {:.2} ms | host submit finished at {:.2} ms | complete at {:.2} ms (in-forward timers)", wall, (after[14] - before[14]) / n as f64 / 1e3, (after[15] - before[15]) / n as f64 / 1e3);
        return;
    }
    if a.iter().any(|x| x == "--step-timeline") {
        // GPU timeline of T=1 decode steps (needs XIK_PROFILE=1): kernels, sum of kernel durations, GPU span, idle inside the span, wall per step
        let c0 = e.prefill_drafting(&ids).unwrap();
        let mut cur = c0;
        for _ in 0..8 { cur = e.forward(&[cur], false, true).unwrap()[0]; }
        let n = 24;
        e.prof_rec(true);
        let mut walls = vec![];
        for i in 0..n {
            e.prof_tag(i);
            let t = Instant::now();
            cur = e.forward(&[cur], false, true).unwrap()[0];
            walls.push(t.elapsed().as_secs_f64() * 1e3);
        }
        let seg = e.prof_segments();
        e.prof_rec(false);
        let (mut k, mut sum, mut span, mut gaps) = (0f64, 0f64, 0f64, 0f64);
        let mut prev_end = None;
        for sg in &seg {
            k += sg[1]; sum += sg[2]; span += sg[3];
            if let Some(pe) = prev_end { gaps += sg[4] - pe; }
            prev_end = Some(sg[5]);
        }
        let m = seg.len() as f64;
        let wall = walls.iter().sum::<f64>() / n as f64;
        eprintln!("STEP T=1 ({} steps): kernels/step {:.0} | sum of kernel durations {:.3} ms | GPU span {:.3} ms (idle inside span {:.3} ms) | gap between steps {:.3} ms | wall/step {:.3} ms",
            seg.len(), k / m, sum / m / 1e3, span / m / 1e3, (span - sum) / m / 1e3, gaps / (m - 1.0) / 1e3, wall);
        return;
    }
    if a.iter().any(|x| x == "--bench-prefill") {
        // time per forward pass of T new tokens (plain forward, state reset between sizes)
        let tl: Vec<usize> = std::env::var("XIK_BENCH_TS").ok().map(|v| v.split(',').map(|x| x.parse().unwrap()).collect()).unwrap_or(vec![1usize, 2, 4, 8, 16, 32, 64]);
        let nrep: usize = std::env::var("XIK_BENCH_REPS").ok().map(|v| v.parse().unwrap()).unwrap_or(5);
        for t in tl {
            let toks: Vec<i32> = (0..t as i32).map(|i| 1000 + i * 37).collect();
            e.reset();
            e.forward(&toks, false, true).unwrap(); // warm-up
            let mut v = vec![];
            // XIK_BENCH_VERIFY=1: time speculative verify passes (exact mode) after a 16-token context, dropped with commit(0)
            let ver = std::env::var("XIK_BENCH_VERIFY").is_ok();
            if ver { e.reset(); e.forward(&toks[..1], false, true).unwrap(); let _ = e.verify(&toks).unwrap(); e.commit(0).unwrap(); }
            for _ in 0..nrep {
                if ver {
                    let t0 = Instant::now();
                    let _ = e.verify(&toks).unwrap();
                    v.push(t0.elapsed().as_secs_f64() * 1e3);
                    e.commit(0).unwrap();
                    continue;
                }
                e.reset();
                let t0 = Instant::now();
                e.forward(&toks, false, true).unwrap();
                v.push(t0.elapsed().as_secs_f64() * 1e3);
            }
            v.sort_by(|a, b| a.partial_cmp(b).unwrap());
            eprintln!("T={t:3}: {:7.1} ms per pass = {:6.2} ms/token = {:7.0} tok/s", v[v.len() / 2], v[v.len() / 2] / t as f64, t as f64 / v[v.len() / 2] * 1e3);
        }
        return;
    }
    if let Some(i) = a.iter().position(|x| x == "--loop-pass") {
        // repeat one T-token pass many times (for VTune): xi-run <dir> x 1 --loop-pass T N
        let t: usize = a[i + 1].parse().unwrap();
        let nn: usize = a[i + 2].parse().unwrap();
        let toks: Vec<i32> = (0..t as i32).map(|i| 1000 + i * 37).collect();
        for _ in 0..nn {
            e.reset();
            e.forward(&toks, false, true).unwrap();
        }
        return;
    }
    if a.iter().any(|x| x == "--test-ctl") { e.test_ctl().unwrap(); return; }
    if a.iter().any(|x| x == "--bench-w3") {
        // W3A16 formats: expert-like shapes (8 experts worth of rows), cold weights.  fmt 0 plain, 1 split 2+1, 2 bitplanes, 3 pre-permuted.
        for (name, rows, k) in [("w13 8x2304x2304", 8 * 2304, 2304), ("w2  8x2304x1152", 8 * 2304, 1152)] {
            for gs in [64, 128] {
                for fmt in 0..4 {
                    let ksd = 9;
                    let (us, err) = e.bench_w3(rows, k, fmt, ksd, gs, 200, true).unwrap();
                    let bytes = rows as f64 * k as f64 * 3.0 / 8.0 + rows as f64 * (k / gs) as f64 * 2.0;
                    eprintln!("W3A16 {name} fmt {fmt} gs {gs}: {us:8.1} us {:7.2} MB {:6.1} GB/s  max rel err {err:.2e}", bytes / 1e6, bytes / us / 1e3);
                }
            }
        }
        return;
    }
    if a.iter().any(|x| x == "--bench-w4") {
        for (name, rows, k, ksd) in [("q   3072x2304", 3072, 2304, 12), ("k   1024x2304", 1024, 2304, 12), ("wo  2304x3072", 2304, 3072, 16), ("gate3072x2304", 3072, 2304, 12), ("head201024x2304", 201024, 2304, 12)] {
            for kd in [ksd] {
                let (us, err) = e.bench_w4(rows, k, kd, 300, true).unwrap();
                let bytes = rows as f64 * k as f64 / 2.0 + rows as f64 * (k / 64) as f64 * 2.0;
                eprintln!("W4A16 {name} KSD={kd}: {us:8.1} us  {:6.2} MB  {:6.1} GB/s  max rel err vs host {err:.2e}", bytes / 1e6, bytes / us / 1e3);
            }
        }
        return;
    }
    if a.iter().any(|x| x == "--probe-dpas") { e.probe_dpas(); return; }
    if a.iter().any(|x| x == "--bench-launch") {
        eprintln!("empty kernel      : {:.2} us/launch (back to back, in-order queue)", e.bench_launch(4000, 1));
        eprintln!("1-WG rmsnorm (T=1): {:.2} us/launch", e.bench_launch(4000, 0));
        return;
    }
    if a.iter().any(|x| x == "--layout") {
        let ls: Vec<i32> = std::env::var("XIK_LAYOUT_LAYERS").ok().map(|v| v.split(',').map(|x| x.parse().unwrap()).collect()).unwrap_or((0..24).collect());
        for l in ls { e.layout_report(l); }
        return;
    }
    if a.iter().any(|x| x == "--bench-dense") {
        let names = ["q   (3072x2304)", "k   (1024x2304)", "v   (1024x2304)", "r   ( 384x2304)", "gate(3072x2304)", "wo  (2304x3072)", "head(201024x2304)", "fused launch (q,r,sink,gate,k,v)"];
        let dtl: Vec<usize> = std::env::var("XIK_BENCH_TLIST").ok().map(|v| v.split(',').map(|x| x.parse().unwrap()).collect()).unwrap_or(vec![1, 8]);
        let dw: Vec<i32> = std::env::var("XIK_BENCH_WHICH").ok().map(|v| v.split(',').map(|x| x.parse().unwrap()).collect()).unwrap_or((0..8).collect());
        let diters: i32 = std::env::var("XIK_BENCH_ITERS").ok().map(|v| v.parse().unwrap()).unwrap_or(300);
        for &t in &dtl {
            for &w in &dw {
                let (us, by, f8) = e.bench_dense(w, t as i32, diters).unwrap();
                eprintln!("T={t} {:34} {}: {:8.1} us  {:8.2} MB  = {:6.1} GB/s  (floor @456: {:7.1} us)", names[w as usize], if f8 { "fp8 " } else { "bf16" }, us, by / 1e6, by / us / 1e3, by / 456e3);
            }
        }
        return;
    }
    if a.iter().any(|x| x == "--bench-fp8") {
        // cold MXFP8 expert kernel (layers 20-23): T tokens x 8 experts
        for t in [1usize, 8] {
            for kind in 0..2 {
                let (us, by) = e.bench_moe(20, kind, 0, t as i32, 200).unwrap();
                eprintln!("T={t} {} : {:7.1} us  {:6.1} MB  = {:6.1} GB/s", if kind == 0 { "w13" } else { "w2 " }, us, by / 1e6, by / us / 1e3);
            }
        }
        return;
    }
    if a.iter().any(|x| x == "--bench-fp4var") {
        let iters: i32 = std::env::var("XIK_BENCH_ITERS").ok().map(|v| v.parse().unwrap()).unwrap_or(2000);
        let rot: i32 = std::env::var("XIK_BENCH_ROT").ok().map(|v| v.parse().unwrap()).unwrap_or(20);
        let names = ["A dpas-only", "B load+dpas", "C load+unpack+dpas", "D load+unpack+scale+dpas", "D+desc/amax", "D+desc+st.uc", "D+st.uc", "B+st.uc", "C+st.uc"];
        let nv: i32 = std::env::var("XIK_BENCH_NVAR").ok().map(|v| v.parse().unwrap()).unwrap_or(4);
        for rep in 0..3 {
            for var in 0..nv {
                for na in [1, 2, 4, 8] {
                    if var >= 4 && na != 1 { continue; }
                    let (us, dur) = e.bench_fp4var(var, na, rot, iters).unwrap();
                    eprintln!("FP4VAR rep{rep} {} NA={na} rot={rot}: wall {:7.2} us  gpu {:7.2} us", names[var as usize], us, dur);
                }
            }
        }
        return;
    }
    if a.iter().any(|x| x == "--moe-split") {
        // XIK_MGPU=1: one MoE sub-layer token-split over two GPUs (see xik_moe_split_bench); XI_SPLIT_LAYERS, XI_SPLIT_TS, XI_SPLIT_HS (fractions of T in 1/8), XI_SPLIT_REPS, XI_SPLIT_TILE
        let layers: Vec<i32> = std::env::var("XI_SPLIT_LAYERS").ok().map(|v| v.split(',').map(|x| x.parse().unwrap()).collect()).unwrap_or(vec![7, 21]);
        let ts: Vec<i32> = std::env::var("XI_SPLIT_TS").ok().map(|v| v.split(',').map(|x| x.parse().unwrap()).collect()).unwrap_or(vec![32, 64, 128, 256]);
        let hs: Vec<i32> = std::env::var("XI_SPLIT_HS").ok().map(|v| v.split(',').map(|x| x.parse().unwrap()).collect()).unwrap_or(vec![1, 2, 3, 4]);
        let reps: i32 = std::env::var("XI_SPLIT_REPS").ok().map(|v| v.parse().unwrap()).unwrap_or(30);
        let tile: i32 = std::env::var("XI_SPLIT_TILE").ok().map(|v| v.parse().unwrap()).unwrap_or(16);
        for &l in &layers { for &t in &ts { for &h8 in &hs {
            let h = (t * h8 / 8).max(1);
            let (o, mm) = e.moe_split_bench(l, t, h, reps, tile).unwrap();
            eprintln!("SPLIT layer {l} T={t} h={h}: one GPU {:7.1} us | split wall {:7.1} us | GPU0 alone({}) {:7.1} | GPU1 alone({}) {:7.1} | relay in {:6.1} out {:6.1} | bit mismatches {mm}", o[0], o[1], t - h, o[2], h, o[3], o[4], o[5]);
        } } }
        return;
    }
    if a.iter().any(|x| x == "--bench-moe") {
        let tl: Vec<i32> = std::env::var("XIK_BENCH_TLIST").ok().map(|v| v.split(',').map(|x| x.parse().unwrap()).collect()).unwrap_or(vec![1, 8]);
        let cfgs: Vec<i32> = std::env::var("XIK_BENCH_CFGS").ok().map(|v| v.split(',').map(|x| x.parse().unwrap()).collect()).unwrap_or(vec![0, 1, 2, 3]);
        let kinds: Vec<i32> = std::env::var("XIK_BENCH_KINDS").ok().map(|v| v.split(',').map(|x| x.parse().unwrap()).collect()).unwrap_or(vec![0, 1]);
        let iters: i32 = std::env::var("XIK_BENCH_ITERS").ok().map(|v| v.parse().unwrap()).unwrap_or(200);
        for &t in &tl {
            for &kind in &kinds {
                for &cfg in &cfgs {
                    let mut v = vec![];
                    for layer in [0, 7, 13] {
                        let (us, by) = e.bench_moe(layer, kind, cfg, t, iters).unwrap();
                        v.push((us, by));
                    }
                    let us = v.iter().map(|x| x.0).sum::<f64>() / 3.0;
                    let by = v[0].1;
                    eprintln!("T={t} {} cfg{cfg}: {:7.1} us  {:6.1} MB  = {:6.1} GB/s", if kind == 0 { "w13" } else { "w2 " }, us, by / 1e6, by / us / 1e3);
                }
            }
        }
        return;
    }
    if a.iter().any(|x| x == "--mem") {
        let m = e.mem();
        let g = |x: u64| x as f64 / (1u64 << 30) as f64;
        eprintln!("weights(llm)     {:7.2} GiB", g(m[0]));
        eprintln!("drafter+fold     {:7.2} GiB", g(m[1]));
        eprintln!("target KV        {:7.2} GiB  (max_ctx 4096)", g(m[2]));
        eprintln!("drafter KV       {:7.2} GiB", g(m[3]));
        eprintln!("conv/saved state {:7.2} GiB", g(m[4]));
        eprintln!("all allocations  {:7.2} GiB  => workspace {:.2} GiB", g(m[5]), g(m[5].saturating_sub(m[0] + m[1] + m[2] + m[3] + m[4])));
        eprintln!("driver free {:.2} GiB of {:.2} GiB", g(m[6]), g(m[7]));
        return;
    }
    if let Some(i) = a.iter().position(|x| x == "--oracle") {
        // per-position DSpark / copy proposals along the plain greedy output (offline scheduler simulation and oracle bound)
        let max_copy: usize = std::env::var("XI_MAX_COPY").ok().and_then(|v| v.parse().ok()).unwrap_or(63);
        let o = xeinkling::spec::oracle_trace(&mut e, &ids, n, max_copy, &a[i + 1]).unwrap();
        if let Ok(pth) = std::env::var("XI_DUMP_PLAIN") { std::fs::write(pth, o.iter().map(|x| x.to_string()).collect::<Vec<_>>().join(",")).unwrap(); }
        return;
    }
    if let Some(i) = a.iter().position(|x| x == "--verify-timeline") {
        // per-kernel GPU timeline (needs XIK_PROFILE=1) of one verify pass per width; dump to <prefix>.T<w>.tl (tag, start us, end us, kernel name)
        let pre = std::env::var("XI_TL_PREFIX").unwrap_or("tl".into());
        let c0 = e.prefill_drafting(&ids).unwrap();
        let mut cur = c0;
        for _ in 0..4 { cur = e.forward(&[cur], false, true).unwrap()[0]; }
        for w in a[i + 1].split(',').map(|x| x.parse::<usize>().unwrap()) {
            let blk: Vec<i32> = if w <= 1 { vec![cur] } else { ids[ids.len() - w..].to_vec() };
            if w == 0 { e.ingest_pending().unwrap(); }
            for rep in 0..2 {
                unsafe { std::env::set_var("XIK_TL_DUMP", format!("{pre}.T{w}.tl")); }
                e.prof_rec(true); e.prof_tag(0);
                if w == 0 { e.draft(cur).unwrap(); } else if w == 1 { cur = e.forward(&blk, false, true).unwrap()[0]; } else { e.verify(&blk).unwrap(); e.commit(1).unwrap(); }
                let seg = e.prof_segments(); e.prof_rec(false); if w != 0 { e.discard_pending(); }
                if rep == 1 { eprintln!("T={w}: {} kernels, sum of kernel durations {:.3} ms, GPU span {:.3} ms", seg[0][1], seg[0][2] / 1e3, seg[0][3] / 1e3); }
            }
        }
        return;
    }
    if let Some(i) = a.iter().position(|x| x == "--width-profile") {
        let w: Vec<usize> = a[i + 1].split(',').map(|x| x.parse().unwrap()).collect();
        let reps: usize = std::env::var("XI_WIDTH_REPS").ok().and_then(|v| v.parse().ok()).unwrap_or(5);
        eprint!("{}", xeinkling::spec::width_profile(&mut e, &ids, &w, reps).unwrap());
        return;
    }
    if a.iter().any(|x| x == "--cost-profile") {
        eprint!("{}", xeinkling::spec::cost_profile(&mut e, &ids).unwrap());
        return;
    }
    if let Some(i) = a.iter().position(|x| x == "--bench") {
        let reps: usize = a[i + 1].parse().unwrap();
        let spec = a.iter().any(|x| x == "--dspark" || x == "--hybrid");
        let hybrid = a.iter().any(|x| x == "--hybrid");
        let blk: usize = a.iter().position(|x| x == "--block").map(|i| a[i + 1].parse().unwrap()).unwrap_or(8);
        let mut v = vec![];
        let mut vd = vec![]; // decode-only
        let mut pf = vec![];
        for rep in 0..=reps {
            e.reset();
            let t1 = Instant::now();
            let (toks, tpre) = if hybrid {
                // XI_MAX_COPY=0: DSpark only; XI_NO_DSPARK=1: prompt copy only; XI_NEARTIE=tau: near-tie fallback (spec.rs)
                let max_copy: usize = std::env::var("XI_MAX_COPY").ok().and_then(|v| v.parse().ok()).unwrap_or(63);
                let use_dspark = std::env::var("XI_NO_DSPARK").map(|v| v != "1").unwrap_or(true);
                let (o, _st, hs) = xeinkling::spec::generate_hybrid(&mut e, &ids, n, blk, max_copy, use_dspark).unwrap();
                if rep == reps {
                    eprintln!("{}", hs.copy_diag.report("copy  "));
                    eprintln!("{}", hs.dspark_diag.report("dspark"));
                    eprintln!("plain: rounds {} | copy rounds {} | dspark rounds {}", hs.plain.rounds, hs.copy.rounds, hs.dspark.rounds);
                    eprintln!("accepted: copy {} dspark {} | near-tie fallbacks {} (T=1 changed the token {}, accepted tokens given up {}, {:.1} ms)", hs.copy_diag.acc_sum, hs.dspark_diag.acc_sum, hs.fallbacks, hs.fallback_changed, hs.fallback_lost, hs.fallback_secs * 1e3);
                    if let Ok(pth) = std::env::var("XI_DUMP_HYB") { std::fs::write(pth, o.iter().map(|x| x.to_string()).collect::<Vec<_>>().join(",")).unwrap(); }
                }
                (o.len(), hs.prefill_secs)
            } else if spec {
                (xeinkling::spec::generate_dspark(&mut e, &ids, n, blk).unwrap().0.len(), 0.0)
            } else {
                let tp = Instant::now();
                let mut cur = e.prefill(&ids).unwrap();
                let tpre = tp.elapsed().as_secs_f64();
                let mut po = vec![cur];
                for _ in 1..n { cur = e.forward(&[cur], false, true).unwrap()[0]; po.push(cur); if e.pending() > 128 { e.discard_pending(); } }
                if rep == reps { if let Ok(pth) = std::env::var("XI_DUMP_PLAIN") { std::fs::write(pth, po.iter().map(|x| x.to_string()).collect::<Vec<_>>().join(",")).unwrap(); } }
                (n, tpre)
            };
            let t = t1.elapsed().as_secs_f64();
            if rep > 0 { v.push(toks as f64 / t); vd.push(toks as f64 / (t - tpre).max(1e-6)); pf.push(tpre); } // first run = warm-up
        }
        v.sort_by(|a, b| a.partial_cmp(b).unwrap());
        vd.sort_by(|a, b| a.partial_cmp(b).unwrap());
        pf.sort_by(|a, b| a.partial_cmp(b).unwrap());
        if let Ok(p) = std::env::var("XIK_TANH_DUMP") { e.tanh_dump(&p).unwrap(); }
        if let Ok(p) = std::env::var("XIK_ACT_STATS_DUMP") { e.actstats_dump(&p).unwrap(); }
        eprintln!("{} {n} tok x{reps}: median {:.2} min {:.2} max {:.2} tok/s (wall, prefill included) | decode-only median {:.2} | prefill {} tok {:.0} ms", if hybrid { "hybrid" } else if spec { "dspark" } else { "plain" }, v[v.len() / 2], v[0], v[v.len() - 1], vd[vd.len() / 2], ids.len(), pf[pf.len() / 2] * 1e3);
        return;
    }
    if a.iter().any(|x| x == "--hybrid") {
        let t1 = Instant::now();
        let (out, st, hs) = xeinkling::spec::generate_hybrid(&mut e, &ids, n, 8, 31, true).unwrap();
        let t = t1.elapsed().as_secs_f64();
        println!("{}", tok.decode(&out.iter().map(|&x| x as u32).collect::<Vec<_>>(), false).unwrap());
        eprintln!("hybrid: {n} tok in {t:.2}s = {:.2} tok/s | {hs:?} accepted {}", n as f64 / t, st.accepted);
        return;
    }
    if a.iter().any(|x| x == "--dspark") {
        let blk: usize = a.iter().position(|x| x == "--block").map(|i| a[i + 1].parse().unwrap()).unwrap_or(8);
        let t1 = Instant::now();
        let (out, st) = xeinkling::spec::generate_dspark(&mut e, &ids, n, blk).unwrap();
        let t = t1.elapsed().as_secs_f64();
        println!("{}", tok.decode(&out.iter().map(|&x| x as u32).collect::<Vec<_>>(), false).unwrap());
        eprintln!("ids {:?}", &out[..out.len().min(16)]);
        eprintln!("dspark: {n} tok in {t:.2}s = {:.2} tok/s | accept {:.2}/cycle {st:?}", n as f64 / t, st.accepted as f64 / st.cycles.max(1) as f64);
        return;
    }
    if a.iter().any(|x| x == "--spec") {
        let mut d = xeinkling::spec::LookupDrafter { ngram: 3 };
        let t1 = Instant::now();
        let (out, st) = xeinkling::spec::generate(&mut e, &mut d, &ids, n, 8).unwrap();
        let t = t1.elapsed().as_secs_f64();
        println!("{}", tok.decode(&out.iter().map(|&x| x as u32).collect::<Vec<_>>(), false).unwrap());
        eprintln!("ids {:?}", &out[..out.len().min(16)]);
        eprintln!("spec: {n} tok in {t:.2}s = {:.2} tok/s | {st:?}", n as f64 / t);
        return;
    }
    if a.iter().any(|x| x == "--prof-verify") {
        let c0 = e.prefill_drafting(&ids).unwrap();
        let blk: Vec<i32> = std::iter::once(c0).chain(std::iter::repeat(c0).take(7)).collect();
        e.verify(&blk).unwrap();
        e.commit(1).unwrap();
        e.prof(true);
        let _ = e.verify(&blk).unwrap();
        let us = e.prof_us();
        let names = ["mix", "norm", "gemv_attn", "kv", "attn", "wo", "conv", "route", "w13", "w2", "loop", "head", "misc"];
        let tot: f64 = us.iter().sum();
        for (i, n) in names.iter().enumerate() { eprintln!("{:10} {:8.0} us", n, us[i]); }
        eprintln!("total {tot:.0} us (8-token verify, synchronised per phase)");
        return;
    }
    let t1 = Instant::now();
    let mut cur = e.prefill(&ids).unwrap();
    let tp = t1.elapsed().as_secs_f64();
    let mut out = vec![cur];
    let t2 = Instant::now();
    for _ in 1..n {
        cur = e.forward(&[cur], false, true).unwrap()[0];
        out.push(cur);
        if e.pending() > 128 { e.discard_pending(); }
    }
    let td = t2.elapsed().as_secs_f64();
    let text = tok.decode(&out.iter().map(|&x| x as u32).collect::<Vec<_>>(), false).unwrap();
    println!("{text}");
    eprintln!("ids {:?}", &out[..out.len().min(16)]);
    eprintln!("prefill {} tok {:.3}s | decode {:.2} tok/s", ids.len(), tp, (n - 1) as f64 / td);
}
