# io_uring Architecture Diagrams

Visual explanations of how io_uring works in Normal mode vs SQPOLL mode.

## Normal Mode Architecture

### Flow Diagram

```
┌──────────────────────────────────────────────────────────────────────┐
│                         USER SPACE                                   │
│                                                                      │
│  Application Thread (pthread)                                        │
│         │                                                            │
│         │ 1. Prepare SQE in SQ ring                                 │
│         │    io_uring_prep_splice(sqe, ...)                         │
│         │                                                            │
│         │ 2. Submit via syscall                                     │
│         │    io_uring_submit(&ring)                                 │
│         │                                                            │
│         └─────────────────┐                                          │
│                           │                                          │
└───────────────────────────┼──────────────────────────────────────────┘
                            │
                ╔═══════════▼═══════════╗
                ║   SYSCALL BOUNDARY    ║  ← Overhead: ~300ns-1μs
                ╚═══════════╤═══════════╝
                            │
┌───────────────────────────▼──────────────────────────────────────────┐
│                      KERNEL SPACE                                    │
│                                                                      │
│                   io_uring_enter()                                   │
│                          │                                           │
│                          ▼                                           │
│                 ┌──────────────────┐                                 │
│                 │  io_uring Core   │                                 │
│                 │   Processes SQE  │                                 │
│                 └────────┬─────────┘                                 │
│                          │                                           │
│                          │ Analyzes operation type                   │
│                          │                                           │
│                    ┌─────▼──────┐                                    │
│                    │ Can this   │                                    │
│                    │ operation  │                                    │
│                    │ complete   │                                    │
│                    │ purely     │                                    │
│                    │ async?     │                                    │
│                    └─────┬──────┘                                    │
│                          │                                           │
│           ┌──────────────┴──────────────┐                            │
│           │                             │                            │
│      ┌────▼─────┐                 ┌─────▼──────┐                    │
│      │   YES    │                 │   NO or    │                    │
│      │          │                 │   MAYBE    │                    │
│      │ Direct   │                 │            │                    │
│      │ async    │                 │ Might block│                    │
│      │ path     │                 └─────┬──────┘                    │
│      │          │                       │                           │
│      └────┬─────┘                       │                           │
│           │                             ▼                           │
│           │                   ┌───────────────────┐                 │
│           │                   │   Dispatch to     │                 │
│           │                   │   io-wq Worker    │                 │
│           │                   │   Pool            │                 │
│           │                   └─────────┬─────────┘                 │
│           │                             │                           │
│           │                             ▼                           │
│           │              ┌──────────────────────────┐               │
│           │              │  io-wq Worker Thread     │               │
│           │              │                          │               │
│           │              │  - Created on demand     │               │
│           │              │  - Processes operation   │               │
│           │              │  - Can block safely      │               │
│           │              │                          │               │
│           │              │  ⚠️  PROBLEM HERE:       │               │
│           │              │                          │               │
│           │              │  After work completes,   │               │
│           │              │  worker enters idle loop │               │
│           │              │                          │               │
│           │              │  schedule_timeout(       │               │
│           │              │    WORKER_IDLE_TIMEOUT)  │               │
│           │              │                          │               │
│           │              │  #define                 │               │
│           │              │  WORKER_IDLE_TIMEOUT     │               │
│           │              │    (5 * HZ)              │               │
│           │              │                          │               │
│           │              │  = 5 SECONDS!            │               │
│           │              │    (hardcoded)           │               │
│           │              │                          │               │
│           │              │  pthread must wait for   │               │
│           │              │  worker to timeout       │               │
│           │              │  before exiting          │               │
│           │              │                          │               │
│           │              └───────────┬──────────────┘               │
│           │                          │                              │
│           │                          │                              │
│           └──────────────┬───────────┘                              │
│                          │                                          │
│                          ▼                                          │
│                 ┌──────────────────┐                                │
│                 │  Complete to CQ  │                                │
│                 └──────────────────┘                                │
│                                                                     │
└─────────────────────────────────────────────────────────────────────┘
```

### Timeline for pthread with Normal Mode

