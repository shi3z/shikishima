//! Greedy speculative decoding: any `Drafter` proposes tokens, the engine verifies them in one
//! pass and keeps the longest prefix the target itself would have produced (lossless).
use crate::engine::Engine;

pub trait Drafter {
    /// Propose up to `max` tokens following `history` (prompt + generated so far, last token = anchor).
    fn draft(&mut self, history: &[i32], max: usize) -> Vec<i32>;
}

/// Prompt-lookup drafter: finds the latest earlier occurrence of the trailing n-gram and copies what followed.
pub struct LookupDrafter {
    pub ngram: usize,
}

impl Drafter for LookupDrafter {
    fn draft(&mut self, h: &[i32], max: usize) -> Vec<i32> {
        for n in (1..=self.ngram).rev() {
            if h.len() <= n {
                continue;
            }
            let key = &h[h.len() - n..];
            for i in (0..h.len() - n).rev() {
                if &h[i..i + n] == key {
                    let end = (i + n + max).min(h.len());
                    return h[i + n..end].to_vec();
                }
            }
        }
        vec![]
    }
}

#[derive(Default, Debug)]
pub struct SpecStats {
    pub cycles: usize,
    pub drafted: usize,
    pub accepted: usize,
    pub t_draft: f64,
    pub t_verify: f64,
    pub t_commit: f64,
    pub hist: [usize; 9],
}

/// Generates `n` tokens after `prompt`. `history` must be the prompt; returns generated tokens.
pub fn generate(e: &mut Engine, d: &mut dyn Drafter, prompt: &[i32], n: usize, block: usize) -> Result<(Vec<i32>, SpecStats), String> {
    let mut hist = prompt.to_vec();
    let mut out = vec![];
    let mut st = SpecStats::default();
    // after prefill: `bonus` = target's token for the next position (not yet fed to the engine)
    let mut bonus = e.prefill(prompt)?;
    while out.len() < n {
        hist.push(bonus);
        out.push(bonus);
        if out.len() >= n {
            break;
        }
        let drafts = d.draft(&hist, block.saturating_sub(1));
        let mut ids = vec![bonus];
        ids.extend_from_slice(&drafts);
        let am = e.verify(&ids)?;
        let mut acc = 0;
        while acc < drafts.len() && am[acc] == drafts[acc] {
            acc += 1;
        }
        e.commit(1 + acc)?;
        st.cycles += 1;
        st.drafted += drafts.len();
        st.accepted += acc;
        for k in 0..acc {
            hist.push(drafts[k]);
            out.push(drafts[k]);
        }
        bonus = am[acc];
    }
    out.truncate(n);
    Ok((out, st))
}

/// Longest-suffix copy proposal: finds the earlier occurrence with the longest common suffix (>= `min_n`) and
/// proposes what followed it (up to `max` tokens).
pub fn copy_proposal(h: &[i32], min_n: usize, max_n: usize, max: usize) -> Vec<i32> {
    copy_proposal_m(h, min_n, max_n, max).1
}

/// copy_proposal plus the length of the suffix match it was found with (0: none).
pub fn copy_proposal_m(h: &[i32], min_n: usize, max_n: usize, max: usize) -> (usize, Vec<i32>) {
    let len = h.len();
    if len < min_n + 1 {
        return (0, vec![]);
    }
    let mut best: (usize, usize) = (0, 0); // (match length, start of continuation)
    for i in (0..len - 1).rev() {
        let mut m = 0;
        while m < max_n && i >= m && h[i - m] == h[len - 1 - m] {
            m += 1;
        }
        if m >= min_n && m > best.0 {
            best = (m, i + 1);
            if m >= max_n {
                break;
            }
        }
    }
    if best.0 == 0 {
        return (0, vec![]);
    }
    let end = (best.1 + max).min(len);
    (best.0, h[best.1..end].to_vec())
}

/// Online policy: picks how many tokens to verify, from measured acceptance and a linear cost model.
pub struct Adaptive {
    /// est[j-1] ~ P(at least j drafts accepted | j drafts verified), exponential moving average
    est: [f64; 7],
    /// per-position acceptance probability of copy proposals (geometric model)
    pub copy_rate: f64,
    pub c1: f64,    // seconds, one-token pass
    pub slope: f64, // seconds per extra verified token
    pub c_draft: f64,
    cycles_since_draft: usize,
}

impl Adaptive {
    pub fn new() -> Self {
        let f = |k: &str, d: f64| std::env::var(k).ok().and_then(|v| v.parse().ok()).unwrap_or(d);
        Self { est: [0.6, 0.45, 0.3, 0.2, 0.15, 0.1, 0.08], copy_rate: 0.7, c1: f("XIK_C1", 0.0225), slope: f("XIK_SLOPE", 0.0031), c_draft: f("XIK_CDRAFT", 0.0107), cycles_since_draft: 0 }
    }
    /// best DSpark length and its predicted tokens/s
    pub fn plan_draft(&self, kmax: usize) -> (usize, f64) {
        let mut best = (0usize, 1.0 / self.c1);
        let mut gain = 1.0;
        for k in 1..=kmax.min(7) {
            gain += self.est[k - 1];
            let r = gain / (self.c1 + self.slope * k as f64 + self.c_draft);
            if r > best.1 {
                best = (k, r);
            }
        }
        best
    }
    /// best copy length (<= len) and its predicted tokens/s, assuming geometric acceptance
    pub fn plan_copy(&self, len: usize) -> (usize, f64) {
        let mut best = (0usize, 0.0);
        let mut gain = 1.0;
        let mut p = 1.0;
        for k in 1..=len {
            p *= self.copy_rate;
            gain += p;
            let r = gain / (self.c1 + self.slope * k as f64);
            if r > best.1 {
                best = (k, r);
            }
        }
        best
    }
    pub fn choose(&mut self, kmax: usize) -> usize {
        let best = self.plan_draft(kmax);
        // refresh the statistics now and then even when drafting looks unprofitable
        if best.0 == 0 {
            self.cycles_since_draft += 1;
            if self.cycles_since_draft >= 12 {
                self.cycles_since_draft = 0;
                return kmax.min(3);
            }
        } else {
            self.cycles_since_draft = 0;
        }
        best.0
    }
    pub fn update(&mut self, k: usize, acc: usize) {
        for j in 1..=k {
            let hit = if acc >= j { 1.0 } else { 0.0 };
            self.est[j - 1] += 0.12 * (hit - self.est[j - 1]);
        }
    }
    pub fn update_copy(&mut self, k: usize, acc: usize) {
        let trials = acc + if acc < k { 1 } else { 0 };
        let r = acc as f64 / trials.max(1) as f64;
        self.copy_rate += 0.25 * (r.clamp(0.05, 0.98) - self.copy_rate);
    }
}

