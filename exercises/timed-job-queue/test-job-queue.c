#define JOB_QUEUE_TEST
#include "job-queue3.c"

#include <assert.h>
#include <stdatomic.h>

/* TC-1.2 - Verify out-of-order insertion and tied deadlines. */
static void test_delta_order (void)
{
  const int64_t ms = 1000000;
  struct job late = {0}, first = {0}, middle = {0}, tied = {0};

  initialize_job_queue ();
  pthread_mutex_lock (&delta_queue_mutex);

  insert_job_locked (&late,   400 * ms);
  insert_job_locked (&first,  100 * ms);
  insert_job_locked (&middle, 250 * ms);
  insert_job_locked (&tied,   100 * ms);

  assert (delta_queue == &first && first.delta_ns == 100 * ms);
  assert (first.next == &tied && tied.delta_ns == 0);
  assert (tied.next == &middle && middle.delta_ns == 150 * ms);
  assert (middle.next == &late && late.delta_ns == 150 * ms);
  assert (late.next == NULL);

  advance_time_locked (100 * ms);
  assert (job_queue == &first && first.next == &tied && tied.next == NULL);
  assert (delta_queue == &middle && middle.delta_ns == 150 * ms);

  advance_time_locked (180 * ms);
  assert (tied.next == &middle && middle.next == NULL);
  assert (delta_queue == &late && late.delta_ns == 120 * ms);

  advance_time_locked (120 * ms);
  assert (delta_queue == NULL && middle.next == &late && late.next == NULL);

  job_queue = job_queue_tail = NULL;
  pthread_mutex_unlock (&delta_queue_mutex);
  sem_destroy (&job_queue_count);
  puts ("PASS: delta order, tied deadlines and partial expiration");
 
}

enum { WORKERS = 4, PRODUCERS = 4, JOBS_PER_PRODUCER = 64 };
enum { TOTAL_JOBS = PRODUCERS * JOBS_PER_PRODUCER };

static atomic_int runs[TOTAL_JOBS];
static sem_t completed;

enum { SHUTDOWN_JOBS = 2 * WORKERS };
static sem_t started, allow_finish;
static atomic_int shutdown_mode, shutdown_done;

