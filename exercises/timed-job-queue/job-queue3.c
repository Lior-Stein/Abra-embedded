#include <malloc.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdint.h>
#include <time.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>

struct job {
  /* Link field for linked list.  */
  struct job* next; 
  int64_t delta_ns;
  int delay_ms;
  int64_t submitted_ns;

  /* Other fields describing work to be done... */
};

/* A linked list of pending jobs.  */
struct job* job_queue;
static struct job* job_queue_tail;
static int workers_stopping;
static struct job* delta_queue;
static int64_t last_update_ns;
static timer_t job_timer;
static pthread_t timer_thread;
static sigset_t timer_signals;
static int timer_stopping;

static pthread_mutex_t delta_queue_mutex = PTHREAD_MUTEX_INITIALIZER;

extern void process_job (struct job*);

/* A mutex protecting job_queue.  */
pthread_mutex_t job_queue_mutex = PTHREAD_MUTEX_INITIALIZER;

/* A semaphore counting the number of jobs in the queue.  */
sem_t job_queue_count;

/* Perform one-time initialization of the job queue.  */

void initialize_job_queue ()
{
  /* The queue is initially empty.  */
  job_queue = NULL;
  job_queue_tail = NULL;
  delta_queue = NULL;
  /* Initialize the semaphore which counts jobs in the queue.  Its
     initial value should be zero.  */
  sem_init (&job_queue_count, 0, 0);
}

static void wait_for_sem (sem_t* sem)
{
  while (sem_wait (sem) == -1) {
    if (errno == EINTR)
      continue;
    perror ("sem_wait");
    exit (EXIT_FAILURE);
  }
}

/* Process ready jobs until shutdown and the ready queue is empty. */
void* thread_function (void* arg)
{
  (void)arg;

  for (;;) {
    struct job* next_job;

    wait_for_sem (&job_queue_count);
    pthread_mutex_lock (&job_queue_mutex);

    if (workers_stopping && job_queue == NULL) {
      pthread_mutex_unlock (&job_queue_mutex);
      break;
    }

    next_job = job_queue;
    job_queue = next_job->next;
    if (job_queue == NULL)
      job_queue_tail = NULL;

    pthread_mutex_unlock (&job_queue_mutex);

    process_job (next_job);
    free (next_job);
  }

  return NULL;
}

static void stop_workers (pthread_t* workers, size_t count)
{
  pthread_mutex_lock (&job_queue_mutex);
  workers_stopping = 1;
  pthread_mutex_unlock (&job_queue_mutex);

  for (size_t i = 0; i < count; i++) {
    if (sem_post (&job_queue_count) == -1) {
      perror ("sem_post");
      exit (EXIT_FAILURE);
    }
  }

  for (size_t i = 0; i < count; i++) {
    if (pthread_join (workers[i], NULL) != 0) {
      fputs ("pthread_join failed\n", stderr);
      exit (EXIT_FAILURE);
    }
  }
}

/* Add a ready job to the end of the job queue. */
void enqueue_job (struct job* new_job)
{
  pthread_mutex_lock (&job_queue_mutex);

  new_job->next = NULL;
  if (job_queue_tail == NULL)
    job_queue = new_job;
  else
    job_queue_tail->next = new_job;
  job_queue_tail = new_job;

  sem_post (&job_queue_count);
  pthread_mutex_unlock (&job_queue_mutex);
}


/* Caller holds delta_queue_mutex. */
static void advance_time_locked (int64_t elapsed_ns)
{
  while (delta_queue != NULL && elapsed_ns >= delta_queue->delta_ns) {
    struct job* job = delta_queue;
    elapsed_ns -= job->delta_ns;
    delta_queue = job->next;
    enqueue_job (job);
  }

  if (delta_queue != NULL)
    delta_queue->delta_ns -= elapsed_ns;
}