/// Online controller: tracks the measured cost of a plain step, of verifying extra rows, and of drafting, and the
/// acceptance of both proposal sources; picks the path with the best expected committed tokens per second.
pub struct Ctl {
    est: [f64; 7],    // DSpark: P(at least j of the first j drafts accepted)
    hit: [f64; 7],    // decayed hit / trial counts behind `est` (Beta posterior with an optimistic prior)
    tri: [f64; 7],
    backoff: u32,     // consecutive DSpark losses episodes (exponential cooldown)
    nplain: usize,    // plain steps observed (the first ones move t_plain faster: the very first step includes warm-up)
    since_copy: usize, // rounds since a copy proposal was last used (exploration: its acceptance is only learned by trying)
    cal_d: f64,       // realised / predicted speed of DSpark rounds (EMA): corrects the acceptance / cost model with what was measured
    cal_c: f64,       // same for copy rounds
    vr: [f64; 7],     // verification cost of a pass of width 1,2,4,8,16,32,64 in units of a plain step (measured on the first passes of each width, then an EMA)
    copy_rate: f64,   // copy proposals: per-position acceptance (geometric model)
    cs: f64,          // decayed counts of accepted / rejected copied tokens
    cf: f64,
    pub t_commit: f64, // s, commit of a verified window (paid by speculative rounds only)
    pub t_plain: f64, // s, plain step (T=1 forward)
    pub slope: f64,   // s per extra verified row
    pub t_draft: f64, // s, draft + pending ingest
    since_probe: usize,
    pub cooldown: usize,   // rounds during which DSpark is not tried (it recently lost against a plain step)
    pub losses: usize,
}

impl Ctl {
    pub fn new(t_plain: f64) -> Self {
        let f = |k: &str, d: f64| std::env::var(k).ok().and_then(|v| v.parse().ok()).unwrap_or(d);
        Self { est: [0.75, 0.55, 0.4, 0.3, 0.2, 0.15, 0.1], hit: [3.0, 2.2, 1.6, 1.2, 0.8, 0.6, 0.4], tri: [4.0, 4.0, 4.0, 4.0, 4.0, 4.0, 4.0], backoff: 0, nplain: 0, since_copy: 0, cal_d: 1.0, cal_c: 1.0, vr: [1.0, 1.49, 1.84, 2.44, 3.88, 5.9, 11.6], copy_rate: 0.7, cs: 3.0, cf: 1.3, t_commit: 0.0012, t_plain: f("XIK_C1", t_plain), slope: f("XIK_SLOPE", 0.0031), t_draft: f("XIK_CDRAFT", 0.0075), since_probe: 0, cooldown: 0, losses: 0 }
    }
    fn vcost(&self, rows: usize) -> f64 {
        if std::env::var("XIK_CTL_OLD").is_ok() { return self.t_plain + self.slope * (rows as f64 - 1.0) + self.t_commit; }
        // piecewise-linear in log2(width) over the measured ratios (the cost per extra row falls with the width: weights are shared by more rows)
        let x = (rows.max(1) as f64).log2().min(6.0);
        let i = (x.floor() as usize).min(5);
        let f = x - i as f64;
        self.t_plain * (self.vr[i] * (1.0 - f) + self.vr[i + 1] * f) + self.t_commit
    }
    pub fn plan_dspark(&self, kmax: usize) -> (usize, f64) {
        // expected tokens per round = 1 + sum_j P(accepted >= j); the estimate is the posterior mean of the measured acceptance plus a small exploration bonus
        // that vanishes with the number of observations (XIK_CTL_OLD=1: the former fixed 0.85 discount)
        let old = std::env::var("XIK_CTL_OLD").is_ok();
        let (mut best, mut gain) = ((0usize, 0.0), 1.0);
        for k in 1..=kmax.min(7) {
            let e = self.est[k - 1];
            gain += if old { e * 0.85 } else { (e + 0.5 * (e * (1.0 - e) / (self.tri[k - 1] + 1.0)).sqrt()).min(1.0) };
            let r = gain / (self.vcost(1 + k) + self.t_draft);
            if r > best.1 { best = (k, r); }
        }
        best
    }
    pub fn pred_dspark(&self, k: usize) -> f64 {
        let gain = 1.0 + (0..k).map(|j| self.est[j]).sum::<f64>();
        gain / (self.vcost(1 + k) + self.t_draft)
    }
    pub fn pred_copy(&self, k: usize) -> f64 {
        let (mut gain, mut p) = (1.0, 1.0);
        for _ in 0..k { p *= self.copy_rate; gain += p; }
        gain / self.vcost(1 + k)
    }
    pub fn calibrate(&mut self, dspark: bool, pred: f64, real: f64) {
        if pred <= 0.0 || std::env::var("XIK_CTL_OLD").is_ok() { return; }
        let c = if dspark { &mut self.cal_d } else { &mut self.cal_c };
        *c = (*c + 0.2 * (real / pred - *c)).clamp(0.4, 3.0);
    }
    pub fn plan_copy(&self, len: usize) -> (usize, f64) {
        let (mut best, mut gain, mut p) = ((0usize, 0.0), 1.0, 1.0);
        for k in 1..=len {
            p *= self.copy_rate;
            gain += p;
            let r = gain / self.vcost(1 + k);
            if r > best.1 { best = (k, r); }
        }
        best
    }
    pub fn upd_dspark(&mut self, k: usize, acc: usize) {
        for j in 1..=k {
            let hit = if acc >= j { 1.0 } else { 0.0 };
            // decayed Beta counts: the estimate follows task changes within ~25 observations, and is not dragged by a pessimistic prior
            self.hit[j - 1] = self.hit[j - 1] * 0.96 + hit;
            self.tri[j - 1] = self.tri[j - 1] * 0.96 + 1.0;
            self.est[j - 1] = ((self.hit[j - 1] + 0.5) / (self.tri[j - 1] + 1.0)).clamp(0.02, 0.98);
        }
    }
    pub fn upd_copy(&mut self, k: usize, acc: usize) {
        // per-token Bernoulli counts with decay: one failure when the window was cut short
        self.cs = self.cs * 0.8 + acc as f64;
        self.cf = self.cf * 0.8 + if acc < k { 1.0 } else { 0.0 };
        self.copy_rate = (self.cs / (self.cs + self.cf)).clamp(0.05, 0.985);
    }
    pub fn obs_plain(&mut self, t: f64) { self.nplain += 1; let a = if self.nplain <= 6 { 0.4 } else { 0.1 }; self.t_plain += a * (t - self.t_plain); }
    pub fn obs_verify(&mut self, rows: usize, t: f64) {
        if rows >= 2 {
            let s = ((t - self.t_plain) / (rows as f64 - 1.0)).max(0.0005);
            self.slope += 0.1 * (s - self.slope);
            let r = (t / self.t_plain).max(1.0);
            let x = (rows as f64).log2().min(6.0);
            let i = (x.floor() as usize).min(5);
            let f = x - i as f64;
            self.vr[i] += 0.25 * (1.0 - f) * (r - self.vr[i]);
            self.vr[i + 1] += 0.25 * f * (r - self.vr[i + 1]);
        }
    }
    pub fn obs_commit(&mut self, t: f64) { self.t_commit += 0.1 * (t - self.t_commit); }
    pub fn obs_draft(&mut self, t: f64) { self.t_draft += 0.15 * (t - self.t_draft); }
}

