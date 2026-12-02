//! Safe wrapper over libxik.
use crate::{ffi, loader::Safetensors};
use std::{ffi::CString, path::Path};

pub const VOCAB_U: usize = 200058;

pub struct Engine {
    ctx: *mut ffi::XikCtx,
    pub max_tokens: usize,
    /// prompt chunk width of `prefill` (XI_PREFILL_CHUNK, default max_tokens): lets a wide verify width keep the prefill passes of a narrower build
    pub prefill_chunk: usize,
    pub logits: Vec<f32>,
    pub has_drafter: bool,
}

fn last_error() -> String {
    unsafe { std::ffi::CStr::from_ptr(ffi::xik_last_error()).to_string_lossy().into_owned() }
}

impl Engine {
    pub fn new(model_dir: &Path, max_ctx: usize, max_tokens: usize) -> Result<Self, String> {
        let ctx = unsafe { ffi::xik_create(max_ctx as i32, max_tokens as i32) };
        if ctx.is_null() {
            return Err(last_error());
        }
        let st = Safetensors::open(&model_dir.join("model-00001-of-00001.safetensors"))?;
        for t in st.tensors.iter().filter(|t| t.name.starts_with("model.llm.")) {
            let name = CString::new(t.name.as_str()).unwrap();
            let b = st.bytes(t);
            if unsafe { ffi::xik_upload(ctx, name.as_ptr(), 2, b.as_ptr().cast(), b.len()) } != 0 {
                return Err(last_error());
            }
        }
        let mtp = model_dir.join("mtp.safetensors");
        let mut has_drafter = false;
        if mtp.exists() && std::env::var("XIK_NO_DRAFTER").is_err() {
            let sm = Safetensors::open(&mtp)?;
            for t in sm.tensors.iter() {
                let name = CString::new(format!("mtp.{}", t.name)).unwrap();
                let b = sm.bytes(t);
                if unsafe { ffi::xik_upload(ctx, name.as_ptr(), 2, b.as_ptr().cast(), b.len()) } != 0 {
                    return Err(last_error());
                }
            }
            has_drafter = true;
        }
        if unsafe { ffi::xik_finalize(ctx) } != 0 {
            return Err(last_error());
        }
        let prefill_chunk = std::env::var("XI_PREFILL_CHUNK").ok().and_then(|v| v.parse().ok()).unwrap_or(max_tokens).clamp(1, max_tokens);
        Ok(Self { ctx, max_tokens, prefill_chunk, logits: vec![0.0; VOCAB_U], has_drafter })
    }

    pub fn reset(&mut self) {
        unsafe { ffi::xik_reset(self.ctx) }
    }
    pub fn pos(&self) -> usize {
        unsafe { ffi::xik_pos(self.ctx) as usize }
    }

    /// Runs `ids` (<= max_tokens). Fills `self.logits` (last token) when `want_logits`;
    /// returns the greedy next token after every position when `want_argmax`.
    pub fn forward(&mut self, ids: &[i32], want_logits: bool, want_argmax: bool) -> Result<Vec<i32>, String> {
        let mut am = vec![0i32; if want_argmax { ids.len() } else { 0 }];
        let r = unsafe {
            ffi::xik_forward(
                self.ctx,
                ids.as_ptr(),
                ids.len() as i32,
                if want_logits { self.logits.as_mut_ptr() } else { std::ptr::null_mut() },
                if want_argmax { am.as_mut_ptr() } else { std::ptr::null_mut() },
            )
        };
        if r != 0 {
            return Err(last_error());
        }
        Ok(am)
    }

    /// Speculative verification of `ids`: returns the greedy token after every position.
    /// Nothing is committed until `commit(n)`.
    pub fn verify(&mut self, ids: &[i32]) -> Result<Vec<i32>, String> {
        let mut am = vec![0i32; ids.len()];
        if unsafe { ffi::xik_verify(self.ctx, ids.as_ptr(), ids.len() as i32, am.as_mut_ptr()) } != 0 {
            return Err(last_error());
        }
        Ok(am)
    }
    /// Keep the first `n` tokens of the last `verify`.
    pub fn commit(&mut self, n: usize) -> Result<(), String> {
        if unsafe { ffi::xik_commit(self.ctx, n as i32) } != 0 {
            return Err(last_error());
        }
        Ok(())
    }

