#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef enum {
    BLOCK_NONE = 0,
    BLOCK_READ_TIMEOUT,
    BLOCK_WRITE_NO_READER,
    BLOCK_FD_CLOSED,
    BLOCK_SIGNAL_TIMEOUT
} block_type_t;

static volatile sig_atomic_t parent_from_c1 = 0;
static volatile sig_atomic_t parent_from_c2 = 0;
static volatile sig_atomic_t child1_turn = 0;
static volatile sig_atomic_t child2_turn = 0;
static volatile sig_atomic_t stop_flag = 0;
static volatile sig_atomic_t timeout_flag = 0;
static volatile sig_atomic_t sigpipe_flag = 0;
static volatile sig_atomic_t block_type = BLOCK_NONE;
static volatile sig_atomic_t block_fd = -1;

#define BLOCK_TIMEOUT_SEC 3

static pid_t global_child1 = 0;
static pid_t global_child2 = 0;
static int global_max_value = 0;
static int global_last_value = 0;
static int global_expect_child = 1;
static char current_context[128] = "main: 初始化";
static const char *block_context = NULL;

static void on_parent_from_c1(int signo) {
    (void)signo;
    parent_from_c1 = 1;
}

static void on_parent_from_c2(int signo) {
    (void)signo;
    parent_from_c2 = 1;
}

static void on_child1_turn(int signo) {
    (void)signo;
    child1_turn = 1;
}

static void on_child2_turn(int signo) {
    (void)signo;
    child2_turn = 1;
}

static void on_stop(int signo) {
    (void)signo;
    stop_flag = 1;
}

static void set_context(const char *ctx) {
    if (ctx != NULL) {
        strncpy(current_context, ctx, sizeof(current_context) - 1);
        current_context[sizeof(current_context) - 1] = '\0';
    }
}

static void on_alarm(int signo) {
    (void)signo;
    timeout_flag = 1;
    stop_flag = 1;
    if (block_type == BLOCK_NONE) {
        block_type = BLOCK_SIGNAL_TIMEOUT;
        block_context = current_context;
    }
}

static void on_sigpipe(int signo) {
    (void)signo;
    sigpipe_flag = 1;
    stop_flag = 1;
    block_type = BLOCK_WRITE_NO_READER;
    block_context = current_context;
}

static void install_handler(int signo, void (*handler)(int)) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    if (sigaction(signo, &sa, NULL) == -1) {
        perror("sigaction");
        exit(EXIT_FAILURE);
    }
}

static void start_timeout(void) {
    struct itimerval it;
    memset(&it, 0, sizeof(it));
    it.it_value.tv_sec = BLOCK_TIMEOUT_SEC;
    it.it_value.tv_usec = 0;
    if (setitimer(ITIMER_REAL, &it, NULL) == -1) {
        perror("setitimer");
    }
}

static void reset_timeout(void) {
    struct itimerval it;
    memset(&it, 0, sizeof(it));
    if (setitimer(ITIMER_REAL, &it, NULL) == -1) {
        perror("setitimer");
    }
    timeout_flag = 0;
    start_timeout();
}

static void stop_timeout(void) {
    struct itimerval it;
    memset(&it, 0, sizeof(it));
    if (setitimer(ITIMER_REAL, &it, NULL) == -1) {
        perror("setitimer");
    }
}

#define CLEANUP_TIMEOUT_MS 2000
#define WAIT_INTERVAL_MS 10

static int waitpid_with_timeout(pid_t pid, int timeout_ms) {
    if (pid <= 0) {
        return 0;
    }
    int status;
    pid_t ret;
    int elapsed = 0;
    while (elapsed < timeout_ms) {
        ret = waitpid(pid, &status, WNOHANG);
        if (ret == pid) {
            return 1;
        }
        if (ret == -1) {
            if (errno == ECHILD) {
                return 1;
            }
            return -1;
        }
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = WAIT_INTERVAL_MS * 1000000L;
        nanosleep(&ts, NULL);
        elapsed += WAIT_INTERVAL_MS;
    }
    kill(pid, SIGKILL);
    elapsed = 0;
    while (elapsed < 500) {
        ret = waitpid(pid, &status, WNOHANG);
        if (ret == pid || (ret == -1 && errno == ECHILD)) {
            return 1;
        }
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = WAIT_INTERVAL_MS * 1000000L;
        nanosleep(&ts, NULL);
        elapsed += WAIT_INTERVAL_MS;
    }
    return -1;
}