#[derive(Default, Debug, Clone)]
pub struct KindStats {
    pub rounds: usize,
    pub tokens: usize, // committed tokens
    pub secs: f64,
}
/// Per-source diagnostics of speculative rounds.
#[derive(Debug, Clone)]
pub struct SpecDiag {
    pub rounds: usize,
    pub cand_len: usize, // copy: length of the proposal found (before the controller trimmed it)
    pub k_sum: usize,    // tokens proposed to the verifier
    pub acc_sum: usize,  // tokens accepted
    pub full: usize,     // rounds in which every proposed token was accepted
    pub khist: [usize; 33],
    pub t_verify: f64,
    pub t_commit: f64,
}
impl Default for SpecDiag {
    fn default() -> Self {
        Self { rounds: 0, cand_len: 0, k_sum: 0, acc_sum: 0, full: 0, khist: [0; 33], t_verify: 0.0, t_commit: 0.0 }
    }
}
impl SpecDiag {
    pub fn add(&mut self, cand: usize, k: usize, acc: usize, tv: f64, tc: f64) {
        self.rounds += 1;
        self.cand_len += cand;
        self.k_sum += k;
        self.acc_sum += acc;
        if acc == k { self.full += 1; }
        self.khist[k.min(32)] += 1;
        self.t_verify += tv;
        self.t_commit += tc;
    }
    pub fn report(&self, name: &str) -> String {
        if self.rounds == 0 { return format!("{name}: no rounds"); }
        let r = self.rounds as f64;
        let hist: Vec<String> = self.khist.iter().enumerate().filter(|(_, c)| **c > 0).map(|(k, c)| format!("K{k}:{c}")).collect();
        format!("{name}: rounds {} | candidate len {:.1} | K {:.1} | accepted {:.2} (of K: {:.0}%) | full-accept {:.0}% | verify {:.1} ms | commit {:.2} ms | K hist [{}]",
            self.rounds, self.cand_len as f64 / r, self.k_sum as f64 / r, self.acc_sum as f64 / r, 100.0 * self.acc_sum as f64 / self.k_sum.max(1) as f64,
            100.0 * self.full as f64 / r, self.t_verify / r * 1e3, self.t_commit / r * 1e3, hist.join(" "))
    }
}
#[derive(Default, Debug)]
pub struct HybridStats {
    pub copy_diag: SpecDiag,
    pub dspark_diag: SpecDiag,
    pub plain: KindStats,
    pub dspark: KindStats,
    pub copy: KindStats,
    pub prefill_secs: f64,
    pub ctl_secs: f64,
    pub draft_secs: f64,
    pub ingest_secs: f64,
    /// near-tie fallback (XI_NEARTIE=tau): rounds whose accepted rows had a top-1 / top-2 margin <= tau and were cut there and re-run with T = 1
    pub fallbacks: usize,
    pub fallback_changed: usize, // ... of which the T = 1 prediction differed from the T > 1 one
    pub fallback_lost: usize,    // accepted tokens given up by the cuts
    pub fallback_secs: f64,
    /// XI_DIAG_PASS=1: every target pass row (position, pass width T, row, greedy token, top-1, top-2)
    pub passlog: Vec<PassRow>,
}

#[derive(Debug, Clone, Copy)]
pub struct PassRow { pub pos: usize, pub t: usize, pub row: usize, pub tok: i32, pub v1: f32, pub v2: f32 }

fn log_rows(e: &mut Engine, hs: &mut HybridStats, pos: usize, am: &[i32]) {
    if let Ok(t) = e.top2(am.len()) {
        for (r, &tok) in am.iter().enumerate() { hs.passlog.push(PassRow { pos: pos + r, t: am.len(), row: r, tok, v1: t[r][0], v2: t[r][1] }); }
    }
}

/// Near-tie check of a verify pass: first row in 0..=acc whose top-1 / top-2 margin is <= tau.
fn near_tie_row(e: &mut Engine, tau: Option<f32>, n: usize, acc: usize) -> Result<Option<usize>, String> {
    let Some(tau) = tau else { return Ok(None) };
    let t = e.top2(n)?;
    Ok((0..=acc).find(|&r| t[r][0] - t[r][1] <= tau))
}

/// Plain greedy decoding with T = 1 that logs every row (needs XIK_TOP2=1). Returns the tokens and the log.
pub fn plain_logged(e: &mut Engine, prompt: &[i32], n: usize) -> Result<(Vec<i32>, Vec<PassRow>), String> {
    let mut hs = HybridStats::default();
    let mut cur = e.prefill(prompt)?;
    let mut out = vec![];
    for _ in 0..n {
        out.push(cur);
        if out.len() >= n { break; }
        let pos = e.pos();
        let am = e.forward(&[cur], false, true)?;
        log_rows(e, &mut hs, pos, &am);
        cur = am[0];
        if e.pending() > 128 { e.discard_pending(); }
    }
    Ok((out, hs.passlog))
}

/// Plain steps, copy proposals (long, from the request's own history) and the DSpark drafter, whichever the
/// controller predicts to commit the most tokens per second. Output equals plain greedy decoding of the same weights.
pub fn generate_hybrid(e: &mut Engine, prompt: &[i32], n: usize, block: usize, max_copy: usize, use_dspark: bool) -> Result<(Vec<i32>, SpecStats, HybridStats), String> {
    generate_hybrid_cb(e, prompt, n, block, max_copy, use_dspark, &mut |_: &[i32]| true)
}

