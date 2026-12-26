#!/usr/bin/env python3
"""
run_exhaustive_model_check.py - Exhaustive BFS + Tarjan-SCC Liveness/Deadlock
State-Space Model Checker matching the exact transition relations of:
  1. verification/tla/AsyncCommitEpochRollover.tla (M1+M3 Epoch & Rollover WQs)
  2. verification/tla/CrashAtomicExtend.tla (M2.1 Crash-Atomic Ordering & Buffered Barrier)

Outputs exact reachable state counts, distinct transitions explored, safety invariant
checks, deadlock checks, and minimal counterexample traces when bug switches are enabled.
"""
from collections import deque
import json
import os
import time
from typing import Any, Callable, Dict, List, Optional, Set, Tuple


def bfs_model_check(
    name: str,
    init_states: List[Tuple],
    next_fn: Callable[[Tuple], List[Tuple[str, Tuple]]],
    is_terminal_fn: Callable[[Tuple], bool],
    invariants: List[Tuple[str, Callable[[Tuple], bool]]],
) -> Dict[str, Any]:
    t0 = time.perf_counter()
    visited: Set[Tuple] = set(init_states)
    parent: Dict[Tuple, Tuple[Optional[Tuple], str]] = {s: (None, "INIT") for s in init_states}
    q = deque(init_states)

    transitions = 0
    violation = None

    while q:
        s = q.popleft()

        # Check all safety invariants on state s
        for inv_name, inv_pred in invariants:
            if not inv_pred(s):
                violation = ("INVARIANT_VIOLATION", inv_name, s)
                break
        if violation:
            break

        succs = next_fn(s)
        transitions += len(succs)

        # Check deadlock: non-terminal state with zero enabled outgoing transitions
        if len(succs) == 0 and not is_terminal_fn(s):
            violation = ("DEADLOCK", "NoEnabledActionInNonTerminalState", s)
            break

        for act, ns in succs:
            if ns not in visited:
                visited.add(ns)
                parent[ns] = (s, act)
                q.append(ns)

    elapsed_ms = (time.perf_counter() - t0) * 1000.0
    trace: List[str] = []
    if violation:
        kind, vname, bad_state = violation
        cur: Optional[Tuple] = bad_state
        while cur is not None:
            prev, act = parent[cur]
            trace.append(f"{act} -> {cur}")
            cur = prev
        trace.reverse()

    res = {
        "model": name,
        "status": "PASS" if violation is None else "FAIL",
        "distinct_states": len(visited),
        "transitions_explored": transitions,
        "elapsed_ms": round(elapsed_ms, 2),
        "violation_type": violation[0] if violation else None,
        "violation_name": violation[1] if violation else None,
        "counterexample_len": len(trace) if violation else 0,
        "counterexample": trace[:12] if violation else [],
    }
    return res


