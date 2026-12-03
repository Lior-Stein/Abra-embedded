# Multi-Threaded Timed Job Queue

The implementation keeps delayed jobs in a delta queue and ready jobs in a
separate FIFO queue. A single POSIX timer moves due jobs to the ready queue.
Workers block on a semaphore when no ready jobs are available.

## Test Results

| Test ID | Category | Scenario & Setup | Expected Behavior / Pass Criteria |
|---|---|---|---|
| TC-1.1 | Delta Ordering | Insert delays of 100, 250, and 500 ms in ascending order. | PASS — Stored deltas were 100, 150, and 250 ms. Jobs entered the ready queue in deadline order. |
| TC-1.2 | Delta Ordering | Insert delays of 400, 100, 250, and 100 ms. | PASS — Stored deltas were 100, 0, 150, and 150 ms. Both 100 ms jobs entered the ready queue on the same time step. |
| TC-1.3 | Delta Ordering | Submit a zero-delay job to an empty delta queue, then submit zero-delay jobs while a future job is pending. | PASS — Zero-delay jobs became ready in both cases. The future job remained pending until shutdown. |
| TC-2.1 | Time & Expiration | Schedule jobs at 100, 150, 200, and 600 ms. Advance time by 250 ms in one step. | PASS — The first three jobs became ready. The 600 ms job had 350 ms remaining. |
| TC-2.2 | Time & Expiration | Schedule jobs at 120, 300, and 500 ms. Advance time in 50 ms steps. | PASS — Jobs became ready at the first step that reached or passed each deadline, with no early releases. |
| TC-2.3 | Time & Expiration | Advance time by 250 ms with an empty delta queue. | PASS — Both queues remained empty. |
| TC-3.1 | Worker Sync | Four producers submitted 256 jobs to four workers. Each job had an atomic execution counter and a timing check. | PASS — Every counter reached exactly one, and no job started before its deadline. |
| TC-3.2 | Worker Sync | Start workers before producers submit jobs. Review the idle path. | Verified by code inspection — Workers block in `sem_wait()` until work is available, without polling the ready queue. |
| TC-3.3 | Shutdown | Start shutdown with four jobs running, four ready, and one future job pending. | PASS — All eight ready or running jobs finished. The pending job was freed without running, and all threads joined. |

## Sanitizer Prerequisites

On Oracle Linux, the sanitizer builds require the GCC runtime packages
`libasan` and `libtsan`. The regular build and test run do not need them.

In the course VM, we installed both packages from local RPMs downloaded from
Oracle Linux AppStream because the VM could not resolve the repository hostname.
We then ran the full test suite with each sanitizer separately.

## Reproduce the Tests

Run from this directory in the Linux VM.

```bash
gcc -Wall -Wextra -Werror -pthread test-job-queue.c -o /tmp/test-job-queue
timeout 10s /tmp/test-job-queue

gcc -Wall -Wextra -Werror -g -O1 -pthread -fsanitize=address \
  -fno-omit-frame-pointer test-job-queue.c -o /tmp/test-job-queue-asan
ASAN_OPTIONS=detect_leaks=1 timeout 20s /tmp/test-job-queue-asan

gcc -Wall -Wextra -Werror -g -O1 -pthread -fsanitize=thread \
  test-job-queue.c -o /tmp/test-job-queue-tsan
TSAN_OPTIONS=halt_on_error=1 timeout 20s /tmp/test-job-queue-tsan
```

The regular, AddressSanitizer, and ThreadSanitizer runs each printed six PASS
lines. No memory errors, leaks, or data races were reported in those runs.