/// What a policy knows before a round starts (no candidate has been generated yet, except the copy proposal, which is a host-side
/// suffix search over the history).
pub struct RoundInfo<'a> {
    pub round: usize,
    pub produced: usize,     // tokens committed so far
    pub remaining: usize,    // tokens still wanted
    pub copy: &'a [i32],     // copy proposal (may be empty)
    pub copy_match: usize,   // suffix match length the copy proposal was found with
    pub pending: usize,      // target hidden states not yet ingested by the drafter
    pub has_dspark: bool,
    pub kmax_dspark: usize,
    pub kmax_copy: usize,
    pub margin: f64,         // mean top-1 / top-2 logit margin of the target over the last committed rows (NaN: not tracked)
}

/// One executed round (XI_ROUND_LOG=file writes them as JSON lines).
#[derive(Debug, Clone, Default)]
pub struct RoundRec {
    pub round: usize,
    pub pos: usize,          // tokens committed before the round
    pub kind: u8,            // 0 plain, 1 DSpark, 2 copy
    pub cand: usize,         // candidate tokens available (copy proposal length / 7 for DSpark)
    pub k: usize,            // tokens proposed to the verifier
    pub acc: usize,          // accepted proposals
    pub committed: usize,    // tokens committed by the round (acc + 1)
    pub copy_match: usize,
    pub copy_len: usize,     // copy proposal length available at decision time (also in DSpark / plain rounds)
    pub pending: usize,
    pub t_ctl: f64,          // s: decision (incl. copy search)
    pub t_ingest: f64,
    pub t_draft: f64,
    pub t_verify: f64,       // plain rounds: the T = 1 forward
    pub t_commit: f64,       // commit / rollback of the verify window
    pub dspark_rate: f64,    // policy's DSpark acceptance estimate (P(first draft accepted)) at decision time
    pub pred: f64,           // policy's predicted tok/s of the chosen action
}
impl RoundRec {
    pub fn total(&self) -> f64 { self.t_ctl + self.t_ingest + self.t_draft + self.t_verify + self.t_commit }
    pub fn json(&self) -> String {
        format!("{{\"round\":{},\"pos\":{},\"kind\":\"{}\",\"cand\":{},\"k\":{},\"acc\":{},\"committed\":{},\"copy_match\":{},\"copy_len\":{},\"pending\":{},\"t_ctl_ms\":{:.4},\"t_ingest_ms\":{:.4},\"t_draft_ms\":{:.4},\"t_verify_ms\":{:.4},\"t_commit_ms\":{:.4},\"dspark_rate\":{:.3},\"pred_tps\":{:.1},\"tps\":{:.1}}}",
            self.round, self.pos, ["plain", "dspark", "copy"][self.kind as usize], self.cand, self.k, self.acc, self.committed, self.copy_match, self.copy_len, self.pending,
            self.t_ctl * 1e3, self.t_ingest * 1e3, self.t_draft * 1e3, self.t_verify * 1e3, self.t_commit * 1e3, self.dspark_rate, self.pred, self.committed as f64 / self.total().max(1e-9))
    }
}

/// Mode / length choice of the hybrid decoder. `decide` returns (kind 0 plain / 1 DSpark / 2 copy, k); `observe` sees every executed round.
pub trait Policy {
    fn decide(&mut self, info: &RoundInfo) -> (u8, usize);
    fn observe(&mut self, rec: &RoundRec);
    fn dspark_rate(&self) -> f64 { 0.0 }
    fn pred(&self) -> f64 { 0.0 }
    /// after drafting: the number of DSpark proposals to verify given the drafter's top-1 probabilities (0: verify none, plain step)
    fn trim(&mut self, _conf: &[f32; 7], k: usize) -> usize { k }
    /// ingest pending drafter inputs after a round that did not draft (only when the backlog exceeds this)
    fn ingest_limit(&self) -> usize { 160 }
    /// the policy uses `RoundInfo::margin` (the executor then reads the target's top-1 / top-2 logits of every pass)
    fn wants_margin(&self) -> bool { false }
}

/// The controller used up to commit 4510fb7 (XI_SCHED=old): fixed exploration periods, cooldowns and a margin against plain steps.
pub struct OldPolicy { ctl: Ctl, last_pred: f64 }
impl OldPolicy { pub fn new() -> Self { Self { ctl: Ctl::new(0.0225), last_pred: 0.0 } } }
impl Policy for OldPolicy {
    fn decide(&mut self, info: &RoundInfo) -> (u8, usize) {
        let ctl = &mut self.ctl;
        self.last_pred = 1.0 / ctl.t_plain;
        if info.round < 3 { return (0, 0); }
        let margin = 1.03;
        let cp = info.copy;
        let fixed_ck: Option<usize> = std::env::var("XIK_COPY_K").ok().and_then(|v| v.parse().ok());
        let (ck, cr) = if cp.len() >= 2 {
            match fixed_ck { Some(f) => (f.min(cp.len()), f64::MAX), None => ctl.plan_copy(cp.len()) }
        } else { (0, 0.0) };
        if ctl.cooldown > 0 { ctl.cooldown -= 1; }
        let (dk, dr) = if info.has_dspark && ctl.cooldown == 0 { ctl.plan_dspark(info.kmax_dspark) } else { (0, 0.0) };
        let (dr, cr) = (dr * ctl.cal_d, cr * ctl.cal_c);
        let pr = margin / ctl.t_plain;
        let mut ck = ck; let mut cr = cr;
        if cp.len() >= 8 && !(ck > 0 && cr > dr && cr > pr) {
            ctl.since_copy += 1;
            if ctl.since_copy >= 5 { ctl.since_copy = 0; ck = cp.len().min(12); cr = f64::MAX; }
        }
        let (mut kind, mut k) = (0u8, 0usize);
        if ck > 0 && cr > dr && cr > pr { kind = 2; k = ck; self.last_pred = cr; }
        else if dk > 0 && dr > pr { kind = 1; k = dk; self.last_pred = dr; }
        else if info.has_dspark && ctl.cooldown == 0 {
            ctl.since_probe += 1;
            if ctl.since_probe >= 16 { ctl.since_probe = 0; kind = 1; k = info.kmax_dspark.min(3); }
        }
        if std::env::var("XIK_TRACE_CTL").is_ok() {
            eprintln!("r{} plain {:.1}/s | dspark k{dk} {:.1}/s | copy k{ck} {:.1}/s (len {}) | est {:?} rate {:.2} tp {:.1}ms sl {:.2}ms td {:.1}ms -> kind {kind} k {k}", info.round, 1.0 / ctl.t_plain, dr, cr, cp.len(), ctl.est.iter().map(|x| (x * 100.0).round() / 100.0).collect::<Vec<_>>(), ctl.copy_rate, ctl.t_plain * 1e3, ctl.slope * 1e3, ctl.t_draft * 1e3);
        }
        (kind, k)
    }
    fn observe(&mut self, r: &RoundRec) {
        let ctl = &mut self.ctl;
        match r.kind {
            0 => ctl.obs_plain(r.t_verify),
            2 => {
                let dt = r.t_verify + r.t_commit;
                ctl.obs_commit(r.t_commit);
                ctl.obs_verify(r.k + 1, r.t_verify);
                ctl.calibrate(false, ctl.pred_copy(r.k), r.committed as f64 / dt);
                ctl.upd_copy(r.k, r.acc);
            }
            _ => {
                let td = r.t_ingest + r.t_draft;
                let dt = r.t_verify + r.t_commit;
                ctl.obs_draft(td);
                ctl.obs_commit(r.t_commit);
                ctl.obs_verify(r.k + 1, r.t_verify);
                ctl.calibrate(true, ctl.pred_dspark(r.k), r.committed as f64 / (td + dt));
                ctl.upd_dspark(r.k, r.acc);
                if r.committed as f64 / (td + dt) < 1.0 / ctl.t_plain {
                    ctl.losses += 1;
                    if ctl.losses >= 2 { ctl.cooldown = 6usize << ctl.backoff.min(2); ctl.backoff += 1; ctl.losses = 0; }
                } else { ctl.losses = 0; ctl.backoff = 0; }
            }
        }
    }
    fn dspark_rate(&self) -> f64 { self.ctl.est[0] }
    fn pred(&self) -> f64 { self.last_pred }
}