```
Time (ms)
   0  ┬  pthread starts
      │  io_uring_queue_init()
      │  Prepare splice operations
      │  io_uring_submit() ──────┐
      │                          │
      │                          ├─ Kernel: dispatch to io-wq worker
      │                          │
   10 ┼  io_uring_wait_cqe()     │
      │                          ├─ Worker: execute splice
      │  Got CQE #1              │
      │  Got CQE #2         ─────┘
      │  Operations complete ✓
      │
      │  io_uring_queue_exit()
      │  close fds
      │  pthread_exit() ──────┐
      │                       │
 1000 ┼                       ├─ Kernel: wait for worker cleanup
      │                       │
 2000 ┼                       │
      │                       │
 3000 ┼                       │  Worker: schedule_timeout(5 * HZ)
      │                       │
 4000 ┼                       │
      │                       │
 5000 ┼                       │  Worker: timeout expires
      │                       │  Worker: exits
      │                  ─────┘
 5010 ┼  pthread fully exited
      │
      ▼

Total time: ~5010 ms ❌
```

---

## SQPOLL Mode Architecture

### Flow Diagram

```
┌──────────────────────────────────────────────────────────────────────┐
│                         USER SPACE                                   │
│                                                                      │
│  Application Thread (pthread)                                        │
│         │                                                            │
│         │ 1. Prepare SQE in SQ ring buffer                          │
│         │    io_uring_prep_splice(sqe, ...)                         │
│         │                                                            │
│         │ 2. Write to shared memory                                 │
│         │    (NO SYSCALL!)                                          │
│         │                                                            │
│         └─────────────────┐                                          │
│                           │                                          │
└───────────────────────────┼──────────────────────────────────────────┘
                            │
                ╔═══════════▼═══════════╗
                ║   SHARED MEMORY       ║  ← No syscall overhead!
                ║   (SQ Ring Buffer)    ║
                ╚═══════════╤═══════════╝
                            │
┌───────────────────────────▼──────────────────────────────────────────┐
│                      KERNEL SPACE                                    │
│                                                                      │
│              ┌────────────────────────────┐                          │
│              │  SQ Polling Thread         │                          │
│              │  (dedicated, persistent)   │                          │
│              │                            │                          │
│              │  Created at ring init with │                          │
│              │  IORING_SETUP_SQPOLL       │                          │
│              │                            │                          │
│              │  ┌──────────────────────┐  │                          │
│              │  │ Polling Loop:        │  │                          │
│              │  │                      │  │                          │
│              │  │ while (true) {       │  │                          │
│              │  │   if (new SQE)       │  │                          │
│              │  │     process()        │  │                          │
│              │  │   else               │  │                          │
│              │  │     check_idle()     │  │                          │
│              │  │ }                    │  │                          │
│              │  └──────────────────────┘  │                          │
│              │                            │                          │
│              │  sq_thread_idle param:     │                          │
│              │  - Controls sleep timing   │                          │
│              │  - NOT cleanup timeout!    │                          │
│              │                            │                          │
│              └──────────┬─────────────────┘                          │
│                         │                                            │
│                         │ Reads SQE from shared memory               │
│                         │                                            │
│                         ▼                                            │
│                ┌──────────────────┐                                  │
│                │ Process Operation│                                  │
│                │ Directly in      │                                  │
│                │ SQ Thread        │                                  │
│                │                  │                                  │
│                │ ✓ No io-wq!      │                                  │
│                │ ✓ No 5s timeout! │                                  │
│                │                  │                                  │
│                └────────┬─────────┘                                  │
│                         │                                            │
│                         │ Execute splice                             │
│                         │                                            │
│                         ▼                                            │
│                ┌──────────────────┐                                  │
│                │  Complete to CQ  │                                  │
│                └──────────────────┘                                  │
│                                                                      │
│  Cleanup (io_uring_queue_exit):                                     │
│    - Signal SQ thread to exit                                       │
│    - Thread exits immediately                                       │
│    - No worker timeout to wait for! ✓                               │
│                                                                      │
└─────────────────────────────────────────────────────────────────────┘
```

### Timeline for pthread with SQPOLL Mode

```
Time (ms)
   0  ┬  pthread starts
      │  io_uring_queue_init_params(SQPOLL) ─┐
      │                                      ├─ Kernel: Create SQ poll thread
      │  Prepare splice operations           │
      │  Write to SQ ring (no syscall!)  ────┘
      │                                      
      │  SQ thread: sees new SQE
      │  SQ thread: executes splice
      │
   10 ┼  io_uring_wait_cqe()
      │  Got CQE #1
      │  Got CQE #2
      │  Operations complete ✓
      │
      │  io_uring_queue_exit() ──────┐
      │  close fds                    ├─ Kernel: Signal SQ thread to exit
      │  pthread_exit()               │  SQ thread: Exits immediately
      │                          ─────┘
   15 ┼  pthread fully exited ✓
      │
      ▼

Total time: ~15 ms ✅

Speedup: ~350x faster!
```

