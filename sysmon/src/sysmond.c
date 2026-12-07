
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <sysmon_ipc.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <mqueue.h>
#include <time.h>

#define MAX_RESTART_ATTEMPTS 3U
#define RESTART_DELAY_SECONDS 1

typedef struct {
    unsigned int attempts;
    struct timespec next_attempt;
} RestartState;

extern char **environ;
static mqd_t mem_queue = (mqd_t)-1;
static mqd_t cpu_queue = (mqd_t)-1;
static mqd_t proc_queue = (mqd_t)-1;

static pid_t mem_pid = -1;
static pid_t cpu_pid = -1;
static pid_t proc_pid = -1;


volatile sig_atomic_t stop_requested = 0;

void stop_handler(int sig)
{
    (void)sig;
    stop_requested = 1;
}


static mqd_t create_queue(const char *name, size_t message_size)
{
    if (mq_unlink(name) == -1 && errno != ENOENT) {
        perror("mq_unlink");
        return (mqd_t)-1;
    }

    struct mq_attr attr = {
        .mq_maxmsg = MAX_MESSAGES,
        .mq_msgsize = (long)message_size
    };

    mqd_t queue = mq_open(name, O_CREAT | O_RDONLY | O_NONBLOCK, 0666, &attr);
    if (queue == (mqd_t)-1)
        perror(name);

    return queue;
}

static pid_t spawn_sensor(char *path)
{
    pid_t pid = fork();

    if (pid == -1) {
        perror("fork");
        return -1;
    }

    if (pid == 0) {
        mq_close(mem_queue);
        mq_close(cpu_queue);
        mq_close(proc_queue);

        char *args[] = {path, NULL};
        execve(path, args, environ);

        perror(path);
        _exit(1);
    }

    return pid;
}

int init(void)
{
    struct sigaction sa = {0};
    sa.sa_handler = stop_handler;
    sigemptyset(&sa.sa_mask);

    if (sigaction(SIGINT, &sa, NULL) == -1 ||
        sigaction(SIGTERM, &sa, NULL) == -1) {
        perror("sigaction");
        return 1;
    }

    mem_queue = create_queue(MEM_QUEUE_NAME, sizeof(MemData));
    if (mem_queue == (mqd_t)-1)
        return 1;

    cpu_queue = create_queue(CPU_QUEUE_NAME, sizeof(CpuData));
    if (cpu_queue == (mqd_t)-1)
        return 1;

    proc_queue = create_queue(PROC_QUEUE_NAME, sizeof(ProcData));
    if (proc_queue == (mqd_t)-1)
        return 1;

    mem_pid = spawn_sensor("./bin/mem_sensor");
    if (mem_pid == -1)
        return 1;

    cpu_pid = spawn_sensor("./bin/cpu_sensor");
    if (cpu_pid == -1)
        return 1;

    proc_pid = spawn_sensor("./bin/proc_sensor");
    if (proc_pid == -1)
        return 1;

    return 0;
}

static int receive_sample(mqd_t queue, void *data, size_t size,
                          unsigned int *priority)
{
    if (stop_requested)
        return -1;

    ssize_t received = mq_receive(queue, data, size, priority);

    if (stop_requested)
        return -1;

    if (received == -1) {
        if (errno == EAGAIN)
            return 0;

        perror("mq_receive");
        return -1;
    }

    if (received != (ssize_t)size) {
        fprintf(stderr, "Unexpected message size\n");
        return -1;
    }

    return 1;
}

static int check_sensor_exit(pid_t *pid, const char *name)
{
    if (*pid <= 0)
        return 0;

    int status;
    pid_t finished = waitpid(*pid, &status, WNOHANG);

    if (finished == 0)
        return 0;

    if (finished == -1) {
        if (errno == EINTR)
            return 0;

        perror("waitpid");
        return -1;
    }

    if (WIFEXITED(status)) {
        fprintf(stderr, "%s (PID %ld) exited with status %d\n",
                name, (long)finished, WEXITSTATUS(status));
    } else if (WIFSIGNALED(status)) {
        fprintf(stderr, "%s (PID %ld) terminated by signal %d\n",
                name, (long)finished, WTERMSIG(status));
    } else {
        return 0;
    }

    *pid = -1;
    return 1;
}

