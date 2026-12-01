//! Adaptive speculative scheduler (XI_SCHED=new, the default; XI_SCHED=old = the controller up to commit 4510fb7).
//!
//! Each round picks plain / copy(K) / DSpark from information available before any candidate is generated (no source is run just to
//! compare it), maximising expected committed tokens per second:
//!  * costs: plain step (EMA of measured steps), verify(T) + commit for T = 2..64 (`VR_SHAPE`, measured, scaled online per width class),
//!    draft + ingest (EMA);
//!  * copy: survival curves P(accepted >= j) per suffix-match bucket (3, 4, 5, 6-8, 9-11, >= 12: P(accepted >= 1) 0.61 .. 0.98 on the
//!    tuning traces), checkpoints 1,2,4,8,16,32,64 learned online from censored rounds (posterior mean); K <= 63 maximises E[1 + acc] / cost;
//!  * DSpark gate: the realised speed of DSpark rounds relative to plain (EMA): draft while it is above 0.9; otherwise probe once every
//!    8 committed tokens (2 where the target's mean top-1 / top-2 logit margin over the last 4 rows is >= 8), no probes where that margin is
//!    < 5 (low target confidence: the drafter is rarely right there), and the gap doubles (up to 4x) after each losing probe;
//!  * DSpark length: after drafting, the drafter's top-1 probabilities, calibrated online (P(accepted | previous accepted, probability bin)),
//!    give P(accepted >= j); K in 0..=7 (0 = drop the draft, plain step) maximises the round's expected speed.
//! Alternatives kept for the comparison in docs section 28: XI_SCHED_EXPLORE=ts (Thompson sampling of the copy curves), XI_SCHED_GATE=ts
//! (Thompson sampling of the DSpark net gain), XI_SCHED_CTX=0 (one copy curve, no context), XI_SCHED_TRIM=0 (always verify 7 drafts),
//! XI_SCHED_TRIMOBJ=net (E[committed] - cost / t_plain), XI_SCHED_MARGIN=1 (gate on the realised speed per margin bin),
//! XI_SCHED_MPROBE=0 XI_SCHED_GGAPHI=0 (no margin), XI_SCHED_BUDGET (loss guard), XI_SCHED_CLOW (margin asked of short-match copies).
//! All proposals are verified by the target: the output is plain greedy decoding whatever this policy decides.
use crate::spec::{Policy, RoundInfo, RoundRec};

