//! Minimal OpenAI-compatible HTTP server for XeInkling (for local benchmarks such as llamaperf-bench).
//! Listens on 127.0.0.1 only. Endpoints: GET /v1/models, POST /v1/chat/completions (stream or not; usage in the last chunk).
//! Decoding: greedy on one B60, plain or (XI_SPEC=1) hybrid speculative (same output as plain greedy by construction) (temperature is ignored: the engine is greedy). One request at a time.
//! usage: xi-serve <model_dir> [port]        env: XI_MAX_CTX (default 4096), XI_MAX_TOKENS (prefill chunk, default 256), XI_MODEL_ID
use std::io::{BufRead, BufReader, Read, Write};
use std::net::{TcpListener, TcpStream};
use std::path::PathBuf;
use std::time::{SystemTime, UNIX_EPOCH};
use xeinkling::Engine;

struct Srv {
    e: Engine,
    tok: tokenizers::Tokenizer,
    stop: Vec<i32>,
    model_id: String,
    max_ctx: usize,
    spec: bool, // XI_SPEC=1: hybrid speculative decoding (copy proposals + DSpark drafter), output = greedy plain decoding
}

fn now_secs() -> u64 { SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs()).unwrap_or(0) }

fn send(s: &mut TcpStream, status: &str, ctype: &str, body: &str) {
    let _ = write!(s, "HTTP/1.1 {status}\r\nContent-Type: {ctype}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}", body.len());
    let _ = s.flush();
}

fn err(s: &mut TcpStream, status: &str, msg: &str) {
    send(s, status, "application/json", &serde_json::json!({"error": {"message": msg, "type": "invalid_request_error"}}).to_string());
}

/// Inkling chat format: <|message_role|><|content_text|>text<|end_message|> per message, then <|message_model|><|content_text|> to answer directly.
fn build_prompt(messages: &serde_json::Value) -> Result<String, String> {
    let arr = messages.as_array().ok_or("messages must be an array")?;
    let mut p = String::new();
    for m in arr {
        let role = m["role"].as_str().unwrap_or("user");
        let tag = match role { "system" | "developer" => "<|message_system|>", "assistant" => "<|message_model|>", "tool" => "<|message_tool|>", _ => "<|message_user|>" };
        let content = match &m["content"] {
            serde_json::Value::String(s) => s.clone(),
            serde_json::Value::Array(parts) => parts.iter().filter_map(|x| x["text"].as_str()).collect::<Vec<_>>().join(""),
            _ => String::new(),
        };
        p.push_str(tag); p.push_str("<|content_text|>"); p.push_str(&content); p.push_str("<|end_message|>");
    }
    p.push_str("<|message_model|><|content_text|>");
    Ok(p)
}

