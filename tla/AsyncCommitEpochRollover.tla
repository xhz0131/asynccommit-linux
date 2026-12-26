------------------------ MODULE AsyncCommitEpochRollover ------------------------
(*
 * Formal TLA+ Specification of AsyncCommit M1 + M3 Non-Blocking FastCommit
 * Epoch Coalescing and Decoupled JBD2 Rollover State Machine (Linux 7.3.9).
 *
 * Models exact kernel state variables from fs/ext4/fast_commit.c & fs/jbd2/journal.c:
 *   - jbd2_fc_ongoing   : JBD2_FAST_COMMIT_ONGOING bit in journal->j_flags
 *   - jbd2_full_ongoing : JBD2_FULL_COMMIT_ONGOING bit in journal->j_flags
 *   - fc_active         : sbi->s_fc_async_active
 *   - fb_active         : sbi->s_fc_async_fb_active
 *   - q_cur, q_next     : s_fc_async_cur (Epoch N), s_fc_async_next (Epoch N+1)
 *   - q_fb_cur          : s_fc_async_fb_cur (handed to s_fc_async_fb_work)
 *   - q_fb_waiters      : s_fc_async_fb_waiters (arriving during rollover)
 *   - q_retry           : s_fc_async_retry_list (handed to s_fc_async_retry_work)
 *   - wq_done, wq_fb, wq_retry : workqueue execution states
 *
 * Set DecoupledM3 = FALSE to reproduce the naive coupled single-workqueue AB-BA
 * deadlock; set DecoupledM3 = TRUE to verify 0 deadlocks and 0 lost CQEs.
 *)
EXTENDS Naturals, FiniteSets

CONSTANTS
    Reqs,           \* Finite set of concurrent io_uring FSYNC/O_DSYNC requests, e.g. {1, 2, 3}
    DecoupledM3     \* BOOLEAN: TRUE = AsyncCommit M3 3-context decoupling; FALSE = naive coupled WQ

VARIABLES
    req_state,          \* [Reqs -> {"idle", "cur", "next", "fb_cur", "fb_wait", "retry", "punted", "done"}]
    fc_active,          \* BOOLEAN: s_fc_async_active
    fb_active,          \* BOOLEAN: s_fc_async_fb_active
    need_fb,            \* BOOLEAN: s_fc_async_need_fallback (FC area full / ineligible)
    jbd2_fc_ongoing,    \* BOOLEAN: JBD2_FAST_COMMIT_ONGOING
    jbd2_full_ongoing,  \* BOOLEAN: JBD2_FULL_COMMIT_ONGOING
    wq_done_sched,      \* BOOLEAN: s_fc_async_done_work queued/running on s_fc_async_wq
    fb_work_state,      \* {"idle", "queued", "waiting_jbd2"}
    retry_work_state    \* {"idle", "queued", "committing"}

vars == <<req_state, fc_active, fb_active, need_fb, jbd2_fc_ongoing,
          jbd2_full_ongoing, wq_done_sched, fb_work_state, retry_work_state>>

WaitersIn(st) == {r \in Reqs : req_state[r] = st}

Init ==
    /\ req_state = [r \in Reqs |-> "idle"]
    /\ fc_active = FALSE
    /\ fb_active = FALSE
    /\ need_fb = FALSE
    /\ jbd2_fc_ongoing = FALSE
    /\ jbd2_full_ongoing = FALSE
    /\ wq_done_sched = FALSE
    /\ fb_work_state = "idle"
    /\ retry_work_state = "idle"