/// Survival curve P(accepted >= j) at checkpoints, as a chain of conditional probabilities with decayed Beta counts.
#[derive(Clone)]
struct Surv {
    cp: Vec<usize>,    // checkpoints j_0 < j_1 < ... (j_0 = 1)
    prior: Vec<f64>,   // prior conditional P(acc >= j_m | acc >= j_{m-1})
    hit: Vec<f64>,
    tri: Vec<f64>,
}
const PRIOR_W: f64 = 2.0;
const BONUS: f64 = 0.5;
impl Surv {
    fn new(cp: &[usize], prior: &[f64]) -> Self { Self { cp: cp.to_vec(), prior: prior.to_vec(), hit: vec![0.0; cp.len()], tri: vec![0.0; cp.len()] } }
    fn cond(&self, m: usize, optimistic: bool) -> f64 {
        let c = (self.hit[m] + PRIOR_W * self.prior[m]) / (self.tri[m] + PRIOR_W);
        let b = if optimistic { BONUS * (c * (1.0 - c) / (self.tri[m] + PRIOR_W)).sqrt() } else { 0.0 };
        (c + b).clamp(0.005, 0.995)
    }
    /// Thompson sample of the curve: every conditional drawn from its Beta posterior
    fn sample(&self, kmax: usize, rng: &mut Rng, out: &mut Vec<f64>) {
        let cs: Vec<f64> = (0..self.cp.len()).map(|m| {
            let a = self.hit[m] + PRIOR_W * self.prior[m];
            let b = (self.tri[m] - self.hit[m]).max(0.0) + PRIOR_W * (1.0 - self.prior[m]);
            rng.beta(a, b).clamp(0.005, 0.995)
        }).collect();
        self.curve_from(kmax, &cs, out);
    }
    fn curve(&self, kmax: usize, optimistic: bool, out: &mut Vec<f64>) {
        let cs: Vec<f64> = (0..self.cp.len()).map(|m| self.cond(m, optimistic)).collect();
        self.curve_from(kmax, &cs, out);
    }
    /// S(j) for j = 1..=kmax (geometric interpolation between checkpoints)
    fn curve_from(&self, kmax: usize, cs: &[f64], out: &mut Vec<f64>) {
        out.clear();
        let mut s_prev = 1.0;
        let mut j_prev = 0usize;
        for m in 0..self.cp.len() {
            let c = cs[m];
            let j1 = self.cp[m];
            let per = c.powf(1.0 / (j1 - j_prev) as f64);
            let mut s = s_prev;
            for _ in j_prev + 1..=j1 {
                if out.len() >= kmax { return; }
                s *= per;
                out.push(s);
            }
            s_prev = s;
            j_prev = j1;
        }
        let last = *self.cp.last().unwrap();
        while out.len() < kmax { let v = out.last().copied().unwrap_or(1.0); out.push(v); let _ = last; }
    }
    fn update(&mut self, k: usize, acc: usize, decay: f64) {
        for m in 0..self.cp.len() {
            let j = self.cp[m];
            let jp = if m == 0 { 0 } else { self.cp[m - 1] };
            if j > k || acc < jp { break; } // censored, or the previous checkpoint was not reached
            self.hit[m] = self.hit[m] * decay + if acc >= j { 1.0 } else { 0.0 };
            self.tri[m] = self.tri[m] * decay + 1.0;
        }
    }
    fn age(&mut self, g: f64) { for m in 0..self.cp.len() { self.hit[m] *= g; self.tri[m] *= g; } }
}

/// xorshift64* and Marsaglia-Tsang gamma sampling (Thompson sampling; deterministic seed: the schedule is reproducible)
pub struct Rng(u64);
impl Rng {
    fn u(&mut self) -> f64 { self.0 ^= self.0 >> 12; self.0 ^= self.0 << 25; self.0 ^= self.0 >> 27; ((self.0.wrapping_mul(0x2545F4914F6CDD1D) >> 11) as f64 + 0.5) / (1u64 << 53) as f64 }
    fn normal(&mut self) -> f64 { let (a, b) = (self.u(), self.u()); (-2.0 * a.ln()).sqrt() * (std::f64::consts::TAU * b).cos() }
    fn gamma(&mut self, k: f64) -> f64 {
        if k < 1.0 { let g = self.gamma(k + 1.0); return g * self.u().powf(1.0 / k); }
        let d = k - 1.0 / 3.0; let c = 1.0 / (9.0 * d).sqrt();
        loop {
            let x = self.normal(); let v = (1.0 + c * x).powi(3);
            if v <= 0.0 { continue; }
            if self.u().ln() < 0.5 * x * x + d - d * v + d * v.ln() { return d * v; }
        }
    }
    fn beta(&mut self, a: f64, b: f64) -> f64 { let x = self.gamma(a.max(1e-3)); let y = self.gamma(b.max(1e-3)); x / (x + y) }
}