fn chat(srv: &mut Srv, s: &mut TcpStream, body: &str) {
    let req: serde_json::Value = match serde_json::from_str(body) { Ok(v) => v, Err(e) => return err(s, "400 Bad Request", &format!("bad JSON: {e}")) };
    let prompt = match build_prompt(&req["messages"]) { Ok(p) => p, Err(e) => return err(s, "400 Bad Request", &e) };
    let stream = req["stream"].as_bool().unwrap_or(false);
    let spec = srv.spec;
    let max_new = req["max_tokens"].as_u64().or(req["max_completion_tokens"].as_u64()).unwrap_or(512) as usize;
    let ids: Vec<i32> = srv.tok.encode(prompt.as_str(), false).unwrap().get_ids().iter().map(|&x| x as i32).collect();
    if ids.len() + max_new + 8 > srv.max_ctx { return err(s, "400 Bad Request", &format!("prompt {} + max_tokens {} exceeds the context window {}", ids.len(), max_new, srv.max_ctx)); }
    let id = format!("chatcmpl-{}", now_secs());
    let created = now_secs();
    let model = srv.model_id.clone();
    let chunk = |delta: serde_json::Value, finish: Option<&str>| serde_json::json!({"id": id, "object": "chat.completion.chunk", "created": created, "model": model, "choices": [{"index": 0, "delta": delta, "finish_reason": finish}]});
    if stream {
        let _ = write!(s, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n");
        let _ = write!(s, "data: {}\n\n", chunk(serde_json::json!({"role": "assistant", "content": ""}), None));
        let _ = s.flush();
    }
    srv.e.reset();
    let t_start = std::time::Instant::now();
    let mut prefill_ms = 0.0f64;
    let (mut draft_n, mut draft_acc) = (0usize, 0usize);
    let mut emitted = String::new();
    let mut finish = "length";
    let mut spec_stats = serde_json::Value::Null;
    let Srv { e, tok, stop, .. } = srv;
    // emit the text of `toks` not yet sent (holds back an incomplete UTF-8 tail)
    let emit = |s: &mut TcpStream, toks: &[u32], emitted: &mut String| {
        let text = tok.decode(toks, true).unwrap_or_default();
        if !text.ends_with('\u{FFFD}') && text.len() > emitted.len() && text.starts_with(emitted.as_str()) {
            let _ = write!(s, "data: {}\n\n", chunk(serde_json::json!({"content": &text[emitted.len()..]}), None));
            let _ = s.flush();
            *emitted = text;
        }
    };
    let out: Vec<u32> = if spec {
        let mut stopped = false;
        let max_copy: usize = std::env::var("XI_MAX_COPY").ok().and_then(|v| v.parse().ok()).unwrap_or(63);
        let r = xeinkling::spec::generate_hybrid_cb(e, &ids, max_new, 8, max_copy, true, &mut |o: &[i32]| {
            let cut = o.iter().position(|t| stop.contains(t));
            let toks: Vec<u32> = o[..cut.unwrap_or(o.len())].iter().map(|&x| x as u32).collect();
            if stream { emit(s, &toks, &mut emitted); }
            if cut.is_some() { stopped = true; }
            cut.is_none()
        });
        let (o, _st, hs) = match r { Ok(v) => v, Err(e2) => { if !stream { err(s, "500 Internal Server Error", &e2); } return; } };
        let cut = o.iter().position(|t| stop.contains(t));
        if cut.is_some() || stopped { finish = "stop"; }
        let drafted = hs.copy_diag.k_sum + hs.dspark_diag.k_sum;
        let accepted = hs.copy_diag.acc_sum + hs.dspark_diag.acc_sum;
        prefill_ms = hs.prefill_secs * 1e3; draft_n = drafted; draft_acc = accepted;
        spec_stats = serde_json::json!({"draft_tokens": drafted, "accepted_tokens": accepted,
            "copy": {"rounds": hs.copy_diag.rounds, "draft": hs.copy_diag.k_sum, "accepted": hs.copy_diag.acc_sum},
            "dspark": {"rounds": hs.dspark_diag.rounds, "draft": hs.dspark_diag.k_sum, "accepted": hs.dspark_diag.acc_sum},
            "plain_rounds": hs.plain.rounds, "scheduler": std::env::var("XI_SCHED").unwrap_or("new".into())});
        eprintln!("xi-serve spec: {}", spec_stats);
        o[..cut.unwrap_or(o.len())].iter().map(|&x| x as u32).collect()
    } else {
        let mut out: Vec<u32> = vec![];
        let mut cur = match e.prefill(&ids) { Ok(t) => t, Err(e2) => { if !stream { err(s, "500 Internal Server Error", &e2); } return; } };
        prefill_ms = t_start.elapsed().as_secs_f64() * 1e3;
        loop {
            if stop.contains(&cur) { finish = "stop"; break; }
            out.push(cur as u32);
            if stream { emit(s, &out, &mut emitted); }
            if out.len() >= max_new { break; }
            cur = match e.forward(&[cur], false, true) { Ok(v) => v[0], Err(_) => break };
            if e.pending() > 128 { e.discard_pending(); }
        }
        out
    };
    let text = tok.decode(&out, true).unwrap_or_default();
    let mut usage = serde_json::json!({"prompt_tokens": ids.len(), "completion_tokens": out.len(), "total_tokens": ids.len() + out.len()});
    if !spec_stats.is_null() { usage["xi_spec"] = spec_stats; }
    // llama.cpp-style per-request engine timings (server-side wall clock; predicted_* covers the decode after the first token)
    let total_ms = t_start.elapsed().as_secs_f64() * 1e3;
    let pred_ms = (total_ms - prefill_ms).max(1e-3);
    let mut timings = serde_json::json!({"prompt_n": ids.len(), "prompt_ms": prefill_ms, "prompt_per_second": ids.len() as f64 / (prefill_ms / 1e3).max(1e-9),
        "predicted_n": out.len(), "predicted_ms": pred_ms, "predicted_per_second": out.len().saturating_sub(1) as f64 / (pred_ms / 1e3)});
    if spec { timings["draft_n"] = serde_json::json!(draft_n); timings["draft_n_accepted"] = serde_json::json!(draft_acc); }
    if stream {
        if text.len() > emitted.len() && text.starts_with(&emitted) {
            let _ = write!(s, "data: {}\n\n", chunk(serde_json::json!({"content": &text[emitted.len()..]}), None));
        }
        let mut last = chunk(serde_json::json!({}), Some(finish));
        last["usage"] = usage;
        last["timings"] = timings;
        let _ = write!(s, "data: {}\n\ndata: [DONE]\n\n", last);
        let _ = s.flush();
    } else {
        let resp = serde_json::json!({"id": id, "object": "chat.completion", "created": created, "model": model,
            "choices": [{"index": 0, "message": {"role": "assistant", "content": text}, "finish_reason": finish}], "usage": usage, "timings": timings});
        send(s, "200 OK", "application/json", &resp.to_string());
    }
}

fn handle(srv: &mut Srv, mut s: TcpStream) {
    let mut r = BufReader::new(s.try_clone().unwrap());
    let mut line = String::new();
    if r.read_line(&mut line).is_err() { return; }
    let parts: Vec<&str> = line.split_whitespace().collect();
    if parts.len() < 2 { return; }
    let (method, path) = (parts[0].to_string(), parts[1].to_string());
    let mut clen = 0usize;
    loop {
        let mut h = String::new();
        if r.read_line(&mut h).is_err() || h == "\r\n" || h.is_empty() { break; }
        if let Some((k, v)) = h.split_once(':') { if k.trim().eq_ignore_ascii_case("content-length") { clen = v.trim().parse().unwrap_or(0); } }
    }
    let mut body = vec![0u8; clen];
    if clen > 0 && r.read_exact(&mut body).is_err() { return; }
    let body = String::from_utf8_lossy(&body).to_string();
    match (method.as_str(), path.as_str()) {
        ("GET", "/v1/models") => send(&mut s, "200 OK", "application/json", &serde_json::json!({"object": "list", "data": [{"id": srv.model_id, "object": "model", "owned_by": "xeinkling"}]}).to_string()),
        ("POST", "/v1/chat/completions") => chat(srv, &mut s, &body),
        _ => err(&mut s, "404 Not Found", "unknown endpoint"),
    }
}

fn main() {
    let a: Vec<String> = std::env::args().collect();
    if a.len() < 2 { eprintln!("usage: xi-serve <model_dir> [port]"); std::process::exit(2); }
    let dir = PathBuf::from(&a[1]);
    let port: u16 = a.get(2).and_then(|x| x.parse().ok()).unwrap_or(8080);
    let max_ctx: usize = std::env::var("XI_MAX_CTX").ok().and_then(|v| v.parse().ok()).unwrap_or(4096);
    let max_tokens: usize = std::env::var("XI_MAX_TOKENS").ok().and_then(|v| v.parse().ok()).unwrap_or(256);
    let tok = tokenizers::Tokenizer::from_file(dir.join("tokenizer.json")).expect("tokenizer");
    let stop: Vec<i32> = ["<|end_message|>", "<|content_model_end_sampling|>", "<|endoftext|>"].iter().filter_map(|t| tok.token_to_id(t)).map(|x| x as i32).collect();
    let e = Engine::new(&dir, max_ctx, max_tokens).expect("engine");
    let model_id = std::env::var("XI_MODEL_ID").unwrap_or("Inkling-2-Mini".to_string());
    let spec = std::env::var("XI_SPEC").map(|v| v == "1").unwrap_or(false);
    let mut srv = Srv { e, tok, stop, model_id, max_ctx, spec };
    let l = TcpListener::bind(("127.0.0.1", port)).expect("bind");
    eprintln!("xi-serve: listening on http://127.0.0.1:{port}/v1 (model {}, {})", srv.model_id, if srv.spec { "hybrid speculative" } else { "plain" });
    for c in l.incoming().flatten() { handle(&mut srv, c); }
}