/// Policy chosen by XI_SCHED (old | new; default new).
pub fn make_policy() -> Box<dyn Policy> {
    match std::env::var("XI_SCHED").as_deref() {
        Ok("old") => Box::new(OldPolicy::new()),
        _ => Box::new(crate::sched::Sched::new()),
    }
}

/// generate_hybrid with a callback called with the committed tokens after every round (streaming); returning false stops generation.
pub fn generate_hybrid_cb(e: &mut Engine, prompt: &[i32], n: usize, block: usize, max_copy: usize, use_dspark: bool, on_commit: &mut dyn FnMut(&[i32]) -> bool) -> Result<(Vec<i32>, SpecStats, HybridStats), String> {
    let mut pol = make_policy();
    generate_hybrid_pol(e, prompt, n, block, max_copy, use_dspark, pol.as_mut(), on_commit)
}

/// Hybrid decoding with an explicit policy. Every proposal is verified by the target; output equals plain greedy decoding.
pub fn generate_hybrid_pol(e: &mut Engine, prompt: &[i32], n: usize, block: usize, max_copy: usize, use_dspark: bool, pol: &mut dyn Policy, on_commit: &mut dyn FnMut(&[i32]) -> bool) -> Result<(Vec<i32>, SpecStats, HybridStats), String> {
    use std::time::Instant;
    let mut out = vec![];
    let mut st = SpecStats::default();
    let mut hs = HybridStats::default();
    let mut hist = prompt.to_vec();
    let tpf = Instant::now();
    let mut bonus = e.prefill_drafting(prompt)?;
    hs.prefill_secs = tpf.elapsed().as_secs_f64();
    let mut rounds = 0usize;
    let tau: Option<f32> = std::env::var("XI_NEARTIE").ok().and_then(|v| v.parse().ok());
    let diag_pass = std::env::var("XI_DIAG_PASS").is_ok();
    let mut rlog: Option<std::fs::File> = std::env::var("XI_ROUND_LOG").ok().map(|p| std::fs::File::create(p).unwrap());
    // XI_FORCE_REF=file (comma separated token ids of a reference output): every target prediction is replaced by the reference token at that position.
    let force: Option<Vec<i32>> = std::env::var("XI_FORCE_REF").ok().map(|p| std::fs::read_to_string(p).unwrap().trim().split(',').map(|x| x.parse().unwrap()).collect());
    let apply_force = |am: &mut Vec<i32>, base: usize| {
        if let Some(r) = &force { for (j, v) in am.iter_mut().enumerate() { if let Some(&t) = r.get(base + j) { *v = t; } } }
    };
    let kmax_copy = max_copy.min(e.max_tokens - 1);
    let kmax_dspark = (block - 1).min(7);
    let want_m = pol.wants_margin();
    if want_m { e.set_top2(true); }
    let mwin: usize = std::env::var("XI_SCHED_MWIN").ok().and_then(|v| v.parse().ok()).unwrap_or(4);
    let mut margins: std::collections::VecDeque<f64> = Default::default();
    let mut push_m = |e: &mut Engine, rows: usize, keep: usize, m: &mut std::collections::VecDeque<f64>| -> Result<(), String> {
        if !want_m { return Ok(()); }
        let t = e.top2(rows)?;
        for r in 0..keep.min(rows) { m.push_back((t[r][0] - t[r][1]) as f64); if m.len() > mwin { m.pop_front(); } }
        Ok(())
    };
    while out.len() < n {
        out.push(bonus);
        hist.push(bonus);
        if out.len() >= n || !on_commit(&out) {
            break;
        }
        let tc = Instant::now();
        let (cm, cp) = if kmax_copy > 0 { copy_proposal_m(&hist, 3, 12, kmax_copy) } else { (0, vec![]) };
        let info = RoundInfo { round: rounds, produced: out.len(), remaining: n - out.len(), copy: &cp, copy_match: cm, pending: e.pending(), has_dspark: use_dspark && e.has_drafter, kmax_dspark, kmax_copy,
            margin: if margins.is_empty() { f64::NAN } else { margins.iter().sum::<f64>() / margins.len() as f64 } };
        let (kind, k) = pol.decide(&info);
        let mut rec = RoundRec { round: rounds, pos: out.len(), kind, copy_match: cm, copy_len: cp.len(), pending: info.pending, dspark_rate: pol.dspark_rate(), pred: pol.pred(), ..Default::default() };
        rec.t_ctl = tc.elapsed().as_secs_f64();
        hs.ctl_secs += rec.t_ctl;
        if kind == 0 || k == 0 {
            rec.kind = 0;
            let t1 = Instant::now();
            let pos_p = e.pos();
            let mut am = e.forward(&[bonus], false, true)?;
            if diag_pass { log_rows(e, &mut hs, pos_p, &am); }
            rec.t_verify = t1.elapsed().as_secs_f64();
            push_m(e, 1, 1, &mut margins)?;
            apply_force(&mut am, out.len());
            rec.committed = 1;
            hs.plain.rounds += 1; hs.plain.tokens += 1; hs.plain.secs += rec.t_verify;
            st.cycles += 1; st.hist[0] += 1;
            bonus = am[0];
            if e.has_drafter && e.pending() > pol.ingest_limit() { let t = Instant::now(); e.ingest_pending()?; rec.t_ingest = t.elapsed().as_secs_f64(); hs.ingest_secs += rec.t_ingest; }
        } else {
            let drafts: Vec<i32> = if kind == 1 {
                let t0 = Instant::now();
                e.ingest_pending()?;
                let ti = t0.elapsed().as_secs_f64();
                let (d7, cf) = e.draft_conf(bonus)?;
                rec.t_ingest = ti; rec.t_draft = t0.elapsed().as_secs_f64() - ti;
                hs.ingest_secs += rec.t_ingest; hs.draft_secs += rec.t_draft;
                rec.cand = 7;
                let k = pol.trim(&cf, k.min(7));
                d7[..k].to_vec()
            } else { rec.cand = cp.len(); cp[..k.min(cp.len())].to_vec() };
            let k = drafts.len();
            rec.k = k;
            let mut ids = vec![bonus];
            ids.extend_from_slice(&drafts);
            let t1 = Instant::now();
            let pos_v = e.pos();
            let mut am = if k == 0 { e.forward(&ids, false, true)? } else { e.verify(&ids)? };
            rec.t_verify = t1.elapsed().as_secs_f64();
            apply_force(&mut am, out.len());
            let mut acc = 0;
            while acc < k && am[acc] == drafts[acc] { acc += 1; }
            if diag_pass { log_rows(e, &mut hs, pos_v, &am); }
            let t2 = Instant::now();
            let fb = if k == 0 { None } else { near_tie_row(e, tau, ids.len(), acc)? };
            let fb_tok = if k == 0 { None } else if let Some(r) = fb {
                // near tie in an accepted row (XI_NEARTIE experiment): keep ids[..r], re-run ids[r] with T = 1
                let tf = Instant::now();
                e.commit(r)?;
                let pos1 = e.pos();
                let am1 = e.forward(&[ids[r]], false, true)?;
                if diag_pass { log_rows(e, &mut hs, pos1, &am1); }
                hs.fallbacks += 1; hs.fallback_lost += acc - r; if am1[0] != am[r] { hs.fallback_changed += 1; }
                hs.fallback_secs += tf.elapsed().as_secs_f64();
                Some((r, am1[0]))
            } else { e.commit(1 + acc)?; None };
            rec.t_commit = t2.elapsed().as_secs_f64();
            push_m(e, ids.len(), 1 + acc, &mut margins)?;
            rec.acc = acc;
            rec.committed = 1 + acc;
            let dt = rec.t_verify + rec.t_commit;
            if kind == 1 {
                hs.dspark_diag.add(7, k, acc, rec.t_verify, rec.t_commit);
                hs.dspark.rounds += 1; hs.dspark.tokens += 1 + acc; hs.dspark.secs += rec.t_ingest + rec.t_draft + dt;
            } else {
                hs.copy_diag.add(cp.len(), k, acc, rec.t_verify, rec.t_commit);
                hs.copy.rounds += 1; hs.copy.tokens += 1 + acc; hs.copy.secs += dt;
            }
            st.cycles += 1; st.hist[acc.min(8)] += 1; st.drafted += k; st.accepted += acc;
            let (acc, nb) = match fb_tok { Some(x) => x, None => (acc, am[acc]) };
            for j in 0..acc { out.push(drafts[j]); hist.push(drafts[j]); }
            bonus = nb;
            if kind == 2 && e.has_drafter && e.pending() > pol.ingest_limit() { let t = Instant::now(); e.ingest_pending()?; rec.t_ingest = t.elapsed().as_secs_f64(); hs.ingest_secs += rec.t_ingest; }
        }
        pol.observe(&rec);
        if let Some(f) = rlog.as_mut() { use std::io::Write; writeln!(f, "{}", rec.json()).unwrap(); }
        rounds += 1;
    }
    out.truncate(n);
    if let Ok(p) = std::env::var("XI_DUMP_OUT") { std::fs::write(p, out.iter().map(|x| x.to_string()).collect::<Vec<_>>().join(",")).unwrap(); }
    Ok((out, st, hs))
}