static void cleanup_children(void) {
    stop_timeout();
    fprintf(stderr, "[清理] 正在终止子进程...\n");
    fflush(stderr);

    if (global_child1 > 0) {
        kill(global_child1, SIGTERM);
    }
    if (global_child2 > 0) {
        kill(global_child2, SIGTERM);
    }

    if (global_child1 > 0) {
        int ret = waitpid_with_timeout(global_child1, CLEANUP_TIMEOUT_MS);
        if (ret == -1) {
            fprintf(stderr, "[清理] 警告: 子进程1 (PID %d) 清理超时\n", global_child1);
        } else {
            fprintf(stderr, "[清理] 子进程1 (PID %d) 已清理\n", global_child1);
        }
        fflush(stderr);
    }
    if (global_child2 > 0) {
        int ret = waitpid_with_timeout(global_child2, CLEANUP_TIMEOUT_MS);
        if (ret == -1) {
            fprintf(stderr, "[清理] 警告: 子进程2 (PID %d) 清理超时\n", global_child2);
        } else {
            fprintf(stderr, "[清理] 子进程2 (PID %d) 已清理\n", global_child2);
        }
        fflush(stderr);
    }
    fprintf(stderr, "[清理] 子进程清理完成\n");
    fflush(stderr);
}

static const char *block_type_name(block_type_t type) {
    switch (type) {
        case BLOCK_READ_TIMEOUT:    return "读阻塞(无数据超时)";
        case BLOCK_WRITE_NO_READER: return "写阻塞(无读者SIGPIPE)";
        case BLOCK_FD_CLOSED:       return "管道关闭(FD已关闭)";
        case BLOCK_SIGNAL_TIMEOUT:  return "信号超时(无响应)";
        default:                    return "未知堵塞";
    }
}

static void print_reproduce_params(void) {
    fprintf(stderr, "\n========== 堵塞检测报告 ==========\n");
    fprintf(stderr, "堵塞类型: %s\n", block_type_name((block_type_t)block_type));
    fprintf(stderr, "堵塞上下文: %s\n", block_context ? block_context : "未知");
    if (block_fd >= 0) {
        fprintf(stderr, "关联文件描述符: %d\n", (int)block_fd);
    }
    fprintf(stderr, "最后处理的值: %d\n", global_last_value);
    fprintf(stderr, "期望子进程: %d\n", global_expect_child);
    fprintf(stderr, "\n========== 可复现实验参数 ==========\n");
    fprintf(stderr, "运行命令: echo %d | %s\n", global_max_value, "./pingpong");
    fprintf(stderr, "复现条件说明:\n");
    fprintf(stderr, "  1. 确保程序有权限创建子进程和管道\n");
    fprintf(stderr, "  2. 最大常量设置为: %d\n", global_max_value);
    fprintf(stderr, "  3. 触发堵塞时的值: %d\n", global_last_value);
    fprintf(stderr, "  4. 超时阈值: %d 秒\n", BLOCK_TIMEOUT_SEC);
    if (block_type == BLOCK_READ_TIMEOUT) {
        fprintf(stderr, "  5. 堵塞场景: 读端等待超过 %d 秒无数据到达\n", BLOCK_TIMEOUT_SEC);
    } else if (block_type == BLOCK_WRITE_NO_READER) {
        fprintf(stderr, "  5. 堵塞场景: 写端写入时所有读端已关闭\n");
    } else if (block_type == BLOCK_FD_CLOSED) {
        fprintf(stderr, "  5. 堵塞场景: 管道文件描述符被提前关闭\n");
    } else if (block_type == BLOCK_SIGNAL_TIMEOUT) {
        fprintf(stderr, "  5. 堵塞场景: 等待子进程信号超过 %d 秒\n", BLOCK_TIMEOUT_SEC);
    }
    fprintf(stderr, "====================================\n");
    fflush(stderr);
}

static void wait_for_flag(volatile sig_atomic_t *flag, const char *ctx) {
    set_context(ctx);
    while (!*flag && !stop_flag && !timeout_flag) {
        pause();
    }
    if (timeout_flag && block_type == BLOCK_NONE) {
        block_type = BLOCK_SIGNAL_TIMEOUT;
        block_context = ctx;
    }
}