---

## Side-by-Side Comparison

### Key Differences

```
┌────────────────────────┬──────────────────────┬──────────────────────┐
│      Characteristic    │    Normal Mode       │    SQPOLL Mode       │
├────────────────────────┼──────────────────────┼──────────────────────┤
│ Submission mechanism   │ syscall required     │ shared memory write  │
│                        │ (io_uring_enter)     │ (no syscall)         │
├────────────────────────┼──────────────────────┼──────────────────────┤
│ Submission latency     │ ~300ns - 1μs         │ ~50-100ns            │
├────────────────────────┼──────────────────────┼──────────────────────┤
│ Operation handler      │ io-wq workers        │ SQ poll thread       │
│                        │ (on-demand)          │ (dedicated)          │
├────────────────────────┼──────────────────────┼──────────────────────┤
│ Blocking operations    │ Safe (worker can     │ Safe (SQ thread      │
│                        │ block)               │ handles it)          │
├────────────────────────┼──────────────────────┼──────────────────────┤
│ Worker cleanup timeout │ 5 seconds            │ N/A (no workers)     │
│                        │ (HARDCODED)          │                      │
├────────────────────────┼──────────────────────┼──────────────────────┤
│ pthread exit time      │ ~5000ms+ ❌          │ ~0.5ms ✅            │
├────────────────────────┼──────────────────────┼──────────────────────┤
│ CPU usage (idle)       │ Very low             │ Low-Medium           │
│                        │                      │ (poll thread sleeps) │
├────────────────────────┼──────────────────────┼──────────────────────┤
│ Best for               │ General purpose      │ High throughput      │
│                        │ Low-frequency I/O    │ Latency-sensitive    │
│                        │                      │ pthread usage        │
└────────────────────────┴──────────────────────┴──────────────────────┘
```

### Visual Performance Comparison

```
pthread Exit Time Comparison:

Normal Mode:
0ms    1000ms   2000ms   3000ms   4000ms   5000ms   6000ms
│──────────────────────────────────────────────────────│
│██████████████████████████████████████████████████████│ 5320ms ❌
│          WAITING FOR io-wq WORKER TIMEOUT            │
└──────────────────────────────────────────────────────┘

SQPOLL Mode (any sq_thread_idle value):
0ms    1000ms   2000ms   3000ms   4000ms   5000ms   6000ms
│
│█ 0.63ms ✅
│
└──────────────────────────────────────────────────────┘

                    8,400x FASTER!
```

---

## sq_thread_idle Parameter Explained

### What sq_thread_idle Controls

```
SQ Poll Thread Lifecycle:

Thread State: ACTIVE (polling)
     │
     │ Processing operations from SQ
     │ 
     ├─ Work available? ──YES──> Continue polling
     │                           (no sleep)
     │
     └─ No work? 
         │
         │ Start idle timer
         │
         ├─ sq_thread_idle = 1000ms
         │   
         ├─ 0-1000ms: Still polling (active)
         │   New work arrives? → Reset timer, continue
         │
         └─ 1000ms elapsed: Enter sleep state
             (woken by new submissions)

┌─────────────────────────────────────────────────────────┐
│  IMPORTANT:                                             │
│                                                         │
│  sq_thread_idle does NOT affect cleanup time!          │
│                                                         │
│  When io_uring_queue_exit() is called:                 │
│  - SQ thread is signaled to exit                       │
│  - Thread exits immediately (regardless of idle state) │
│  - No timeout to wait for                              │
│                                                         │
└─────────────────────────────────────────────────────────┘
```

### Empirical Evidence

From `test_comparison.c` results:

```
sq_thread_idle value    pthread exit time
────────────────────    ─────────────────
     500 ms      →         0.98 ms  ✅
    1000 ms      →         0.74 ms  ✅
    5000 ms      →         0.63 ms  ✅  ← Same as problem timeout!
   10000 ms      →         0.79 ms  ✅
```

**Conclusion:** sq_thread_idle is irrelevant for fixing the 5-second delay.  
What matters is **using SQPOLL at all** (to avoid io-wq).

---

## Architecture Decision Tree