/// verify(T) + commit cost in units of a plain step on the B60 (exact verify): T <= 8 medians of real hybrid rounds (13 prompts),
/// T > 8 the cost profile (xi-run --cost-profile) x 0.83 (its diverse tokens touch more experts than real proposals). Scaled online per width class.
const VR_SHAPE: [f64; 65] = [1.00, 1.00, 1.34, 1.55, 1.81, 2.06, 2.23, 2.40, 2.55, 2.77, 2.88, 3.16, 3.25, 3.40, 3.66, 3.74, 3.82, 4.59, 4.71, 4.80, 4.88, 5.14, 5.22, 5.29, 5.52, 5.72, 5.81, 5.99, 6.12, 6.22, 6.29, 6.53, 6.63, 6.91, 7.09, 7.21, 7.30, 7.46, 7.59, 7.69, 7.78, 8.07, 8.18, 8.26, 8.43, 8.59, 8.70, 8.82, 8.98, 9.30, 9.40, 9.58, 9.70, 9.84, 9.99, 10.12, 10.26, 10.49, 10.67, 10.78, 10.89, 11.04, 11.18, 11.31, 11.45];
/// bins of the target's mean top-1 / top-2 logit margin (the DSpark acceptance rises from ~1 to ~5 accepted of 7 across them)
fn mgbin(m: f64) -> usize { if m < 2.0 { 0 } else if m < 4.0 { 1 } else if m < 6.0 { 2 } else if m < 8.0 { 3 } else { 4 } }
fn wclass(t: usize) -> usize { match t { 0..=4 => 0, 5..=8 => 1, 9..=16 => 2, 17..=32 => 3, 33..=64 => 4, 65..=128 => 5, _ => 6 } }
/// verify(T) + commit in plain steps: the measured table up to 64, beyond that the measured slope of natural-text verify passes
/// (width profile, docs section 30: 0.149 plain steps per extra row with the default attention)
const VR_TAIL: f64 = 0.149;
fn vr(t: usize) -> f64 { if t <= 64 { VR_SHAPE[t] } else { VR_SHAPE[64] + (t - 64) as f64 * VR_TAIL } }
fn mbucket(m: usize) -> usize { match m { 0..=3 => 0, 4 => 1, 5 => 2, 6..=8 => 3, 9..=11 => 4, _ => 5 } }

/// confidence calibration prior: P(proposal accepted | previous accepted, drafter top-1 probability in [b/10, (b+1)/10)), tuning traces
const CAL_PRIOR: [f64; 10] = [0.02, 0.1, 0.18, 0.23, 0.37, 0.40, 0.46, 0.55, 0.70, 0.97];

pub struct Sched {
    t_plain: f64,
    nplain: usize,
    vscale: [f64; 7],
    t_draft: f64, // ingest + draft
    copy: Vec<Surv>,
    dmu: f64,     // realised DSpark round speed / plain speed (decayed mean)
    dcnt: f64,
    cal_h: [f64; 10],
    cal_t: [f64; 10],
    last_conf: [f32; 7],
    ctx: usize,
    pred: f64,
    buf: Vec<f64>,
    trace: bool,
    ts: bool,
    use_ctx: bool,
    trim_on: bool,
    kmax_copy: usize,
    lam: f64,
    dvar: f64,
    dsd: f64,
    cgain: f64,
    copy_net: bool,
    gate_gap: bool,
    trim_ratio: bool,
    drate: f64,
    gthr: f64,
    ggap: usize,
    since_d: usize,
    pfail: usize,
    mgate: bool,
    netgain: f64,
    budget: f64,
    gmargin: f64,
    mprobe: f64,
    ggap_hi: usize,
    clow: f64,
    mbin: Option<usize>,
    mdr: [f64; 5],
    probing: bool,
    pmax: usize,
    rng: Rng,
}