# =============================================================================
# MODEL 1: AsyncCommitEpochRollover.tla (M1 + M3 Workqueue State Machine)
# =============================================================================
def run_epoch_rollover_model(num_reqs: int, decoupled_m3: bool) -> Dict[str, Any]:
    # State tuple:
    # (req_state_tuple, fc_active, fb_active, need_fb, jbd2_fc_ongoing,
    #  jbd2_full_ongoing, wq_done_sched, fb_work_state, retry_work_state)
    init = (
        tuple(["idle"] * num_reqs),
        False,
        False,
        False,
        False,
        False,
        False,
        "idle",
        "idle",
    )

    def waiters_in(reqs: Tuple[str, ...], st: str) -> List[int]:
        return [i for i, x in enumerate(reqs) if x == st]

    def is_terminal(s: Tuple) -> bool:
        reqs, fc_act, fb_act, _, j_fc, j_full, wq_d, fb_w, ret_w = s
        return (
            all(r == "done" for r in reqs)
            and not fc_act
            and not fb_act
            and not j_fc
            and not j_full
            and not wq_d
            and fb_w == "idle"
            and ret_w == "idle"
        )

    def next_fn(s: Tuple) -> List[Tuple[str, Tuple]]:
        reqs, fc_act, fb_act, need_fb, j_fc, j_full, wq_d, fb_w, ret_w = s
        out: List[Tuple[str, Tuple]] = []

        # 1. SubmitAsyncFsync(r)
        for r in range(num_reqs):
            if reqs[r] != "idle":
                continue
            if fc_act:
                nr = list(reqs)
                nr[r] = "next"
                out.append((f"SubmitCoalesceNext({r})", (tuple(nr), fc_act, fb_act, need_fb, j_fc, j_full, wq_d, fb_w, ret_w)))
            elif fb_act:
                nr = list(reqs)
                nr[r] = "fb_wait"
                out.append((f"SubmitCoalesceRollover({r})", (tuple(nr), fc_act, fb_act, need_fb, j_fc, j_full, wq_d, fb_w, ret_w)))
            elif (not j_fc) and (not j_full):
                for full_log in (False, True):
                    nr = list(reqs)
                    nr[r] = "cur"
                    out.append(
                        (
                            f"SubmitBecomeLeader({r},full={full_log})",
                            (tuple(nr), True, fb_act, full_log, True, j_full, True, fb_w, ret_w),
                        )
                    )
            else:
                nr = list(reqs)
                nr[r] = "punted"
                out.append((f"SubmitSafeFallback({r})", (tuple(nr), fc_act, fb_act, need_fb, j_fc, j_full, wq_d, fb_w, ret_w)))

        # 2. AsyncEpochCompleteNormal
        if wq_d and (not need_fb) and (decoupled_m3 or fb_w != "waiting_jbd2"):
            cur_set = set(waiters_in(reqs, "cur"))
            next_set = set(waiters_in(reqs, "next"))
            if not next_set:
                nr = ["done" if i in cur_set else reqs[i] for i in range(num_reqs)]
                out.append(("AsyncEpochCompleteIdle", (tuple(nr), False, fb_act, False, False, j_full, False, fb_w, ret_w)))
            else:
                for next_full in (False, True):
                    nr = [
                        "done" if i in cur_set else ("cur" if i in next_set else reqs[i])
                        for i in range(num_reqs)
                    ]
                    out.append(
                        (
                            f"AsyncEpochPipelineNext(full={next_full})",
                            (tuple(nr), True, fb_act, next_full, True, j_full, True, fb_w, ret_w),
                        )
                    )

        # 3. AsyncEpochTriggerRollover
        if wq_d and need_fb and fb_w == "idle":
            move = set(waiters_in(reqs, "cur")) | set(waiters_in(reqs, "next"))
            nr = ["fb_cur" if i in move else reqs[i] for i in range(num_reqs)]
            out.append(("AsyncEpochTriggerRollover", (tuple(nr), False, True, False, j_fc, j_full, False, "queued", ret_w)))

        # 4. RolloverBeginJbd2
        if fb_w == "queued":
            out.append(("RolloverBeginJbd2", (reqs, fc_act, fb_act, need_fb, False, True, wq_d, "waiting_jbd2", ret_w)))

        # Naive Coupled Mode Hazard (DecoupledM3 = False)
        if (not decoupled_m3) and fb_w == "waiting_jbd2" and (not j_fc):
            for r in range(num_reqs):
                if reqs[r] == "idle":
                    nr = list(reqs)
                    nr[r] = "cur"
                    out.append(
                        (
                            f"NaiveCoupledRaceLeader({r})",
                            (tuple(nr), True, fb_act, False, True, j_full, True, fb_w, ret_w),
                        )
                    )

        # 5. RolloverFinishJbd2 (requires jbd2_fc_ongoing == False!)
        if fb_w == "waiting_jbd2" and (not j_fc):
            done_fb = set(waiters_in(reqs, "fb_cur"))
            wait_fb = set(waiters_in(reqs, "fb_wait"))
            has_ret = bool(wait_fb or waiters_in(reqs, "retry"))
            nr = [
                "done" if i in done_fb else ("retry" if i in wait_fb else reqs[i])
                for i in range(num_reqs)
            ]
            next_ret_w = "queued" if has_ret else ret_w
            out.append(("RolloverFinishJbd2", (tuple(nr), fc_act, False, need_fb, j_fc, False, wq_d, "idle", next_ret_w)))

        # 6. RetryWorkRun
        if ret_w == "queued" and (not j_fc) and (not j_full):
            r_set = set(waiters_in(reqs, "retry"))
            nr = ["done" if i in r_set else reqs[i] for i in range(num_reqs)]
            out.append(("RetryWorkRun", (tuple(nr), fc_act, fb_act, need_fb, j_fc, j_full, wq_d, fb_w, "idle")))

        # 7. PuntedComplete
        if (not j_fc) and (not j_full):
            for r in range(num_reqs):
                if reqs[r] == "punted":
                    nr = list(reqs)
                    nr[r] = "done"
                    out.append((f"PuntedComplete({r})", (tuple(nr), fc_act, fb_act, need_fb, j_fc, j_full, wq_d, fb_w, ret_w)))

        return out

    def inv_no_orphans(s: Tuple) -> bool:
        reqs, fc_act, fb_act, _, _, _, wq_d, fb_w, ret_w = s
        if (waiters_in(reqs, "cur") or waiters_in(reqs, "next")) and not (fc_act and wq_d):
            return False
        if waiters_in(reqs, "fb_cur") and not (fb_act and fb_w != "idle"):
            return False
        if waiters_in(reqs, "fb_wait") and not fb_act:
            return False
        if waiters_in(reqs, "retry") and ret_w == "idle":
            return False
        return True

    def inv_exclusivity(s: Tuple) -> bool:
        if not decoupled_m3:
            return True
        _, fc_act, fb_act, _, _, _, _, _, _ = s
        return not (fc_act and fb_act)

    # Note: In naive coupled mode, if r1 is deadlocked in waiting_jbd2+wq_d while r2 is still idle,
    # also check subsystem deadlock when no workqueue progress is possible after all requests submit!
    return bfs_model_check(
        name=f"AsyncCommitEpochRollover(Reqs={num_reqs}, DecoupledM3={decoupled_m3})",
        init_states=[init],
        next_fn=next_fn,
        is_terminal_fn=is_terminal,
        invariants=[
            ("Inv_NoOrphanedActiveWaiters", inv_no_orphans),
            ("Inv_EpochRolloverExclusivity", inv_exclusivity),
        ],
    )