static void write_int(int fd, int value) {
    if (stop_flag) {
        return;
    }
    set_context("write_int: 写入管道");
    ssize_t n = write(fd, &value, sizeof(value));
    if (n == -1) {
        if (errno == EPIPE) {
            block_type = BLOCK_WRITE_NO_READER;
            block_fd = fd;
            block_context = "write_int: 管道写端无读者";
            stop_flag = 1;
            return;
        }
        if (errno == EBADF) {
            block_type = BLOCK_FD_CLOSED;
            block_fd = fd;
            block_context = "write_int: 文件描述符已关闭";
            stop_flag = 1;
            return;
        }
        perror("write");
        exit(EXIT_FAILURE);
    }
    if (n != (ssize_t)sizeof(value)) {
        fprintf(stderr, "write_int: 写入字节不完整\n");
        exit(EXIT_FAILURE);
    }
}

static int read_int(int fd, int *value) {
    if (stop_flag) {
        return 0;
    }
    set_context("read_int: 读取管道");
    ssize_t n;
    while (1) {
        n = read(fd, value, sizeof(*value));
        if (n != -1 || errno != EINTR) {
            break;
        }
        if (timeout_flag || stop_flag) {
            block_type = BLOCK_READ_TIMEOUT;
            block_fd = fd;
            block_context = "read_int: 读阻塞超时(无数据)";
            stop_flag = 1;
            return 0;
        }
    }
    if (n == 0) {
        block_type = BLOCK_FD_CLOSED;
        block_fd = fd;
        block_context = "read_int: 对端已关闭(EOF)";
        stop_flag = 1;
        return 0;
    }
    if (n == -1) {
        if (errno == EBADF) {
            block_type = BLOCK_FD_CLOSED;
            block_fd = fd;
            block_context = "read_int: 文件描述符已关闭";
            stop_flag = 1;
            return 0;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK || timeout_flag) {
            block_type = BLOCK_READ_TIMEOUT;
            block_fd = fd;
            block_context = "read_int: 读阻塞超时(无数据)";
            stop_flag = 1;
            return 0;
        }
        perror("read");
        exit(EXIT_FAILURE);
    }
    if (n != (ssize_t)sizeof(*value)) {
        fprintf(stderr, "read_int: 读取字节不完整\n");
        exit(EXIT_FAILURE);
    }
    return 1;
}

static void child_loop(const char *name, int read_fd, int write_fd, int max_value,
                       volatile sig_atomic_t *turn_flag, pid_t parent_pid, int notify_sig) {
    (void)max_value;
    static char ctx_buf[64];
    snprintf(ctx_buf, sizeof(ctx_buf), "child_loop %s 等待信号", name);
    const char *ctx = ctx_buf;

    install_handler(SIGALRM, on_alarm);
    install_handler(SIGPIPE, on_sigpipe);
    start_timeout();

    while (!stop_flag && !timeout_flag) {
        reset_timeout();
        wait_for_flag(turn_flag, ctx);
        if (stop_flag || timeout_flag) {
            break;
        }
        *turn_flag = 0;

        int value;
        reset_timeout();
        if (!read_int(read_fd, &value)) {
            break;
        }

        value += 1;
        fprintf(stdout, "[%s] 接收并+1 -> %d\n", name, value);
        fflush(stdout);

        reset_timeout();
        write_int(write_fd, value);
        if (stop_flag || timeout_flag) {
            break;
        }

        reset_timeout();
        kill(parent_pid, notify_sig);
    }

    stop_timeout();
}