    /// Feed all pending target hidden states (kept in a ring since the last call) to the drafter's context.
    pub fn ingest_pending(&mut self) -> Result<(), String> {
        if unsafe { ffi::xik_ingest_pending(self.ctx) } != 0 {
            return Err(last_error());
        }
        Ok(())
    }
    /// Compatibility: ingest everything pending (the argument is ignored).
    pub fn ingest(&mut self, _n: usize) -> Result<(), String> {
        self.ingest_pending()
    }
    /// Plain decoding never drafts: forget the backlog (the drafter context would have a gap afterwards).
    pub fn discard_pending(&mut self) {
        unsafe { ffi::xik_discard_pending(self.ctx) }
    }
    /// Top-1 / top-2 softcapped logits of the rows of the last forward / verify (needs XIK_TOP2=1 before the first forward).
    pub fn top2(&mut self, rows: usize) -> Result<Vec<[f32; 2]>, String> {
        let mut v = vec![0f32; 2 * rows];
        if unsafe { ffi::xik_top2(self.ctx, rows as i32, v.as_mut_ptr()) } != 0 { return Err(last_error()); }
        Ok(v.chunks(2).map(|c| [c[0], c[1]]).collect())
    }
    /// Diagnostics: what 0 logits (row-major rows of the last pass, VOCAB 201024 per row), 1 K cache, 2 V cache, 3 / 4 conv-state buffers of a slot.
    pub fn diag_copy(&mut self, what: i32, slot: i32, offset: usize, n: usize) -> Result<Vec<f32>, String> {
        let mut v = vec![0f32; n];
        if unsafe { ffi::xik_diag_copy(self.ctx, what, slot, offset as _, n as _, v.as_mut_ptr()) } != 0 { return Err(last_error()); }
        Ok(v)
    }
    /// Diagnostics (XIK_DIAG_ROUTE=1): the 8 experts chosen for (layer, pass, position).
    pub fn diag_route(&mut self, layer: i32, pass: i32, pos: i32) -> Option<[i32; 8]> {
        let mut o = [0i32; 8];
        if unsafe { ffi::xik_diag_route(self.ctx, layer, pass, pos, o.as_mut_ptr()) } != 0 { return None; }
        Some(o)
    }
    pub fn diag_route_clear(&mut self) { unsafe { ffi::xik_diag_route_clear() } }
    pub fn pending(&self) -> usize {
        unsafe { ffi::xik_pending(self.ctx) as usize }
    }
    /// DSpark: 7 tokens proposed after `anchor`.
    pub fn draft(&mut self, anchor: i32) -> Result<[i32; 7], String> {
        let mut o = [0i32; 7];
        if unsafe { ffi::xik_draft(self.ctx, anchor, o.as_mut_ptr()) } != 0 {
            return Err(last_error());
        }
        Ok(o)
    }
    /// Compute the top-1 / top-2 logits of every row from now on (read with `top2`).
    pub fn set_top2(&mut self, on: bool) { unsafe { ffi::xik_set_top2(self.ctx, on as _) } }
    /// DSpark proposals with the drafter's top-1 probability of each (-1 when unavailable).
    pub fn draft_conf(&mut self, anchor: i32) -> Result<([i32; 7], [f32; 7]), String> {
        let (mut o, mut p) = ([0i32; 7], [0f32; 7]);
        if unsafe { ffi::xik_draft_conf(self.ctx, anchor, o.as_mut_ptr(), p.as_mut_ptr()) } != 0 {
            return Err(last_error());
        }
        Ok((o, p))
    }
    /// Prefill that also feeds the drafter context.
    pub fn prefill_drafting(&mut self, ids: &[i32]) -> Result<i32, String> {
        let mut last = 0;
        for ch in ids.chunks(self.prefill_chunk) {
            last = self.forward(ch, false, true)?.pop().unwrap();
            self.ingest_pending()?;
        }
        Ok(last)
    }

    /// Chunked prefill; returns the greedy token after the last prompt token.
    pub fn prefill(&mut self, ids: &[i32]) -> Result<i32, String> {
        let mut last = 0;
        for ch in ids.chunks(self.prefill_chunk) {
            last = self.forward(ch, false, true)?.pop().unwrap();
            if self.pending() > 128 {
                self.discard_pending(); // plain prefill: the drafter is not used for this sequence
            }
        }
        Ok(last)
    }