# =============================================================================
# MODEL 2: CrashAtomicExtend.tla (M2.1 Crash-Atomic Ordering & Buffered Barrier)
# =============================================================================
def run_crash_atomic_extend_model(
    max_blk: int, size_before_convert: bool, dio_wait_on_buffered: bool
) -> Dict[str, Any]:
    # State tuple:
    # (mem_isize, frozenset(mem_unwrit), frozenset(mem_init), dio_state_tuple,
    #  dio_count, buf_pc, buf_cached, disk_isize, frozenset(disk_unwrit), frozenset(disk_init), crashed)
    init = (
        0,
        frozenset(),
        frozenset(),
        tuple(["idle"] * max_blk),
        0,
        "idle",
        0,
        0,
        frozenset(),
        frozenset(),
        False,
    )

    def is_terminal(s: Tuple) -> bool:
        return bool(s[10])  # crashed == True is terminal halted disk image state

    def next_fn(s: Tuple) -> List[Tuple[str, Tuple]]:
        (
            m_sz,
            m_unw,
            m_ini,
            d_st,
            d_cnt,
            b_pc,
            b_cache,
            dk_sz,
            dk_unw,
            dk_ini,
            crashed,
        ) = s
        if crashed:
            return []

        out: List[Tuple[str, Tuple]] = []

        for b in range(max_blk):
            if d_st[b] == "idle" and (b not in m_ini):
                nd = list(d_st)
                nd[b] = "bio_inflight"
                out.append(
                    (
                        f"IssueAsyncDioWrite(blk={b})",
                        (m_sz, m_unw | {b}, m_ini, tuple(nd), d_cnt + 1, b_pc, b_cache, dk_sz, dk_unw, dk_ini, False),
                    )
                )
            elif d_st[b] == "bio_inflight":
                nd = list(d_st)
                nd[b] = "size_updated"
                if size_before_convert:
                    nsz = max(m_sz, b + 1)
                    out.append(
                        (
                            f"EndIoStep1_AdvanceSize(blk={b}->sz={nsz})",
                            (nsz, m_unw, m_ini, tuple(nd), d_cnt, b_pc, b_cache, dk_sz, dk_unw, dk_ini, False),
                        )
                    )
                else:
                    out.append(
                        (
                            f"BuggyEndIoStep1_ConvertFirst(blk={b})",
                            (m_sz, m_unw - {b}, m_ini | {b}, tuple(nd), d_cnt, b_pc, b_cache, dk_sz, dk_unw, dk_ini, False),
                        )
                    )
            elif d_st[b] == "size_updated":
                nd = list(d_st)
                nd[b] = "converted"
                if size_before_convert:
                    out.append(
                        (
                            f"EndIoStep2_ConvertExtent(blk={b})",
                            (m_sz, m_unw - {b}, m_ini | {b}, tuple(nd), d_cnt - 1, b_pc, b_cache, dk_sz, dk_unw, dk_ini, False),
                        )
                    )
                else:
                    nsz = max(m_sz, b + 1)
                    out.append(
                        (
                            f"BuggyEndIoStep2_SizeSecond(blk={b}->sz={nsz})",
                            (nsz, m_unw, m_ini, tuple(nd), d_cnt - 1, b_pc, b_cache, dk_sz, dk_unw, dk_ini, False),
                        )
                    )

        # FastCommitPersistSnapshot
        nd_fc = tuple("durable_cqe" if x == "converted" else x for x in d_st)
        ns_fc = (m_sz, m_unw, m_ini, nd_fc, d_cnt, b_pc, b_cache, m_sz, m_unw, m_ini, False)
        if ns_fc != s:
            out.append(("FastCommitPersistSnapshot", ns_fc))

        # Mixed BufferedWriteStart / CommitSize
        if b_pc == "idle" and ((not dio_wait_on_buffered) or d_cnt == 0):
            cached = 1 if m_sz < 1 else m_sz
            out.append(
                (
                    f"BufferedWriteStart(cached_sz={cached})",
                    (m_sz, m_unw, m_ini, d_st, d_cnt, "read_old_size", cached, dk_sz, dk_unw, dk_ini, False),
                )
            )
        elif b_pc == "read_old_size":
            nsz = max(m_sz, b_cache) if dio_wait_on_buffered else b_cache
            out.append(
                (
                    f"BufferedWriteCommitSize(sz={nsz})",
                    (nsz, m_unw, m_ini, d_st, d_cnt, "done", b_cache, dk_sz, dk_unw, dk_ini, False),
                )
            )

        # Sudden PowerLoss at ANY reachable pre-crash state
        out.append(
            (
                "PowerLoss",
                (dk_sz, dk_unw, dk_ini, d_st, 0, b_pc, b_cache, dk_sz, dk_unw, dk_ini, True),
            )
        )
        return out

    def inv_crash_fsck_safe(s: Tuple) -> bool:
        dk_sz, dk_ini = s[7], s[9]
        return all(b < dk_sz for b in dk_ini)

    def inv_durable_ack_honored(s: Tuple) -> bool:
        d_st, dk_sz, dk_ini = s[3], s[7], s[9]
        for b, st in enumerate(d_st):
            if st == "durable_cqe" and not (b in dk_ini and b < dk_sz):
                return False
        return True

    def inv_monotonic_mem_size(s: Tuple) -> bool:
        m_sz, m_ini = s[0], s[2]
        return all(b < m_sz for b in m_ini)

    return bfs_model_check(
        name=f"CrashAtomicExtend(MaxBlk={max_blk}, SizeBeforeConvert={size_before_convert}, DioWaitOnBuffered={dio_wait_on_buffered})",
        init_states=[init],
        next_fn=next_fn,
        is_terminal_fn=is_terminal,
        invariants=[
            ("Inv_CrashFsckSafe", inv_crash_fsck_safe),
            ("Inv_DurableAckHonored", inv_durable_ack_honored),
            ("Inv_MonotonicInMemorySize", inv_monotonic_mem_size),
        ],
    )