int main(void) {
    int max_value;
    fprintf(stdout, "请输入最大常量：");
    fflush(stdout);
    if (scanf("%d", &max_value) != 1) {
        fprintf(stderr, "输入无效，需要整数。\n");
        return EXIT_FAILURE;
    }
    global_max_value = max_value;

    int pipefd[2];
    if (pipe(pipefd) == -1) {
        perror("pipe");
        return EXIT_FAILURE;
    }

    install_handler(SIGUSR1, on_parent_from_c1);
    install_handler(SIGUSR2, on_parent_from_c2);
    install_handler(SIGTERM, on_stop);
    install_handler(SIGALRM, on_alarm);
    install_handler(SIGPIPE, on_sigpipe);

    pid_t child1 = fork();
    if (child1 < 0) {
        perror("fork child1");
        return EXIT_FAILURE;
    }

    if (child1 == 0) {
        install_handler(SIGUSR1, on_child1_turn);
        install_handler(SIGTERM, on_stop);
        kill(getppid(), SIGUSR1);
        child_loop("子进程 1", pipefd[0], pipefd[1], max_value, &child1_turn, getppid(), SIGUSR1);
        close(pipefd[0]);
        close(pipefd[1]);
        _exit(block_type != BLOCK_NONE ? EXIT_FAILURE : EXIT_SUCCESS);
    }
    global_child1 = child1;

    pid_t child2 = fork();
    if (child2 < 0) {
        perror("fork child2");
        kill(child1, SIGTERM);
        waitpid(child1, NULL, 0);
        return EXIT_FAILURE;
    }

    if (child2 == 0) {
        install_handler(SIGUSR2, on_child2_turn);
        install_handler(SIGTERM, on_stop);
        kill(getppid(), SIGUSR2);
        child_loop("子进程 2", pipefd[0], pipefd[1], max_value, &child2_turn, getppid(), SIGUSR2);
        close(pipefd[0]);
        close(pipefd[1]);
        _exit(block_type != BLOCK_NONE ? EXIT_FAILURE : EXIT_SUCCESS);
    }
    global_child2 = child2;

    start_timeout();

    reset_timeout();
    wait_for_flag(&parent_from_c1, "main: 等待子进程1就绪");
    if (stop_flag || timeout_flag) {
        goto handle_block;
    }
    parent_from_c1 = 0;

    reset_timeout();
    wait_for_flag(&parent_from_c2, "main: 等待子进程2就绪");
    if (stop_flag || timeout_flag) {
        goto handle_block;
    }
    parent_from_c2 = 0;

    int value = 0;
    fprintf(stdout, "[父进程] 初始值 0，向[子进程 1] 开球\n");
    fflush(stdout);

    reset_timeout();
    write_int(pipefd[1], value);
    if (stop_flag) {
        goto handle_block;
    }
    kill(child1, SIGUSR1);

    int expect_child = 1;
    int running = 1;
    while (running && !stop_flag && !timeout_flag) {
        global_expect_child = expect_child;

        reset_timeout();
        if (expect_child == 1) {
            wait_for_flag(&parent_from_c1, "main: 等待子进程1信号");
            parent_from_c1 = 0;
        } else {
            wait_for_flag(&parent_from_c2, "main: 等待子进程2信号");
            parent_from_c2 = 0;
        }

        if (stop_flag || timeout_flag) {
            goto handle_block;
        }

        reset_timeout();
        if (!read_int(pipefd[0], &value)) {
            goto handle_block;
        }
        global_last_value = value;

        if (value > max_value) {
            running = 0;
            break;
        }

        value += 1;
        fprintf(stdout, "[父进程] 接收并+1 -> %d\n", value);
        fflush(stdout);
        global_last_value = value;

        if (value > max_value) {
            running = 0;
            break;
        }

        reset_timeout();
        write_int(pipefd[1], value);
        if (stop_flag) {
            goto handle_block;
        }
        global_last_value = value;

        if (expect_child == 1) {
            kill(child2, SIGUSR2);
            expect_child = 2;
        } else {
            kill(child1, SIGUSR1);
            expect_child = 1;
        }
    }

handle_block:
    stop_timeout();

    if (block_type != BLOCK_NONE) {
        fprintf(stderr, "\n[警告] 检测到管道堵塞，正在清理子进程...\n");
        cleanup_children();
        print_reproduce_params();

        close(pipefd[0]);
        close(pipefd[1]);

        return EXIT_FAILURE;
    }

    kill(child1, SIGTERM);
    kill(child2, SIGTERM);

    close(pipefd[0]);
    close(pipefd[1]);

    waitpid(child1, NULL, 0);
    waitpid(child2, NULL, 0);

    fprintf(stdout, "数值已超过最大常量，游戏结束。\n");
    fflush(stdout);

    return EXIT_SUCCESS;
}