static int recover_sensor(pid_t *pid, const char *name, char *path,
                          RestartState *restart)
{
    if (check_sensor_exit(pid, name) < 0)
        return -1;

    if (stop_requested || *pid > 0 ||
        restart->attempts >= MAX_RESTART_ATTEMPTS)
        return 0;

    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) == -1) {
        perror("clock_gettime");
        return -1;
    }

    if (restart->attempts > 0 &&
        (now.tv_sec < restart->next_attempt.tv_sec ||
         (now.tv_sec == restart->next_attempt.tv_sec &&
          now.tv_nsec < restart->next_attempt.tv_nsec)))
        return 0;

    restart->next_attempt = now;
    restart->next_attempt.tv_sec += RESTART_DELAY_SECONDS;

    ++restart->attempts;
    fprintf(stderr, "%s: restart attempt %u/%u\n",
            name, restart->attempts, MAX_RESTART_ATTEMPTS);

    *pid = spawn_sensor(path);
    return 0;
}

int processing(void)
{
    RestartState mem_restart = {0};
    RestartState cpu_restart = {0};
    RestartState proc_restart = {0};

    while (!stop_requested) {
        if (recover_sensor(&mem_pid, "mem_sensor", "./bin/mem_sensor",
                           &mem_restart) < 0 ||
            recover_sensor(&cpu_pid, "cpu_sensor", "./bin/cpu_sensor",
                           &cpu_restart) < 0 ||
            recover_sensor(&proc_pid, "proc_sensor", "./bin/proc_sensor",
                           &proc_restart) < 0)
            break;

        if (!stop_requested &&
            mem_pid <= 0 && cpu_pid <= 0 && proc_pid <= 0 &&
            mem_restart.attempts >= MAX_RESTART_ATTEMPTS &&
            cpu_restart.attempts >= MAX_RESTART_ATTEMPTS &&
            proc_restart.attempts >= MAX_RESTART_ATTEMPTS) {
            fprintf(stderr, "All sensors are down. Restart attempts exhausted.\n");
            return 1;
        }

        MemData mem_data;
        unsigned int priority;

        int mem_result = (mem_pid > 0)
            ? receive_sample(mem_queue, &mem_data, sizeof(mem_data), &priority)
            : 0;

        if (mem_result < 0)
            break;

        if (mem_result == 1) {
            printf("=== Memory (PID %ld, Priority %u) ===\n", (long)mem_pid, priority);
            printf("MemTotal: %ld kB\n", mem_data.mem_total);
            printf("MemFree: %ld kB\n", mem_data.mem_free);
            printf("MemAvailable: %ld kB\n", mem_data.mem_avail);
            printf("SwapTotal: %ld kB\n", mem_data.swap_total);
            printf("SwapFree: %ld kB\n", mem_data.swap_free);
        }

  
        CpuData cpu_data;

        int cpu_result = (cpu_pid > 0)
            ? receive_sample(cpu_queue, &cpu_data, sizeof(cpu_data), &priority)
            : 0;


        if (cpu_result < 0)
            break;

        if(cpu_result ==1){
            printf("\n=== CPU (PID %ld, Priority %u) ===\n",(long)cpu_pid, priority);
            printf("1 min load: %.2f\n", cpu_data.load1);
            printf("5 min load: %.2f\n", cpu_data.load5);
            printf("15 min load: %.2f\n", cpu_data.load15);

        }    
    


        ProcData proc_data;

        int proc_result = (proc_pid > 0)
            ? receive_sample(proc_queue, &proc_data, sizeof(proc_data), &priority)
            : 0;

        if (proc_result < 0)
            break;


        if (proc_result == 1){
             printf("\n=== Processes (PID %ld, Priority %u) ===\n",(long)proc_pid, priority);
             printf("Active processes: %d\n", proc_data.total_procs);
        }

        if (mem_result == 0 && cpu_result == 0 && proc_result == 0 &&
            !stop_requested)
            sleep(1);

    }
    return stop_requested ? 0 : 1;

}

static void remove_queue(mqd_t queue, const char *name)
{
    if (queue == (mqd_t)-1)
        return;

    mq_close(queue);
    mq_unlink(name);
}

void teardown(void)
{
    pid_t pids[] = {mem_pid, cpu_pid, proc_pid};
    size_t count = sizeof(pids) / sizeof(pids[0]);

    for (size_t i = 0; i < count; i++) {
        if (pids[i] > 0)
            kill(pids[i], SIGTERM);
    }

    for (size_t i = 0; i < count; i++) {
        if (pids[i] > 0) {
            while (waitpid(pids[i], NULL, 0) == -1 && errno == EINTR) {
                /* Retry if the wait was interrupted by a signal. */
            }
        }
    }

    remove_queue(mem_queue, MEM_QUEUE_NAME);
    remove_queue(cpu_queue, CPU_QUEUE_NAME);
    remove_queue(proc_queue, PROC_QUEUE_NAME);
}

int main(void)
{
    int status = init();

    if (status == 0)
        status = processing();

    teardown();
    return status;
}