(* 1. Non-blocking io_fsync -> ext4_fc_commit_async fast coalesce or leader election *)
SubmitAsyncFsync(r) ==
    /\ req_state[r] = "idle"
    /\ \/ \* Fast path A: coalesce onto active Epoch N+1 (s_fc_async_next)
          /\ fc_active = TRUE
          /\ req_state' = [req_state EXCEPT ![r] = "next"]
          /\ UNCHANGED <<fc_active, fb_active, need_fb, jbd2_fc_ongoing,
                         jbd2_full_ongoing, wq_done_sched, fb_work_state, retry_work_state>>
       \/ \* Fast path B: coalesce onto active M3 rollover waiter queue (s_fc_async_fb_waiters)
          /\ fc_active = FALSE
          /\ fb_active = TRUE
          /\ req_state' = [req_state EXCEPT ![r] = "fb_wait"]
          /\ UNCHANGED <<fc_active, fb_active, need_fb, jbd2_fc_ongoing,
                         jbd2_full_ongoing, wq_done_sched, fb_work_state, retry_work_state>>
       \/ \* Fast path C: jbd2_fc_try_begin_commit succeeds -> become Async Epoch Leader
          /\ fc_active = FALSE
          /\ fb_active = FALSE
          /\ jbd2_fc_ongoing = FALSE
          /\ jbd2_full_ongoing = FALSE
          /\ \E full_log \in {FALSE, TRUE} :
               /\ req_state' = [req_state EXCEPT ![r] = "cur"]
               /\ fc_active' = TRUE
               /\ jbd2_fc_ongoing' = TRUE
               /\ need_fb' = full_log
               /\ wq_done_sched' = TRUE
          /\ UNCHANGED <<fb_active, jbd2_full_ongoing, fb_work_state, retry_work_state>>
       \/ \* Fallback path D: full commit currently active without fb_active -> safe punt
          /\ fc_active = FALSE
          /\ fb_active = FALSE
          /\ (jbd2_fc_ongoing = TRUE \/ jbd2_full_ongoing = TRUE)
          /\ req_state' = [req_state EXCEPT ![r] = "punted"]
          /\ UNCHANGED <<fc_active, fb_active, need_fb, jbd2_fc_ongoing,
                         jbd2_full_ongoing, wq_done_sched, fb_work_state, retry_work_state>>

(* 2. Normal Async FC BIO completes on s_fc_async_wq (ext4_fc_async_done_fn, need_fb = FALSE) *)
AsyncEpochCompleteNormal ==
    /\ wq_done_sched = TRUE
    /\ need_fb = FALSE
    /\ fb_work_state /= "waiting_jbd2" \/ DecoupledM3 = TRUE
    /\ LET cur_set == WaitersIn("cur")
           next_set == WaitersIn("next")
       IN IF next_set = {}
          THEN /\ req_state' = [r \in Reqs |-> IF r \in cur_set THEN "done" ELSE req_state[r]]
               /\ fc_active' = FALSE
               /\ jbd2_fc_ongoing' = FALSE
               /\ wq_done_sched' = FALSE
               /\ UNCHANGED <<fb_active, need_fb, jbd2_full_ongoing, fb_work_state, retry_work_state>>
          ELSE \E next_full \in {FALSE, TRUE} :
               /\ req_state' = [r \in Reqs |->
                                  IF r \in cur_set THEN "done"
                                  ELSE IF r \in next_set THEN "cur"
                                  ELSE req_state[r]]
               /\ fc_active' = TRUE
               /\ jbd2_fc_ongoing' = TRUE
               /\ need_fb' = next_full
               /\ wq_done_sched' = TRUE
               /\ UNCHANGED <<fb_active, jbd2_full_ongoing, fb_work_state, retry_work_state>>

(* 3. FC Log Full / Rollover detected in ext4_fc_async_done_fn (need_fb = TRUE) *)
AsyncEpochTriggerRollover ==
    /\ wq_done_sched = TRUE
    /\ need_fb = TRUE
    /\ fb_work_state = "idle"
    /\ LET move_set == WaitersIn("cur") \cup WaitersIn("next")
       IN /\ req_state' = [r \in Reqs |-> IF r \in move_set THEN "fb_cur" ELSE req_state[r]]
          /\ need_fb' = FALSE
          /\ fc_active' = FALSE
          /\ fb_active' = TRUE
          /\ wq_done_sched' = FALSE
          /\ fb_work_state' = "queued"
          /\ UNCHANGED <<jbd2_fc_ongoing, jbd2_full_ongoing, retry_work_state>>

(* 4. Rollover Fallback Work starts jbd2_fc_end_commit_fallback *)
RolloverBeginJbd2 ==
    /\ fb_work_state = "queued"
    /\ jbd2_fc_ongoing' = FALSE   \* jbd2_fc_end_commit_fallback clears ONGOING before waiting on JBD2!
    /\ jbd2_full_ongoing' = TRUE
    /\ fb_work_state' = "waiting_jbd2"
    /\ UNCHANGED <<req_state, fc_active, fb_active, need_fb, wq_done_sched, retry_work_state>>

(*
 * Naive Coupled Mode Hazard (DecoupledM3 = FALSE):
 * If fb_work ran inside single-threaded s_fc_async_wq (max_active=1) AND fb_active guard
 * did not decouple it, a new leader acquiring jbd2_fc_ongoing while s_fc_async_wq is blocked
 * waiting for JBD2 (which waits for jbd2_fc_ongoing to clear on s_fc_async_wq!) deadlocks!
 *)