```
                    ┌─────────────────────┐
                    │ Using io_uring in   │
                    │ spawned pthread?    │
                    └──────────┬──────────┘
                               │
                    ┌──────────▼──────────┐
                    │ Splice or other     │
                    │ potentially blocking│
                    │ operations?         │
                    └──────────┬──────────┘
                               │
                         YES   │
                               │
                    ┌──────────▼──────────┐
                    │ Can accept ~5 second│
                    │ thread cleanup      │
                    │ delay?              │
                    └──────────┬──────────┘
                               │
                    ┌──────────┴──────────┐
                    │                     │
                   YES                   NO
                    │                     │
         ┌──────────▼────────┐  ┌─────────▼──────────┐
         │ Use Normal Mode   │  │ Use SQPOLL Mode    │
         │                   │  │                    │
         │ + Simple          │  │ + Fast cleanup     │
         │ + Lower CPU       │  │ + No syscall       │
         │ - 5s cleanup      │  │ + Lower latency    │
         │                   │  │ - Higher CPU       │
         └───────────────────┘  │ - More complex     │
                                │                    │
                                │ params.flags =     │
                                │ IORING_SETUP_SQPOLL│
                                └────────────────────┘
```

---

## Memory Layout

### Normal Mode

```
┌─────────────────────────────────────────────────────────┐
│                    Process Memory                       │
├─────────────────────────────────────────────────────────┤
│                                                         │
│  Thread Stack                                           │
│    │                                                    │
│    ├─ io_uring ring structure                          │
│    ├─ SQ (Submission Queue)  ←──┐                      │
│    ├─ CQ (Completion Queue)      │ Shared with kernel  │
│    └─ ...                         │ (mmap'd)           │
│                                   │                     │
└───────────────────────────────────┼─────────────────────┘
                                    │
        ╔═══════════════════════════▼═══════════════╗
        ║          Kernel Space                     ║
        ║                                           ║
        ║  io_uring instance                        ║
        ║    ├─ SQ buffer (shared) ←────────────────╫─ mmap
        ║    ├─ CQ buffer (shared) ←────────────────╫─ mmap  
        ║    └─ io-wq worker pool                   ║
        ║         ├─ Worker 1 (on-demand)           ║
        ║         ├─ Worker 2 (on-demand)           ║
        ║         └─ ...                            ║
        ║                                           ║
        ║    Each worker has 5-second idle timeout  ║
        ╚═══════════════════════════════════════════╝
```

### SQPOLL Mode

```
┌─────────────────────────────────────────────────────────┐
│                    Process Memory                       │
├─────────────────────────────────────────────────────────┤
│                                                         │
│  Thread Stack                                           │
│    │                                                    │
│    ├─ io_uring ring structure                          │
│    ├─ SQ (Submission Queue)  ←──┐                      │
│    ├─ CQ (Completion Queue)      │ Shared with kernel  │
│    └─ ...                         │ (mmap'd)           │
│                                   │                     │
│  Just writes to SQ, no syscall!   │                    │
│                                   │                     │
└───────────────────────────────────┼─────────────────────┘
                                    │
        ╔═══════════════════════════▼═══════════════╗
        ║          Kernel Space                     ║
        ║                                           ║
        ║  io_uring instance                        ║
        ║    ├─ SQ buffer (shared) ←────────────────╫─ mmap
        ║    ├─ CQ buffer (shared) ←────────────────╫─ mmap
        ║    └─ SQ Poll Thread (dedicated)          ║
        ║         │                                 ║
        ║         ├─ Polls SQ for new entries       ║
        ║         ├─ Executes operations directly   ║
        ║         ├─ Writes completions to CQ       ║
        ║         └─ Exits immediately on cleanup   ║
        ║                                           ║
        ║    NO io-wq workers!                      ║
        ║    NO 5-second timeout!                   ║
        ╚═══════════════════════════════════════════╝
```

---

## Common Misconceptions

### ❌ Myth: "sq_thread_idle controls cleanup time"

**Reality:** `sq_thread_idle` controls when the SQ polling thread goes to **sleep** when there's no work. It has nothing to do with cleanup time.

Test results prove it:
- `sq_thread_idle = 500ms` → cleanup in 0.98ms
- `sq_thread_idle = 10000ms` → cleanup in 0.79ms

### ❌ Myth: "SPLICE_F_NONBLOCK alone fixes the delay"

**Reality:** Non-blocking splice still goes through io-wq in normal mode. The 5-second delay persists.

### ❌ Myth: "Linking operations with IOSQE_IO_LINK fixes it"

**Reality:** Linking ensures correct order but doesn't prevent io-wq dispatch. The delay persists.

### ✅ Truth: "Only IORING_SETUP_SQPOLL fixes it"

**Evidence:** Only when SQPOLL is enabled does the delay disappear, regardless of all other parameters.
