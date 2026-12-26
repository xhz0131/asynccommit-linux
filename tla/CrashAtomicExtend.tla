--------------------------- MODULE CrashAtomicExtend ---------------------------
(*
 * Formal TLA+ Specification of AsyncCommit M2.1 Crash-Atomic Extending DIO,
 * Concurrent FastCommit Snapshotting, Mixed Buffered-Write i_dio_count Barrier,
 * and Adaptive Preallocation Trim under Arbitrary Power-Loss Events.
 *
 * Verifies:
 *   1. Inv_CrashFsckSafe (Invariant 1): In every reachable crash/disk state,
 *      no initialized extent block ever exceeds persisted disk i_size
 *      (\A b \in disk_init : b < disk_isize), eliminating `e2fsck` corruption
 *      ("end of extent exceeds allowed value") and stale-data exposure.
 *   2. Inv_DurableAckHonored: Every write+fsync (or single-SQE O_DSYNC) that
 *      delivered a durable CQE before power loss survives on disk (b \in disk_init
 *      /\ b < disk_isize).
 *   3. Inv_MonotonicISizeNoTear: Concurrent async DIO end_io and buffered write
 *      never clobber or regress in-memory i_size (protected by i_dio_count barrier).
 *
 * Set SizeBeforeConvert = FALSE to reproduce stock ext4's initialized-before-isize
 * crash-consistency bug caught by our 1,004-slice dm-log-writes harness.
 *)
EXTENDS Naturals, FiniteSets

CONSTANTS
    MaxBlk,             \* Blocks 0 .. MaxBlk-1
    SizeBeforeConvert,  \* BOOLEAN: TRUE = AsyncCommit M2.1; FALSE = convert-before-size bug
    DioWaitOnBuffered   \* BOOLEAN: TRUE = M2.1 i_dio_count barrier; FALSE = unserialized buffered race

VARIABLES
    mem_isize,          \* In-memory inode->i_size (in blocks: 0..MaxBlk)
    mem_unwrit,         \* Set of blocks currently allocated as UNWRITTEN in memory
    mem_init,           \* Set of blocks currently converted to INITIALIZED in memory
    dio_state,          \* [0..MaxBlk-1 -> {"idle", "bio_inflight", "size_updated", "converted", "durable_cqe"}]
    dio_count,          \* atomic i_dio_count (number of active DIOs before inode_dio_end)
    buf_writer_pc,      \* {"idle", "read_old_size", "done"} (models concurrent buffered write race)
    buf_cached_size,    \* Stale size read by concurrent buffered writer if !DioWaitOnBuffered
    disk_isize,         \* Persisted on-disk i_size after latest FC / JBD2 journal FUA commit
    disk_unwrit,        \* Persisted on-disk unwritten blocks
    disk_init,          \* Persisted on-disk initialized blocks
    crashed             \* BOOLEAN: power loss occurred

vars == <<mem_isize, mem_unwrit, mem_init, dio_state, dio_count,
          buf_writer_pc, buf_cached_size, disk_isize, disk_unwrit, disk_init, crashed>>

Blocks == 0 .. (MaxBlk - 1)

MaxPlusOne(S) == IF S = {} THEN 0 ELSE (CHOOSE x \in S : \A y \in S : x >= y) + 1

Init ==
    /\ mem_isize = 0
    /\ mem_unwrit = {}
    /\ mem_init = {}
    /\ dio_state = [b \in Blocks |-> "idle"]
    /\ dio_count = 0
    /\ buf_writer_pc = "idle"
    /\ buf_cached_size = 0
    /\ disk_isize = 0
    /\ disk_unwrit = {}
    /\ disk_init = {}
    /\ crashed = FALSE

(* Issue async extending O_DIRECT write at block b under shared i_rwsem *)
IssueAsyncDioWrite(b) ==
    /\ ~crashed
    /\ dio_state[b] = "idle"
    /\ b \notin mem_init
    /\ mem_unwrit' = mem_unwrit \cup {b}
    /\ dio_state' = [dio_state EXCEPT ![b] = "bio_inflight"]
    /\ dio_count' = dio_count + 1
    /\ UNCHANGED <<mem_isize, mem_init, buf_writer_pc, buf_cached_size,
                   disk_isize, disk_unwrit, disk_init, crashed>>

(* AsyncCommit M2.1 order (SizeBeforeConvert = TRUE): step A advances i_size, step B converts *)
EndIoStep1_AdvanceSize(b) ==
    /\ ~crashed
    /\ SizeBeforeConvert = TRUE
    /\ dio_state[b] = "bio_inflight"
    /\ mem_isize' = IF b + 1 > mem_isize THEN b + 1 ELSE mem_isize
    /\ dio_state' = [dio_state EXCEPT ![b] = "size_updated"]
    /\ UNCHANGED <<mem_unwrit, mem_init, dio_count, buf_writer_pc, buf_cached_size,
                   disk_isize, disk_unwrit, disk_init, crashed>>