NaiveCoupledRaceLeader(r) ==
    /\ DecoupledM3 = FALSE
    /\ fb_work_state = "waiting_jbd2"
    /\ req_state[r] = "idle"
    /\ jbd2_fc_ongoing = FALSE
    /\ req_state' = [req_state EXCEPT ![r] = "cur"]
    /\ fc_active' = TRUE
    /\ jbd2_fc_ongoing' = TRUE
    /\ wq_done_sched' = TRUE
    /\ UNCHANGED <<fb_active, need_fb, jbd2_full_ongoing, fb_work_state, retry_work_state>>

(* 5. JBD2 Full Commit finishes -> requires jbd2_fc_ongoing = FALSE (j_fc_wait) *)
RolloverFinishJbd2 ==
    /\ fb_work_state = "waiting_jbd2"
    /\ jbd2_fc_ongoing = FALSE
    /\ LET done_fb == WaitersIn("fb_cur")
           wait_fb == WaitersIn("fb_wait")
       IN /\ req_state' = [r \in Reqs |->
                             IF r \in done_fb THEN "done"
                             ELSE IF r \in wait_fb THEN "retry"
                             ELSE req_state[r]]
          /\ jbd2_full_ongoing' = FALSE
          /\ fb_active' = FALSE
          /\ fb_work_state' = "idle"
          /\ retry_work_state' = IF wait_fb /= {} \/ WaitersIn("retry") /= {}
                                 THEN "queued" ELSE retry_work_state
          /\ UNCHANGED <<fc_active, need_fb, jbd2_fc_ongoing, wq_done_sched>>

(* 6. Batched Post-Rollover Retry Work on system_wq (ext4_fc_async_retry_fn) *)
RetryWorkRun ==
    /\ retry_work_state = "queued"
    /\ jbd2_fc_ongoing = FALSE
    /\ jbd2_full_ongoing = FALSE
    /\ LET r_set == WaitersIn("retry")
       IN /\ req_state' = [r \in Reqs |-> IF r \in r_set THEN "done" ELSE req_state[r]]
          /\ retry_work_state' = "idle"
          /\ UNCHANGED <<fc_active, fb_active, need_fb, jbd2_fc_ongoing,
                         jbd2_full_ongoing, wq_done_sched, fb_work_state>>

(* 7. Punted request completes via standard synchronous fallback when journal idle *)
PuntedComplete(r) ==
    /\ req_state[r] = "punted"
    /\ jbd2_fc_ongoing = FALSE
    /\ jbd2_full_ongoing = FALSE
    /\ req_state' = [req_state EXCEPT ![r] = "done"]
    /\ UNCHANGED <<fc_active, fb_active, need_fb, jbd2_fc_ongoing,
                   jbd2_full_ongoing, wq_done_sched, fb_work_state, retry_work_state>>

AllDone ==
    /\ \A r \in Reqs : req_state[r] = "done"
    /\ fc_active = FALSE
    /\ fb_active = FALSE
    /\ jbd2_fc_ongoing = FALSE
    /\ jbd2_full_ongoing = FALSE
    /\ wq_done_sched = FALSE
    /\ fb_work_state = "idle"
    /\ retry_work_state = "idle"

Terminated == AllDone /\ UNCHANGED vars

Next ==
    \/ \E r \in Reqs : SubmitAsyncFsync(r)
    \/ AsyncEpochCompleteNormal
    \/ AsyncEpochTriggerRollover
    \/ RolloverBeginJbd2
    \/ \E r \in Reqs : NaiveCoupledRaceLeader(r)
    \/ RolloverFinishJbd2
    \/ RetryWorkRun
    \/ \E r \in Reqs : PuntedComplete(r)
    \/ Terminated

(* Safety Invariants *)
Inv_NoOrphanedActiveWaiters ==
    /\ (WaitersIn("cur") /= {} \/ WaitersIn("next") /= {}) => (fc_active /\ wq_done_sched)
    /\ (WaitersIn("fb_cur") /= {}) => (fb_active /\ fb_work_state /= "idle")
    /\ (WaitersIn("fb_wait") /= {}) => fb_active
    /\ (WaitersIn("retry") /= {}) => (retry_work_state /= "idle")

Inv_EpochRolloverExclusivity ==
    DecoupledM3 => ~(fc_active /\ fb_active)

Spec == Init /\ [][Next]_vars

================================================================================