/// Speculative decoding with the model's own DSpark drafter. Draft length is chosen per cycle (`Adaptive`);
/// `block` caps the verified tokens per cycle (<= 8). Output is identical to plain greedy decoding.
pub fn generate_dspark(e: &mut Engine, prompt: &[i32], n: usize, block: usize) -> Result<(Vec<i32>, SpecStats), String> {
    let mut out = vec![];
    let mut st = SpecStats::default();
    let mut pol = Adaptive::new();
    let fixed: Option<usize> = std::env::var("XIK_FIXED_K").ok().and_then(|v| v.parse().ok());
    let mut bonus = e.prefill_drafting(prompt)?;
    while out.len() < n {
        out.push(bonus);
        if out.len() >= n {
            break;
        }
        let k = fixed.unwrap_or_else(|| pol.choose((block - 1).min(7)));
        let mut ids = vec![bonus];
        let mut drafts: Vec<i32> = vec![];
        if k > 0 {
            let t0 = std::time::Instant::now();
            let d7 = e.draft(bonus)?;
            st.t_draft += t0.elapsed().as_secs_f64();
            drafts = d7[..k].to_vec();
            ids.extend_from_slice(&drafts);
        }
        let t1 = std::time::Instant::now();
        let am = e.verify(&ids)?;
        st.t_verify += t1.elapsed().as_secs_f64();
        let mut acc = 0;
        while acc < drafts.len() && am[acc] == drafts[acc] {
            acc += 1;
        }
        let t2 = std::time::Instant::now();
        e.commit(1 + acc)?;
        e.ingest(1 + acc)?;
        st.t_commit += t2.elapsed().as_secs_f64();
        st.cycles += 1;
        st.hist[acc] += 1;
        if k > 0 {
            pol.update(k, acc);
        }
        if std::env::var("XIK_DEBUG_DRAFT").is_ok() && st.cycles <= 14 {
            eprintln!("cycle {} k {} anchor {} drafts {:?} target {:?} acc {}", st.cycles, k, bonus, drafts, &am[..am.len().min(8)], acc);
        }
        st.drafted += drafts.len();
        st.accepted += acc;
        for j in 0..acc {
            out.push(drafts[j]);
        }
        bonus = am[acc];
    }
    out.truncate(n);
    Ok((out, st))
}