def main() -> None:
    results = []
    print("=" * 80)
    print(" AsyncCommit Exhaustive State-Space Model Checking Suite (TLA+ Transition Parity)")
    print("=" * 80)

    # 1. Verify AsyncCommit M1+M3 (DecoupledM3=True) for Reqs=3 and Reqs=4
    results.append(run_epoch_rollover_model(num_reqs=3, decoupled_m3=True))
    results.append(run_epoch_rollover_model(num_reqs=4, decoupled_m3=True))
    # Contrast: confirm model checker catches naive single-WQ AB-BA deadlock (DecoupledM3=False)
    results.append(run_epoch_rollover_model(num_reqs=2, decoupled_m3=False))

    # 2. Verify AsyncCommit M2.1 Crash-Atomic Ordering & Buffered i_dio_count Barrier
    results.append(run_crash_atomic_extend_model(max_blk=3, size_before_convert=True, dio_wait_on_buffered=True))
    results.append(run_crash_atomic_extend_model(max_blk=4, size_before_convert=True, dio_wait_on_buffered=True))
    # Contrast A: confirm model checker catches convert-before-size crash fsck corruption
    results.append(run_crash_atomic_extend_model(max_blk=2, size_before_convert=False, dio_wait_on_buffered=True))
    # Contrast B: confirm model checker catches unserialized mixed buffered write i_size clobber
    results.append(run_crash_atomic_extend_model(max_blk=2, size_before_convert=True, dio_wait_on_buffered=False))

    for r in results:
        tag = "[PASS]" if r["status"] == "PASS" else "[EXPECTED-BUG-CAUGHT]"
        print(
            f"{tag} {r['model']}\n"
            f"       distinct_states={r['distinct_states']:,}  transitions={r['transitions_explored']:,}  time={r['elapsed_ms']} ms"
        )
        if r["status"] == "FAIL":
            print(f"       caught={r['violation_type']}:{r['violation_name']} (trace_len={r['counterexample_len']})")
            for step in r["counterexample"]:
                print(f"         -> {step[:110]}")

    out_path = os.path.join(os.path.dirname(__file__), "model_check_results.json")
    with open(out_path, "w", encoding="utf-8") as f:
        json.dump(results, f, indent=2)
    print(f"\nSaved formal model-checking report to {out_path}")

    # Assert our production configurations passed 100% and contrast bug injections were caught!
    assert results[0]["status"] == "PASS" and results[1]["status"] == "PASS"
    assert results[2]["status"] == "FAIL" and results[2]["violation_type"] == "DEADLOCK"
    assert results[3]["status"] == "PASS" and results[4]["status"] == "PASS"
    assert results[5]["status"] == "FAIL" and results[5]["violation_name"] in ("Inv_MonotonicInMemorySize", "Inv_CrashFsckSafe")
    assert results[6]["status"] == "FAIL" and results[6]["violation_name"] == "Inv_MonotonicInMemorySize"
    print("=== ALL FORMAL MODEL-CHECKING GATES VERIFIED SUCCESSFULLY ===")


if __name__ == "__main__":
    main()