    pub fn mem(&self) -> [u64; 8] {
        let mut o = [0u64; 8];
        unsafe { ffi::xik_mem(self.ctx, o.as_mut_ptr()) };
        o
    }
    /// Debug: residual stream after every visit of the next forward(s) is copied to `buf` ([48][T][2304] f32). Null disables.
    pub fn set_trace(&mut self, buf: *mut f32) {
        unsafe { ffi::xik_trace(self.ctx, buf) }
    }
    pub fn set_moe_cfg(&mut self, cfg: i32) {
        unsafe { ffi::xik_set_moe_cfg(self.ctx, cfg) }
    }
    /// (microseconds per call, expert-weight bytes touched) of one NVFP4 expert kernel run back to back.
    pub fn moe_split_bench(&mut self, layer: i32, t: i32, h: i32, reps: i32, tile: i32) -> Result<([f64; 8], i64), String> {
        let mut out = [0f64; 8]; let mut mism: std::os::raw::c_long = 0;
        if unsafe { ffi::xik_moe_split_bench(self.ctx, layer, t, h, reps, tile, out.as_mut_ptr(), &mut mism) } != 0 { return Err(last_error()); }
        Ok((out, mism as i64))
    }
    pub fn bench_moe(&mut self, layer: i32, kind: i32, cfg: i32, t: i32, iters: i32) -> Result<(f64, f64), String> {
        let (mut us, mut by) = (0f64, 0f64);
        if unsafe { ffi::xik_bench_moe(self.ctx, layer, kind, cfg, t, iters, &mut us, &mut by) } != 0 {
            return Err(last_error());
        }
        Ok((us, by))
    }
    /// NVFP4 microbenchmark variants (var 0..3, na accumulators, rot layer rotation): (wall us/call, GPU event us/call).
    pub fn bench_fp4var(&mut self, var: i32, na: i32, rot: i32, iters: i32) -> Result<(f64, f64), String> {
        let (mut us, mut dur) = (0f64, 0f64);
        if unsafe { ffi::xik_bench_fp4var(self.ctx, var, na, rot, iters, &mut us, &mut dur) } != 0 {
            return Err(last_error());
        }
        Ok((us, dur))
    }
    /// Write the expert ids / routing weights recorded under XIK_ROUTE_REC=1 (one entry per T=1 router call) to a file.
    pub fn route_dump(&mut self, path: &str) -> Result<(), String> {
        let c = std::ffi::CString::new(path).unwrap();
        if unsafe { ffi::xik_route_dump(self.ctx, c.as_ptr()) } != 0 { return Err(last_error()); }
        Ok(())
    }
    pub fn test_ctl(&mut self) -> Result<(), String> { if unsafe { ffi::xik_test_ctl(self.ctx) } != 0 { return Err(last_error()); } Ok(()) }
    pub fn tanh_dump(&mut self, path: &str) -> Result<(), String> { let c = std::ffi::CString::new(path).unwrap(); if unsafe { ffi::xik_tanh_dump(self.ctx, c.as_ptr()) } != 0 { return Err(last_error()); } Ok(()) }
    pub fn bench_w3(&mut self, rows: i32, k: i32, fmt: i32, ksd: i32, gs: i32, iters: i32, check: bool) -> Result<(f64, f64), String> { let (mut us, mut er) = (0f64, 0f64); if unsafe { ffi::xik_bench_w3(self.ctx, rows, k, fmt, ksd, gs, iters, check as i32, &mut us, &mut er) } != 0 { return Err(last_error()); } Ok((us, er)) }
    pub fn bench_w4(&mut self, rows: i32, k: i32, ksd: i32, iters: i32, check: bool) -> Result<(f64, f64), String> { let (mut us, mut er) = (0f64, 0f64); if unsafe { ffi::xik_bench_w4(self.ctx, rows, k, ksd, iters, check as i32, &mut us, &mut er) } != 0 { return Err(last_error()); } Ok((us, er)) }
    pub fn actstats_dump(&mut self, path: &str) -> Result<(), String> { let c = std::ffi::CString::new(path).unwrap(); if unsafe { ffi::xik_actstats_dump(self.ctx, c.as_ptr()) } != 0 { return Err(last_error()); } Ok(()) }
    pub fn probe_dpas(&mut self) { unsafe { ffi::xik_probe_dpas(self.ctx); } }
    pub fn bench_launch(&mut self, n: i32, kind: i32) -> f64 {
        unsafe { ffi::xik_bench_launch(self.ctx, n, kind) }
    }
    pub fn prof_rec(&mut self, on: bool) {
        unsafe { ffi::xik_prof_rec(self.ctx, on as i32) }
    }
    pub fn prof_tag(&mut self, tag: i32) {
        unsafe { ffi::xik_prof_tag(self.ctx, tag) }
    }
    /// per segment: (tag, kernels, sum of kernel us, GPU span us, start us, end us)
    pub fn prof_segments(&mut self) -> Vec<[f64; 6]> {
        let mut buf = vec![0f64; 6 * 4096];
        let n = unsafe { ffi::xik_prof_segments(self.ctx, buf.as_mut_ptr(), 4096) } as usize;
        (0..n).map(|i| [buf[i * 6], buf[i * 6 + 1], buf[i * 6 + 2], buf[i * 6 + 3], buf[i * 6 + 4], buf[i * 6 + 5]]).collect()
    }
    /// cold single-projection benchmark: (us per call, logical bytes, fp8 weights?)
    pub fn bench_dense(&mut self, which: i32, t: i32, iters: i32) -> Result<(f64, f64, bool), String> {
        let (mut us, mut by, mut f8) = (0f64, 0f64, 0i32);
        if unsafe { ffi::xik_bench_dense(self.ctx, which, t, iters, &mut us, &mut by, &mut f8) } != 0 {
            return Err(last_error());
        }
        Ok((us, by, f8 != 0))
    }
    pub fn layout_report(&self, layer: i32) {
        unsafe { ffi::xik_layout_report(self.ctx, layer) }
    }
    pub fn prof(&mut self, on: bool) {
        unsafe { ffi::xik_prof_enable(self.ctx, on as i32) }
    }
    pub fn prof_us(&mut self) -> [f64; 16] {
        let mut a = [0f64; 16];
        unsafe { ffi::xik_prof_get(self.ctx, a.as_mut_ptr()) };
        a
    }
}

impl Drop for Engine {
    fn drop(&mut self) {
        unsafe { ffi::xik_destroy(self.ctx) }
    }
}
