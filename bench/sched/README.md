# Adaptive speculative scheduler: data, scripts, results

Docs: `docs/xmx-backend-study.md` section 28. Code: `src/sched.rs` (policy), `src/spec.rs` (`generate_hybrid_pol`: executor,
`RoundRec` per-round log, `oracle_trace`, `cost_profile`), `src/bin/xi-sim.rs` (offline replay of a policy on oracle traces).

## Prompt set (`prompts/`)

| set | prompts | use |
|---|---|---|
| tuning | code, history, prose, repeat, edit_py, jsonl (the existing 6 tasks, raw text), std (llamaperf standard-1 fixed-a, chat format), reasoning_v1, code_v1 (LocalMaxxing canonical prompts, chat format, fixed nonce) | priors and parameters |
| held out | h_sqlfix, h_summary, h_csv, h_jp (written after the tuning set was fixed, chat format) | never used to tune |

No prompt is identified by the scheduler: it sees only the history (copy proposal, suffix-match length), the target's top-1 / top-2
margins, measured costs and acceptance.

## Files

- `oracle/<p>.oracle.json`: plain greedy output (256 tokens) and, at every position, the 7 DSpark proposals with the drafter's top-1
  probabilities, the copy proposal (up to 63 tokens) with its suffix-match length, and the target's top-1 / top-2 margin
  (`xi-run --oracle`, XIK_TOP2=1). Acceptance of any proposal at any position = prefix match with the output (verification is exact).
- `cost_std_dev0.log`: `xi-run --cost-profile` (host wall per verify(T) + commit, T = 2..64, diverse tokens: pessimistic);
  `cost_real.log`: T <= 8 from the medians of real hybrid rounds, T > 8 profile x 0.83 (used by the simulator and the oracle).
- `runs/<variant>/<p>.<mode>.{log,ids,rounds}`: GPU runs (`--bench 3`, decode-only median), token ids of the last run, per-round
  JSON lines (`XI_ROUND_LOG`: kind, candidate / proposed / accepted / committed tokens, copy-match length, ingest / draft / verify /
  commit / decision times, DSpark speed estimate, predicted and realised tok/s). Variants: `old` (controller of 4510fb7: plain,
  copy-only, DSpark-only, hybrid), `new1..new3` (successive versions of the new scheduler, new3 = final), `abl_*` (ablations of new3).
- `state5_<p>.txt`: `xi-diverge` section 5: K / V / conv state / routing after a hybrid run vs plain steps over the same positions.
- `oracle.py` (hindsight bound), `rounds.py` (per-round loss analysis), `compare.py` (table), `*.sh` (runners).

## Reproduce

```bash
cd /data/inkling   # model, k3env.sh, rundev.sh as in bench/localmaxxing
sched/oracle.sh 0 code history ...                       # oracle traces (xi-run --oracle)
sched/modes.sh 0 <target>/release sched/new3 3 "plain copy dspark hybrid" code ...   # XI_SCHED=old for the old controller
python3 bench/sched/compare.py cost_real.log <oracle dir> plain=old:plain old=old:hybrid new=new3:hybrid
xi-sim cost_real.log 63 <oracle dir>/*.oracle.json      # offline replay (XI_SIM_SEEDS=8 for the randomised variants)
```