impl Sched {
    pub fn new() -> Self {
        let f = |k: &str, d: f64| std::env::var(k).ok().and_then(|v| v.parse().ok()).unwrap_or(d);
        let ccp = [1usize, 2, 4, 8, 16, 32, 64, 128, 255];
        // copy priors: conditional survival between checkpoints per suffix-match bucket, pooled over the tuning traces (bench/sched),
        // the first checkpoint of the short-match buckets shrunk towards pessimism (they vary most between prompts)
        // checkpoints 128 / 255 (traces with 255-token proposals): only the long-match bucket has data (P(>= 128 | >= 64) 0.48 of 122); the others stay pessimistic
        let cpri: [[f64; 9]; 6] = [
            [0.55, 0.70, 0.50, 0.60, 0.15, 0.30, 0.30, 0.40, 0.30],
            [0.65, 0.66, 0.60, 0.60, 0.15, 0.30, 0.30, 0.40, 0.30],
            [0.65, 0.70, 0.75, 0.60, 0.15, 0.30, 0.30, 0.40, 0.30],
            [0.80, 0.85, 0.80, 0.55, 0.25, 0.50, 0.50, 0.40, 0.30],
            [0.85, 0.90, 0.85, 0.30, 0.50, 0.60, 0.60, 0.40, 0.30],
            [0.97, 0.98, 0.96, 0.97, 0.95, 0.90, 0.85, 0.50, 0.40]];
        Self {
            t_plain: f("XI_SCHED_TPLAIN", 0.0095), nplain: 0, vscale: [1.0; 7], t_draft: f("XI_SCHED_TDRAFT", 0.0049),
            copy: cpri.iter().map(|p| Surv::new(&ccp, p)).collect(),
            dmu: f("XI_SCHED_DPRIOR", 0.5), dcnt: 1.0,
            cal_h: CAL_PRIOR.map(|p| 4.0 * p), cal_t: [4.0; 10], last_conf: [1.0; 7],
            ctx: 0, pred: 0.0, buf: vec![], trace: std::env::var("XI_SCHED_TRACE").is_ok(),
            ts: std::env::var("XI_SCHED_EXPLORE").map(|v| v == "ts").unwrap_or(false),
            use_ctx: std::env::var("XI_SCHED_CTX").map(|v| v != "0").unwrap_or(true),
            trim_on: std::env::var("XI_SCHED_TRIM").map(|v| v != "0").unwrap_or(true),
            kmax_copy: f("XI_SCHED_KCOPY", 255.0) as usize,
            lam: f("XI_SCHED_LAMBDA", 1.0),
            dvar: 4.0, dsd: 2.0, cgain: 0.0, copy_net: std::env::var("XI_SCHED_CNET").is_ok(),
            gate_gap: std::env::var("XI_SCHED_GATE").map(|v| v != "ts").unwrap_or(true),
            trim_ratio: std::env::var("XI_SCHED_TRIMOBJ").map(|v| v != "net").unwrap_or(true),
            drate: f("XI_SCHED_DRATE0", 1.0), gthr: f("XI_SCHED_GTHR", 0.9), ggap: f("XI_SCHED_GGAP", 8.0) as usize, since_d: 0, pfail: 0, mgate: std::env::var("XI_SCHED_MARGIN").map(|v| v != "0").unwrap_or(false), netgain: 0.0, budget: f("XI_SCHED_BUDGET", 1e9), gmargin: f("XI_SCHED_GMARGIN", 1.15), mprobe: f("XI_SCHED_MPROBE", 5.0), ggap_hi: f("XI_SCHED_GGAPHI", 2.0) as usize, clow: f("XI_SCHED_CLOW", 1.0), mbin: None, mdr: [0.85, 0.9, 1.1, 1.3, 1.7], probing: false, pmax: f("XI_SCHED_PMAX", 2.0) as usize,
            rng: Rng(0x9E3779B97F4A7C15 ^ (f("XI_SCHED_SEED", 0.0) as u64).wrapping_mul(0xD1B54A32D192ED03)),
        }
    }
    fn vcost(&self, t: usize) -> f64 {
        let t = t.clamp(1, 256);
        if t == 1 { return self.t_plain; }
        self.t_plain * vr(t) * self.vscale[wclass(t)]
    }
    fn cal(&self, c: f32) -> f64 {
        if c < 0.0 { return 0.6; } // no confidence available
        let b = ((c * 10.0) as usize).min(9);
        self.cal_h[b] / self.cal_t[b]
    }
    fn cctx(&self, m: usize) -> usize { if self.use_ctx { mbucket(m) } else { 5 } }
    /// best (k, rate) for a survival curve, k <= kmax
    fn best(&mut self, s: &Surv, kmax: usize, remaining: usize) -> (usize, f64) {
        let mut buf = std::mem::take(&mut self.buf);
        if self.ts { s.sample(kmax, &mut self.rng, &mut buf); } else { s.curve(kmax, false, &mut buf); }
        let (mut bk, mut br) = (0usize, 0.0);
        let mut e = 1.0;
        for k in 1..=kmax.min(buf.len()) {
            e += buf[k - 1];
            let r = e.min(remaining as f64) / self.vcost(k + 1);
            if r > br { bk = k; br = r; }
            if k + 1 >= remaining { break; }
        }
        self.buf = buf;
        (bk, br)
    }
}