void process_job (struct job* job)
{

  if (atomic_load (&shutdown_mode)) {
    assert (job->delay_ms == 0);
    assert (sem_post (&started) == 0);
    wait_for_sem (&allow_finish);
    atomic_fetch_add (&shutdown_done, 1);
    return;
  }
  struct timespec now;
  int delay_ms = job->delay_ms;
  assert (delay_ms >= 0 && delay_ms < TOTAL_JOBS);
  assert (clock_gettime (CLOCK_MONOTONIC, &now) == 0);

  int64_t now_ns = (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
  assert (now_ns - job->submitted_ns >= (int64_t)delay_ms * 1000000LL);
  assert (atomic_fetch_add (&runs[delay_ms], 1) == 0);
  assert (sem_post (&completed) == 0);
}

static void* submit_jobs (void* arg)
{
  int first = *(int*)arg * JOBS_PER_PRODUCER;

  for (int delay = first + JOBS_PER_PRODUCER - 1; delay >= first; delay--)
    assert (schedule_job (delay) == 0);

  return NULL;
}



/* Shared helper for TC-1.1 and TC-2.2 - Verify ascending order and release in 50 ms steps. */
static void test_ordered_ticks (int first_ms, int second_ms, int last_ms)
{
  const int64_t ms = 1000000;
  struct job a = {0}, b = {0}, c = {0};

  initialize_job_queue ();
  pthread_mutex_lock (&delta_queue_mutex);

  insert_job_locked (&a, first_ms * ms);
  insert_job_locked (&b, second_ms * ms);
  insert_job_locked (&c, last_ms * ms);

  assert (delta_queue == &a && a.next == &b && b.next == &c && c.next == NULL);
  assert (a.delta_ns == first_ms * ms);
  assert (b.delta_ns == (second_ms - first_ms) * ms);
  assert (c.delta_ns == (last_ms - second_ms) * ms);

  for (int elapsed = 0; elapsed < last_ms;) {
    int ready;
    elapsed += 50;
    advance_time_locked (50 * ms);
    assert (sem_getvalue (&job_queue_count, &ready) == 0);
    assert (ready == (elapsed >= first_ms) + (elapsed >= second_ms)
                    + (elapsed >= last_ms));
  }

  assert (delta_queue == NULL);
  assert (job_queue == &a && a.next == &b && b.next == &c && c.next == NULL);
  job_queue = job_queue_tail = NULL;
  pthread_mutex_unlock (&delta_queue_mutex);
  sem_destroy (&job_queue_count);
}

/* TC-2.1 and TC-2.3 - Verify batch expiration, remaining delay, and empty-queue behavior. */
static void test_batch_expiration (void)
{
  const int64_t ms = 1000000;
  struct job a = {0}, b = {0}, c = {0}, d = {0};

  initialize_job_queue ();
  pthread_mutex_lock (&delta_queue_mutex);

  advance_time_locked (250 * ms);
  assert (delta_queue == NULL && job_queue == NULL);

  insert_job_locked (&a, 100 * ms);
  insert_job_locked (&b, 150 * ms);
  insert_job_locked (&c, 200 * ms);
  insert_job_locked (&d, 600 * ms);

  advance_time_locked (250 * ms);
  assert (job_queue == &a && a.next == &b && b.next == &c && c.next == NULL);
  assert (delta_queue == &d && d.delta_ns == 350 * ms && d.next == NULL);

  job_queue = job_queue_tail = delta_queue = NULL;
  pthread_mutex_unlock (&delta_queue_mutex);
  sem_destroy (&job_queue_count);
  puts ("PASS: TC-2.1 batch expiration and TC-2.3 empty queue");
}

static void* release_on_shutdown (void* arg)
{
  (void)arg;
  for (;;) {
    pthread_mutex_lock (&job_queue_mutex);
    int closing = workers_stopping;
    pthread_mutex_unlock (&job_queue_mutex);
    if (closing)
      break;
    nanosleep (&(struct timespec){.tv_nsec = 1000000}, NULL);
  }

  for (int i = 0; i < SHUTDOWN_JOBS; i++)
    assert (sem_post (&allow_finish) == 0);

  return NULL;
}

/* TC-1.3 and TC-3.3 - Verify zero delay and shutdown with jobs in all states. */
static void test_shutdown (pthread_t* workers)
{
  pthread_t releaser;
  int ready;

  assert (sem_init (&started, 0, 0) == 0);
  assert (sem_init (&allow_finish, 0, 0) == 0);
  atomic_store (&shutdown_mode, 1);

  assert (schedule_job (0) == 0);
  wait_for_sem (&started);

  assert (schedule_job (60000) == 0);
  for (int i = 1; i < SHUTDOWN_JOBS; i++)
    assert (schedule_job (0) == 0);
  for (int i = 1; i < WORKERS; i++)
    wait_for_sem (&started);

  pthread_mutex_lock (&delta_queue_mutex);
  assert (delta_queue != NULL && delta_queue->delay_ms == 60000);
  pthread_mutex_unlock (&delta_queue_mutex);
  assert (sem_getvalue (&job_queue_count, &ready) == 0);
  assert (ready == SHUTDOWN_JOBS - WORKERS);

  stop_timer ();
  assert (delta_queue == NULL);
  assert (pthread_create (&releaser, NULL, release_on_shutdown, NULL) == 0);
  stop_workers (workers, WORKERS);
  assert (pthread_join (releaser, NULL) == 0);

  assert (atomic_load (&shutdown_done) == SHUTDOWN_JOBS);
  assert (job_queue == NULL && job_queue_tail == NULL);
  sem_destroy (&started);
  sem_destroy (&allow_finish);
  puts ("PASS: TC-1.3 zero delay and TC-3.3 shutdown");
}

/* TC-3.1 - Verify that every job runs exactly once and not before its deadline. */
static void test_workers (void)
{
  pthread_t workers[WORKERS];
  pthread_t producers[PRODUCERS];
  int producer_id[PRODUCERS];

  initialize_job_queue ();
  assert (sem_init (&completed, 0, 0) == 0);
  start_timer ();

  for (int i = 0; i < WORKERS; i++)
    assert (pthread_create (&workers[i], NULL, thread_function, NULL) == 0);

  for (int i = 0; i < PRODUCERS; i++) {
    producer_id[i] = i;
    assert (pthread_create (&producers[i], NULL, submit_jobs,
                            &producer_id[i]) == 0);
  }

  for (int i = 0; i < PRODUCERS; i++)
    assert (pthread_join (producers[i], NULL) == 0);

  for (int i = 0; i < TOTAL_JOBS; i++)
    wait_for_sem (&completed);

  test_shutdown (workers);

  for (int i = 0; i < TOTAL_JOBS; i++)
    assert (atomic_load (&runs[i]) == 1);

  sem_destroy (&completed);
  sem_destroy (&job_queue_count);
  pthread_mutex_destroy (&job_queue_mutex);
  pthread_mutex_destroy (&delta_queue_mutex);
  puts ("PASS: 256 jobs, exactly once, none early");
}

int main (void)
{
  test_delta_order ();
  test_batch_expiration ();
  test_ordered_ticks (100, 250, 500);
  puts ("PASS: TC-1.1 ascending order");
  test_ordered_ticks (120, 300, 500);
  puts ("PASS: TC-2.2 50 ms ticks");
  test_workers ();
  return 0;
}