/// Fully decomposed DSpark cycles with a fixed draft length `k` (k = 0: plain steps). GPU timestamps of every kernel
/// (draft / verify / commit+ingest segments) plus host wall time per segment. Returns the report as text.
pub fn profile_cycles(e: &mut Engine, prompt: &[i32], cycles: usize, k: usize) -> Result<String, String> {
    let mut bonus = e.prefill_drafting(prompt)?;
    // warm-up cycles (JIT, caches)
    for _ in 0..3 {
        let mut ids = vec![bonus];
        if k > 0 {
            ids.extend_from_slice(&e.draft(bonus)?[..k]);
        }
        let am = e.verify(&ids)?;
        let mut acc = 0;
        while acc + 1 < ids.len() && am[acc] == ids[acc + 1] { acc += 1; }
        e.commit(1 + acc)?;
        e.ingest(1 + acc)?;
        bonus = am[acc];
    }
    e.prof_rec(true);
    let (mut w_draft, mut w_verify, mut w_commit) = (0f64, 0f64, 0f64);
    let mut accepted = 0usize;
    let mut hist = [0usize; 9];
    let wall0 = std::time::Instant::now();
    for _ in 0..cycles {
        let mut ids = vec![bonus];
        if k > 0 {
            e.prof_tag(1);
            let t = std::time::Instant::now();
            let d = e.draft(bonus)?;
            w_draft += t.elapsed().as_secs_f64();
            ids.extend_from_slice(&d[..k]);
        }
        e.prof_tag(2);
        let t = std::time::Instant::now();
        let am = e.verify(&ids)?;
        w_verify += t.elapsed().as_secs_f64();
        let mut acc = 0;
        while acc + 1 < ids.len() && am[acc] == ids[acc + 1] { acc += 1; }
        e.prof_tag(3);
        let t = std::time::Instant::now();
        e.commit(1 + acc)?;
        e.ingest(1 + acc)?;
        w_commit += t.elapsed().as_secs_f64();
        accepted += 1 + acc;
        hist[acc.min(8)] += 1;
        bonus = am[acc];
    }
    let wall = wall0.elapsed().as_secs_f64();
    let segs = e.prof_segments();
    e.prof_rec(false);
    let mut agg = [[0f64; 4]; 4]; // per tag: n, kernels, sum, span
    let mut gap = [0f64; 4]; // idle before this tag's segment (us)
    let mut gn = [0f64; 4];
    let mut prev_end = None::<f64>;
    for s in &segs {
        let t = s[0] as usize;
        if t >= 4 || s[1] == 0.0 { continue; }
        agg[t][0] += 1.0;
        agg[t][1] += s[1];
        agg[t][2] += s[2];
        agg[t][3] += s[3];
        if let Some(pe) = prev_end {
            gap[t] += (s[4] - pe).max(0.0);
            gn[t] += 1.0;
        }
        prev_end = Some(s[5]);
    }
    let first = segs.iter().filter(|s| s[1] > 0.0).map(|s| s[4]).fold(1e30, f64::min);
    let last = segs.iter().filter(|s| s[1] > 0.0).map(|s| s[5]).fold(0.0, f64::max);
    let c = cycles as f64;
    let mut r = String::new();
    r += &format!("k={k}  cycles={cycles}  committed tokens/cycle {:.2}  hist(acc) {:?}\n", accepted as f64 / c, hist);
    r += "segment        kernels  sum-kernel(ms)  GPU-span(ms)  host-wall(ms)  idle-before(ms)\n";
    for (t, name, w) in [(1usize, "draft", w_draft), (2, "verify", w_verify), (3, "commit+ingest", w_commit)] {
        if agg[t][0] == 0.0 { continue; }
        r += &format!("{:<14}{:9.0}{:16.2}{:14.2}{:15.2}{:17.2}\n", name, agg[t][1] / agg[t][0], agg[t][2] / agg[t][0] / 1e3, agg[t][3] / agg[t][0] / 1e3, w / c * 1e3, if gn[t] > 0.0 { gap[t] / gn[t] / 1e3 } else { 0.0 });
    }
    let gpu_total = (last - first) / 1e3 / c;
    let sumk: f64 = (1..=3).map(|t| agg[t][2]).sum::<f64>() / 1e3 / c;
    r += &format!("per cycle: GPU wall {:.2} ms (kernels {:.2} ms, idle {:.2} ms), host wall {:.2} ms\n", gpu_total, sumk, gpu_total - sumk, wall / c * 1e3);
    r += &format!("effective: {:.1} tok/s (host wall), {:.1} tok/s (GPU timeline)\n", accepted as f64 / wall, accepted as f64 / (gpu_total * c / 1e3));
    Ok(r)
}

/// Oracle data: plain greedy decoding (T = 1) of `n` tokens, with the DSpark drafter fed every step; at every position i
/// (anchor = out[i], not yet fed) the 7 DSpark proposals and the copy proposal (as `generate_hybrid_cb` would build it, up to `max_copy`)
/// are recorded with the longest copy match length. The accepted length of every source at every position follows offline by
/// comparison with `out` (greedy target = ground truth, since verification is exact). Written as JSON to `path`.
pub fn oracle_trace(e: &mut Engine, prompt: &[i32], n: usize, max_copy: usize, path: &str) -> Result<Vec<i32>, String> {
    use std::time::Instant;
    let mut cur = e.prefill_drafting(prompt)?;
    let mut hist = prompt.to_vec();
    let mut out = vec![];
    let (mut drafts, mut copies, mut cmatch, mut confs) = (vec![], vec![], vec![], vec![]);
    let (mut tp, mut td, mut ti) = (vec![], vec![], vec![]);
    let top2 = std::env::var("XIK_TOP2").is_ok();
    let mut margins: Vec<f64> = vec![];
    for _ in 0..n {
        out.push(cur);
        hist.push(cur);
        let (m, cp) = copy_proposal_m(&hist, 3, 12, max_copy);
        copies.push(cp);
        cmatch.push(m);
        let t0 = Instant::now();
        e.ingest_pending()?;
        let t1 = Instant::now();
        let (d, cf) = e.draft_conf(cur)?;
        let t2 = Instant::now();
        drafts.push(d.to_vec());
        confs.push(cf.to_vec());
        let am = e.forward(&[cur], false, true)?;
        tp.push(t2.elapsed().as_secs_f64() * 1e3);
        if top2 { let t = e.top2(1)?; margins.push((t[0][0] - t[0][1]) as f64); }
        ti.push((t1 - t0).as_secs_f64() * 1e3);
        td.push((t2 - t1).as_secs_f64() * 1e3);
        cur = am[0];
    }
    let js = |v: &Vec<i32>| format!("[{}]", v.iter().map(|x| x.to_string()).collect::<Vec<_>>().join(","));
    let jf = |v: &Vec<f64>| format!("[{}]", v.iter().map(|x| format!("{x:.4}")).collect::<Vec<_>>().join(","));
    let jl = |v: &Vec<Vec<i32>>| format!("[{}]", v.iter().map(js).collect::<Vec<_>>().join(","));
    let jc = |v: &Vec<Vec<f32>>| format!("[{}]", v.iter().map(|r| format!("[{}]", r.iter().map(|x| format!("{x:.4}")).collect::<Vec<_>>().join(","))).collect::<Vec<_>>().join(","));
    let s = format!("{{\"margin\":{},\"conf\":{},\"prompt\":{},\"out\":{},\"drafts\":{},\"copies\":{},\"copy_match\":{},\"t_plain_ms\":{},\"t_draft_ms\":{},\"t_ingest1_ms\":{}}}",
        jf(&margins), jc(&confs), js(&prompt.to_vec()), js(&out), jl(&drafts), jl(&copies), js(&cmatch.iter().map(|&x| x as i32).collect()), jf(&tp), jf(&td), jf(&ti));
    std::fs::write(path, s).map_err(|e| e.to_string())?;
    Ok(out)
}