impl Policy for Sched {
    fn decide(&mut self, i: &RoundInfo) -> (u8, usize) {
        for s in self.copy.iter_mut() { s.age(0.998); }
        let pr = 1.0 / self.t_plain;
        let mut best = (0u8, 0usize, pr, 0usize);
        let mut cr = 0.0;
        if !i.copy.is_empty() && i.remaining > 1 {
            let b = self.cctx(i.copy_match);
            let s = self.copy[b].clone();
            let (k, r) = self.best(&s, i.copy.len().min(i.kmax_copy).min(self.kmax_copy), i.remaining);
            cr = r;
            // loss guard: while speculation has cost more than it gained in this request, a copy must beat a plain step by `gmargin`
            let mut need = if self.netgain < -self.budget { best.2 * self.gmargin } else { best.2 };
            if b <= 2 { need *= self.clow; } // short suffix matches: acceptance varies most between prompts, ask for a margin
            if k > 0 && r > need { best = (2, k, r, b); self.cgain = r * self.vcost(k + 1) - self.vcost(k + 1) / self.t_plain; }
        }
        let mut dr = 0.0;
        if self.gate_gap && i.has_dspark && i.remaining > 1 {
            // gap gate: DSpark while its realised speed is within `gthr` of a plain step's; otherwise one probe every `ggap` tokens
            self.mbin = if self.mgate && i.margin == i.margin { Some(mgbin(i.margin)) } else { None };
            let est = match self.mbin { Some(b) => self.mdr[b], None => self.drate };
            let guard = self.netgain < -self.budget;
            // probes only where the target itself is confident (mean top-1 / top-2 margin >= mprobe): the drafter is then often right too
            let probe_ok = !(self.mprobe > 0.0 && i.margin == i.margin && i.margin < self.mprobe);
            // ... and sooner where it is very confident (mean margin >= 8: P(DSpark accepted >= 3) ~ 0.8 on the tuning traces)
            let ggap = if self.ggap_hi > 0 && i.margin == i.margin && i.margin >= 8.0 { self.ggap_hi } else { self.ggap };
            let open = if guard { est > self.gthr * self.gmargin || (probe_ok && self.since_d >= (ggap << self.pfail.min(self.pmax)) * 4) }
                       else { est > self.gthr || (probe_ok && self.since_d >= ggap << self.pfail.min(self.pmax)) };
            dr = est * pr;
            if open && !(best.0 == 2 && best.2 > dr.max(pr)) { best = (1, i.kmax_dspark, dr, 0); self.probing = self.drate <= self.gthr; }
        } else if i.has_dspark && i.remaining > 1 {
            // DSpark is judged by its mean net gain per round (committed tokens minus the round's time in plain steps): a dropped draft costs
            // ~0.5 plain step, a good round gains several tokens, so the mean gain (not the mean speed ratio) decides whether drafting pays
            let g = if self.ts { self.dmu + self.dsd / self.dcnt.sqrt() * self.rng.normal() } else { self.dmu };
            if self.copy_net {
                // compare with the best copy action on the same scale (net gain)
                let cg = if best.0 == 2 { self.cgain } else { 0.0 };
                dr = (1.0 + g) * pr;
                if g > 0.0 && g > cg { best = (1, i.kmax_dspark, dr, 0); }
            } else {
                dr = (1.0 + g) * pr; // a round of one plain step's length that gains g
                if g > 0.0 && dr > best.2 { best = (1, i.kmax_dspark, dr, 0); }
            }
        }
        if self.trace {
            eprintln!("S r{} pos {} plain {:.1} copy {:.1} (len {} match {}) dspark {:.1} (gain {:.2} n {:.1}) -> kind {} k {} | tp {:.2}ms td {:.2}ms vs {:?}", i.round, i.produced, pr, cr, i.copy.len(), i.copy_match, dr, self.dmu, self.dcnt, best.0, best.1, self.t_plain * 1e3, self.t_draft * 1e3, self.vscale.iter().map(|x| (x * 100.0).round() / 100.0).collect::<Vec<_>>());
        }
        self.ctx = best.3;
        self.pred = best.2;
        (best.0, best.1)
    }
    fn trim(&mut self, conf: &[f32; 7], k: usize) -> usize {
        self.last_conf = *conf;
        if !self.trim_on { return k; }
        // K = 0: the draft is dropped and the bonus token runs as a plain step. Default (ratio): K maximises the round's speed
        // E[1 + acc] / (draft + verify(K + 1)); XI_SCHED_TRIMOBJ=net: E[1 + acc] - lambda * verify(K + 1) / t_plain (the draft as sunk cost)
        let lam = self.lam / self.t_plain;
        let (mut bk, mut br) = (0usize, if self.trim_ratio { 1.0 / (self.t_draft + self.t_plain) } else { 0.0 });
        let (mut e, mut s) = (1.0, 1.0);
        for j in 1..=k {
            s *= self.cal(conf[j - 1]);
            e += s;
            // ratio: the round's speed including the draft (the opportunity cost of time is the speed of the next such round)
            let r = if self.trim_ratio { e / (self.t_draft + self.vcost(j + 1)) } else { e - lam * self.vcost(j + 1) };
            if r > br { bk = j; br = r; }
        }
        if self.trace { eprintln!("T conf {:?} -> k {bk} cal {:?}", conf.iter().map(|x| (x * 100.0).round() / 100.0).collect::<Vec<_>>(), (0..10).map(|b| (self.cal_h[b] / self.cal_t[b] * 100.0).round() / 100.0).collect::<Vec<_>>()); }
        bk
    }
    fn observe(&mut self, r: &RoundRec) {
        if r.kind == 0 || (r.kind == 1 && r.k == 0) {
            self.nplain += 1;
            let a = if self.nplain <= 4 { 0.5 } else { 0.1 };
            self.t_plain += a * (r.t_verify - self.t_plain);
        } else {
            let t = r.k + 1;
            let obs = (r.t_verify + r.t_commit) / (self.t_plain * vr(t.min(256)));
            let w = wclass(t);
            self.vscale[w] += 0.25 * (obs.clamp(0.3, 3.0) - self.vscale[w]);
        }
        if r.kind != 0 { self.netgain += r.committed as f64 - r.total() / self.t_plain; }
        if r.kind == 2 { self.copy[self.ctx].update(r.k, r.acc, 0.9); }
        if r.kind == 1 { self.since_d = 0; } else { self.since_d += r.committed; }
        if r.kind == 1 {
            let ratio = r.committed as f64 / r.total().max(1e-6) * self.t_plain;
            self.drate += 0.3 * (ratio - self.drate);
            if let Some(b) = self.mbin { self.mdr[b] += 0.3 * (ratio - self.mdr[b]); }
            // probe back-off: a probe (a DSpark round started while the gate was closed) that loses doubles the next gap
            let est = match self.mbin { Some(b) => self.mdr[b], None => self.drate };
            if est > self.gthr { self.pfail = 0; } else if self.probing && ratio < 1.0 { self.pfail += 1; }
            self.t_draft += 0.2 * (r.t_ingest + r.t_draft - self.t_draft);
            let g = r.committed as f64 - r.total() / self.t_plain;
            let d = g.clamp(-3.0, 10.0) - self.dmu;
            self.dmu += 0.25 * d;
            self.dvar += 0.25 * (d * d - self.dvar);
            self.dsd = self.dvar.sqrt().clamp(0.5, 3.0);
            self.dcnt = self.dcnt * 0.95 + 1.0;
            for j in 0..r.k.min(7) {
                if j > r.acc { break; }
                let c = self.last_conf[j];
                if c < 0.0 { break; }
                let b = ((c * 10.0) as usize).min(9);
                let hit = if j < r.acc { 1.0 } else { 0.0 };
                self.cal_h[b] = self.cal_h[b] * 0.995 + hit;
                self.cal_t[b] = self.cal_t[b] * 0.995 + 1.0;
            }
        }
    }
    fn wants_margin(&self) -> bool { self.mgate || self.mprobe > 0.0 || self.ggap_hi > 0 }
    fn dspark_rate(&self) -> f64 { if self.gate_gap { self.drate } else { self.dmu } }
    fn pred(&self) -> f64 { self.pred }
}