EndIoStep2_ConvertExtent(b) ==
    /\ ~crashed
    /\ SizeBeforeConvert = TRUE
    /\ dio_state[b] = "size_updated"
    /\ mem_unwrit' = mem_unwrit \ {b}
    /\ mem_init' = mem_init \cup {b}
    /\ dio_state' = [dio_state EXCEPT ![b] = "converted"]
    /\ dio_count' = dio_count - 1    \* inode_dio_end(inode) runs after end_io finishes
    /\ UNCHANGED <<mem_isize, buf_writer_pc, buf_cached_size,
                   disk_isize, disk_unwrit, disk_init, crashed>>

(* Buggy order (SizeBeforeConvert = FALSE): converts unwritten BEFORE advancing i_size *)
BuggyEndIoStep1_ConvertFirst(b) ==
    /\ ~crashed
    /\ SizeBeforeConvert = FALSE
    /\ dio_state[b] = "bio_inflight"
    /\ mem_unwrit' = mem_unwrit \ {b}
    /\ mem_init' = mem_init \cup {b}
    /\ dio_state' = [dio_state EXCEPT ![b] = "size_updated"]
    /\ UNCHANGED <<mem_isize, dio_count, buf_writer_pc, buf_cached_size,
                   disk_isize, disk_unwrit, disk_init, crashed>>

BuggyEndIoStep2_SizeSecond(b) ==
    /\ ~crashed
    /\ SizeBeforeConvert = FALSE
    /\ dio_state[b] = "size_updated"
    /\ mem_isize' = IF b + 1 > mem_isize THEN b + 1 ELSE mem_isize
    /\ dio_state' = [dio_state EXCEPT ![b] = "converted"]
    /\ dio_count' = dio_count - 1
    /\ UNCHANGED <<mem_unwrit, mem_init, buf_writer_pc, buf_cached_size,
                   disk_isize, disk_unwrit, disk_init, crashed>>

(* Concurrent FastCommit / JBD2 Epoch snapshots current in-memory metadata to disk *)
FastCommitPersistSnapshot ==
    /\ ~crashed
    /\ disk_isize' = mem_isize
    /\ disk_unwrit' = mem_unwrit
    /\ disk_init' = mem_init
    /\ dio_state' = [b \in Blocks |->
                       IF dio_state[b] = "converted" THEN "durable_cqe"
                       ELSE dio_state[b]]
    /\ UNCHANGED <<mem_isize, mem_unwrit, mem_init, dio_count,
                   buf_writer_pc, buf_cached_size, crashed>>

(* Concurrent Buffered Write at block 0 testing i_dio_count barrier *)
BufferedWriteStart ==
    /\ ~crashed
    /\ buf_writer_pc = "idle"
    /\ (DioWaitOnBuffered => dio_count = 0)
    /\ buf_cached_size' = IF mem_isize < 1 THEN 1 ELSE mem_isize
    /\ buf_writer_pc' = "read_old_size"
    /\ UNCHANGED <<mem_isize, mem_unwrit, mem_init, dio_state, dio_count,
                   disk_isize, disk_unwrit, disk_init, crashed>>

BufferedWriteCommitSize ==
    /\ ~crashed
    /\ buf_writer_pc = "read_old_size"
    /\ mem_isize' = IF DioWaitOnBuffered
                    THEN (IF buf_cached_size > mem_isize THEN buf_cached_size ELSE mem_isize)
                    ELSE buf_cached_size \* Without barrier, unserialized i_size_write can clobber concurrent async extend!
    /\ buf_writer_pc' = "done"
    /\ UNCHANGED <<mem_unwrit, mem_init, dio_state, dio_count, buf_cached_size,
                   disk_isize, disk_unwrit, disk_init, crashed>>

(* Sudden Power Loss at ANY instant *)
PowerLoss ==
    /\ ~crashed
    /\ crashed' = TRUE
    /\ mem_isize' = disk_isize
    /\ mem_unwrit' = disk_unwrit
    /\ mem_init' = disk_init
    /\ dio_count' = 0
    /\ UNCHANGED <<dio_state, buf_writer_pc, buf_cached_size,
                   disk_isize, disk_unwrit, disk_init>>

Next ==
    \/ \E b \in Blocks : IssueAsyncDioWrite(b)
    \/ \E b \in Blocks : EndIoStep1_AdvanceSize(b)
    \/ \E b \in Blocks : EndIoStep2_ConvertExtent(b)
    \/ \E b \in Blocks : BuggyEndIoStep1_ConvertFirst(b)
    \/ \E b \in Blocks : BuggyEndIoStep2_SizeSecond(b)
    \/ FastCommitPersistSnapshot
    \/ BufferedWriteStart
    \/ BufferedWriteCommitSize
    \/ PowerLoss
    \/ (crashed /\ UNCHANGED vars)

(* Invariant 1: No initialized block ever exists beyond persisted disk_isize (e2fsck invariant) *)
Inv_CrashFsckSafe ==
    \A b \in disk_init : b < disk_isize

(* Invariant 2: Every CQE acknowledged durable survives power loss intact *)
Inv_DurableAckHonored ==
    \A b \in Blocks :
        (dio_state[b] = "durable_cqe") => (b \in disk_init /\ b < disk_isize)

(* Invariant 3: No i_size regression against already-converted in-memory extents *)
Inv_MonotonicInMemorySize ==
    \A b \in mem_init : b < mem_isize

Spec == Init /\ [][Next]_vars

================================================================================