/// Verify-width profile (Phase 1 of the long-copy study): after prefilling `prompt`, for every T in `widths` a verify of T tokens of natural
/// text (the prompt's own tokens, as a copy candidate is built from the history) from the same state: host wall of verify(T), of commit(T)
/// (all accepted) and of commit(1) (rollback of T - 1 rows), median of `reps`. Text report, one `WIDTH T verify_ms commit_all_ms commit1_ms` per line.
pub fn width_profile(e: &mut Engine, prompt: &[i32], widths: &[usize], reps: usize) -> Result<String, String> {
    use std::time::Instant;
    let mut r = String::new();
    let med = |mut v: Vec<f64>| { v.sort_by(|a, b| a.partial_cmp(b).unwrap()); v[v.len() / 2] };
    let start = |e: &mut Engine| -> Result<i32, String> {
        e.reset();
        let mut cur = e.prefill(prompt)?;
        for _ in 0..4 { cur = e.forward(&[cur], false, true)?[0]; e.discard_pending(); }
        Ok(cur)
    };
    let mut cur = start(e)?;
    let mut v = vec![];
    for _ in 0..16 { let t = Instant::now(); cur = e.forward(&[cur], false, true)?[0]; v.push(t.elapsed().as_secs_f64() * 1e3); e.discard_pending(); }
    r += &format!("WIDTH 1 {:.3} 0 0\n", med(v));
    for &t in widths {
        if t > e.max_tokens || t > prompt.len() { continue; }
        let ids: Vec<i32> = prompt[prompt.len() - t..].to_vec();
        start(e)?;
        let (mut vv, mut va, mut v1) = (vec![], vec![], vec![]);
        for _ in 0..reps {  // verify T, keep 1 row (rollback of T - 1)
            let t0 = Instant::now(); e.verify(&ids)?; let t1 = Instant::now(); e.commit(1)?; v1.push(t1.elapsed().as_secs_f64() * 1e3); vv.push((t1 - t0).as_secs_f64() * 1e3);
            e.discard_pending();
        }
        for _ in 0..3 {  // verify T, keep all rows
            e.verify(&ids)?; let t2 = Instant::now(); e.commit(t)?; va.push(t2.elapsed().as_secs_f64() * 1e3);
            e.discard_pending();
        }
        r += &format!("WIDTH {t} {:.3} {:.3} {:.3}\n", med(vv), med(va), med(v1));
    }
    Ok(r)
}

/// Host wall costs of the round building blocks after prefilling `prompt` (the quantities the controller pays):
/// verify(T) + commit(c) for T = 1..=64, a plain step, a draft, and ingest of p pending tokens. Text report, one `COST key value_ms` per line.
pub fn cost_profile(e: &mut Engine, prompt: &[i32]) -> Result<String, String> {
    use std::time::Instant;
    let mut r = String::new();
    let mut cur = e.prefill_drafting(prompt)?;
    let med = |mut v: Vec<f64>| { v.sort_by(|a, b| a.partial_cmp(b).unwrap()); v[v.len() / 2] };
    for _ in 0..6 { cur = e.forward(&[cur], false, true)?[0]; }
    e.ingest_pending()?;
    let mut v = vec![];
    for _ in 0..24 { let t = Instant::now(); cur = e.forward(&[cur], false, true)?[0]; v.push(t.elapsed().as_secs_f64() * 1e3); }
    r += &format!("COST plain {:.3}\n", med(v));
    e.ingest_pending()?;
    let mut v = vec![];
    for _ in 0..16 { let t = Instant::now(); e.draft(cur)?; v.push(t.elapsed().as_secs_f64() * 1e3); }
    r += &format!("COST draft {:.3}\n", med(v));
    for &p in &[1usize, 2, 4, 8, 16, 32, 64, 128] {
        let mut v = vec![];
        for _ in 0..5 {
            for _ in 0..p { cur = e.forward(&[cur], false, true)?[0]; }
            let t = Instant::now(); e.ingest_pending()?; v.push(t.elapsed().as_secs_f64() * 1e3);
        }
        r += &format!("COST ingest{p} {:.3}\n", med(v));
    }
    let toks: Vec<i32> = prompt.iter().rev().take(64).rev().cloned().collect();
    for t in 2..=64usize {
        if t > e.max_tokens { break; }
        let ids: Vec<i32> = (0..t).map(|j| if j == 0 { cur } else { toks[j % toks.len()] }).collect();
        let (mut vv, mut vc) = (vec![], vec![]);
        for _ in 0..7 {
            let t0 = Instant::now();
            e.verify(&ids)?;
            let t1 = Instant::now();
            e.commit(1)?;
            vv.push((t1 - t0).as_secs_f64() * 1e3); vc.push(t1.elapsed().as_secs_f64() * 1e3);
            e.discard_pending();
        }
        r += &format!("COST verify{t} {:.3}\nCOST commit{t} {:.3}\n", med(vv), med(vc));
    }
    Ok(r)
}