static int update_time_locked (void)
{
  struct timespec now;
  int64_t now_ns;

  if (clock_gettime (CLOCK_MONOTONIC, &now) == -1)
    return -1;

  now_ns = (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
  if (delta_queue != NULL)
    advance_time_locked (now_ns - last_update_ns);

  last_update_ns = now_ns;
  return 0;
}


static void arm_timer_locked (void)
{
  struct itimerspec setting = {0};

  if (delta_queue != NULL) {
    int64_t due_ns = last_update_ns + delta_queue->delta_ns;
    setting.it_value.tv_sec = due_ns / 1000000000LL;
    setting.it_value.tv_nsec = due_ns % 1000000000LL;
  }

  if (timer_settime (job_timer, TIMER_ABSTIME, &setting, NULL) == -1) {
    perror ("timer_settime");
    exit (EXIT_FAILURE);
  }
}

static void* timer_function (void* arg)
{
  (void)arg;
  for (;;) {
    int signo;
    if (sigwait (&timer_signals, &signo) != 0) {
      fputs ("sigwait failed\n", stderr);
      exit (EXIT_FAILURE);
    }

    pthread_mutex_lock (&delta_queue_mutex);
    if (timer_stopping) {
      pthread_mutex_unlock (&delta_queue_mutex);
      break;
    }


    if (update_time_locked () == -1) {
      perror ("clock_gettime");
      exit (EXIT_FAILURE);
    }
    arm_timer_locked ();
    pthread_mutex_unlock (&delta_queue_mutex);
  }
  return NULL;
}

void start_timer (void)
{
  struct sigevent event = {
    .sigev_notify = SIGEV_SIGNAL,
    .sigev_signo = SIGRTMIN
  };

  sigemptyset (&timer_signals);
  sigaddset (&timer_signals, event.sigev_signo);
  if (pthread_sigmask (SIG_BLOCK, &timer_signals, NULL) != 0) {
    fputs ("pthread_sigmask failed\n", stderr);
    exit (EXIT_FAILURE);
  }

  if (timer_create (CLOCK_MONOTONIC, &event, &job_timer) == -1) {
    perror ("timer_create");
    exit (EXIT_FAILURE);
  }

  if (pthread_create (&timer_thread, NULL, timer_function, NULL) != 0) {
    timer_delete (job_timer);
    fputs ("pthread_create failed\n", stderr);
    exit (EXIT_FAILURE);
  }
}

static void stop_timer (void)
{
  pthread_mutex_lock (&delta_queue_mutex);
  timer_stopping = 1;

  if (timer_delete (job_timer) == -1) {
    perror ("timer_delete");
    exit (EXIT_FAILURE);
  }

  while (delta_queue != NULL) {
    struct job* job = delta_queue;
    delta_queue = job->next;
    free (job);
  }

  if (pthread_kill (timer_thread, SIGRTMIN) != 0) {
    fputs ("pthread_kill failed\n", stderr);
    exit (EXIT_FAILURE);
  }
  pthread_mutex_unlock (&delta_queue_mutex);

  if (pthread_join (timer_thread, NULL) != 0) {
    fputs ("pthread_join failed\n", stderr);
    exit (EXIT_FAILURE);
  }
}


static void insert_job_locked (struct job* new_job, int64_t remaining_ns)
{
  struct job** link = &delta_queue;

  while (*link != NULL && remaining_ns >= (*link)->delta_ns) {
    remaining_ns -= (*link)->delta_ns;
    link = &(*link)->next;
  }

  new_job->delta_ns = remaining_ns;
  new_job->next = *link;
  if (new_job->next != NULL)
    new_job->next->delta_ns -= remaining_ns;
  *link = new_job;
}

int schedule_job (int delay_ms)
{
  struct job* new_job;
  int64_t remaining_ns;

  if (delay_ms < 0)
    return -1;

  new_job = malloc (sizeof (*new_job));
  if (new_job == NULL)
    return -1;

  remaining_ns = (int64_t)delay_ms * 1000000;

  pthread_mutex_lock (&delta_queue_mutex);

    if (timer_stopping || update_time_locked () == -1) {
    pthread_mutex_unlock (&delta_queue_mutex);
    free (new_job);
    return -1;
  }

  new_job->delay_ms = delay_ms;
  new_job->submitted_ns = last_update_ns;

  insert_job_locked (new_job, remaining_ns);

  advance_time_locked (0);
  arm_timer_locked ();

  pthread_mutex_unlock (&delta_queue_mutex);
  return 0;
}

#ifndef JOB_QUEUE_TEST
static sem_t finished_jobs;

void process_job (struct job* job)
{
  struct timespec now;
  int64_t now_ns;

  if (clock_gettime (CLOCK_MONOTONIC, &now) == -1) {
    perror ("clock_gettime");
    exit (EXIT_FAILURE);
  }

  now_ns = (int64_t)now.tv_sec * 1000000000LL + now.tv_nsec;
  printf ("Requested: %d ms, elapsed: %lld ms\n",
          job->delay_ms,
          (long long)((now_ns - job->submitted_ns) / 1000000LL));
  sem_post (&finished_jobs);
}


int main (void)
{
  enum { WORKER_COUNT = 4 };
  pthread_t workers[WORKER_COUNT];
  const int delays[] = {400, 100, 250, 0};
  const size_t count = sizeof (delays) / sizeof (delays[0]);

  initialize_job_queue ();
  if (sem_init (&finished_jobs, 0, 0) == -1) {
    perror ("sem_init");
    return EXIT_FAILURE;
  }

  start_timer ();
  for (size_t i = 0; i < WORKER_COUNT; i++) {
    if (pthread_create (&workers[i], NULL, thread_function, NULL) != 0) {
      fputs ("pthread_create failed\n", stderr);
      stop_timer ();
      stop_workers (workers, i);
      return EXIT_FAILURE;
    }
  }

  for (size_t i = 0; i < count; i++) {
    if (schedule_job (delays[i]) == -1) {
      fputs ("schedule_job failed\n", stderr);
      return EXIT_FAILURE;
    }
  }

  for (size_t i = 0; i < count; i++)
    wait_for_sem (&finished_jobs);

  stop_timer ();
  stop_workers (workers, WORKER_COUNT);
  sem_destroy (&finished_jobs);
  sem_destroy (&job_queue_count);
  pthread_mutex_destroy (&job_queue_mutex);
  pthread_mutex_destroy (&delta_queue_mutex);
  return EXIT_SUCCESS;

}
#endif