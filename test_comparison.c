// Compile: gcc -Wall -Wextra test_comparison.c -luring -lpthread -o test_comparison

#include <errno.h>
#include <fcntl.h>
#include <liburing.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef SPLICE_F_NONBLOCK
#define SPLICE_F_NONBLOCK 0x02
#endif

typedef struct {
    const char *name;
    int use_sqpoll;
    unsigned int sq_thread_idle_ms;
} test_config_t;

long get_time_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

void *run_splice_test(void *arg) {
    test_config_t *config = (test_config_t *)arg;
    struct io_uring ring;
    int ret;

    if (config->use_sqpoll) {
        struct io_uring_params params;
        memset(&params, 0, sizeof(params));
        params.flags = IORING_SETUP_SQPOLL;
        params.sq_thread_idle = config->sq_thread_idle_ms;

        ret = io_uring_queue_init_params(4, &ring, &params);
    } else {
        ret = io_uring_queue_init(4, &ring, 0);
    }

    if (ret < 0) {
        fprintf(stderr, "io_uring_queue_init failed: %d\n", ret);
        return NULL;
    }

    int fd_src = open("/tmp/test_cmp_src", O_RDWR | O_CREAT | O_TRUNC, 0644);
    int fd_dst = open("/tmp/test_cmp_dst", O_RDWR | O_CREAT | O_TRUNC, 0644);

    if (fd_src < 0 || fd_dst < 0) {
        perror("open");
        if (fd_src >= 0) close(fd_src);
        if (fd_dst >= 0) close(fd_dst);
        io_uring_queue_exit(&ring);
        return NULL;
    }

    const char data[20] = "12345678901234567890";
    if (write(fd_src, data, 20) != 20) {
        perror("write");
        close(fd_src);
        close(fd_dst);
        io_uring_queue_exit(&ring);
        return NULL;
    }
    lseek(fd_src, 0, SEEK_SET);

    int pipe_fds[2];
    if (pipe(pipe_fds) < 0) {
        perror("pipe");
        close(fd_src);
        close(fd_dst);
        io_uring_queue_exit(&ring);
        return NULL;
    }

    int flags = fcntl(pipe_fds[0], F_GETFL, 0);
    fcntl(pipe_fds[0], F_SETFL, flags | O_NONBLOCK);
    flags = fcntl(pipe_fds[1], F_GETFL, 0);
    fcntl(pipe_fds[1], F_SETFL, flags | O_NONBLOCK);

    struct io_uring_sqe *sqe;

    sqe = io_uring_get_sqe(&ring);
    io_uring_prep_splice(sqe, fd_src, 0, pipe_fds[1], -1, 20, SPLICE_F_NONBLOCK);
    sqe->user_data = 1;
    sqe->flags |= IOSQE_IO_LINK;

    sqe = io_uring_get_sqe(&ring);
    io_uring_prep_splice(sqe, pipe_fds[0], -1, fd_dst, 0, 20, SPLICE_F_NONBLOCK);
    sqe->user_data = 2;

    ret = io_uring_submit(&ring);
    if (ret < 0) {
        fprintf(stderr, "io_uring_submit failed: %d\n", ret);
        goto cleanup;
    }

    struct io_uring_cqe *cqe;
    for (int i = 0; i < 2; i++) {
        ret = io_uring_wait_cqe(&ring, &cqe);
        if (ret < 0) {
            fprintf(stderr, "io_uring_wait_cqe failed: %d\n", ret);
            break;
        }

        if (cqe->res < 0) {
            fprintf(stderr, "  CQE %llu failed: %s\n",
                    (unsigned long long)cqe->user_data,
                    strerror(-cqe->res));
        }

        io_uring_cqe_seen(&ring, cqe);
    }

cleanup:
    close(pipe_fds[0]);
    close(pipe_fds[1]);
    close(fd_src);
    close(fd_dst);
    io_uring_queue_exit(&ring);
    unlink("/tmp/test_cmp_src");
    unlink("/tmp/test_cmp_dst");

    return NULL;
}

void run_test(test_config_t *config) {
    pthread_t thread;
    long start, end;

    printf("\n-.- %s -.-\n", config->name);
    if (config->use_sqpoll) {
        printf("Config: SQPOLL enabled, sq_thread_idle=%u ms\n", config->sq_thread_idle_ms);
    } else {
        printf("Config: No SQPOLL (default mode, uses io-wq)\n");
    }

    start = get_time_ns();
    pthread_create(&thread, NULL, run_splice_test, config);
    pthread_join(thread, NULL);
    end = get_time_ns();

    double elapsed_ms = (end - start) / 1000000.0;
    printf("Total time: %.3f ms", elapsed_ms);
}

int main() {
    test_config_t tests[] = {
        {
            .name = "No SQPOLL (baseline)",
            .use_sqpoll = 0,
            .sq_thread_idle_ms = 0
        },
        {
            .name = "SQPOLL with 1000ms (1 sec) idle",
            .use_sqpoll = 1,
            .sq_thread_idle_ms = 1000
        },
        {
            .name = "SQPOLL with 5000ms (5 sec) idle",
            .use_sqpoll = 1,
            .sq_thread_idle_ms = 5000
        }
    };

    int num_tests = sizeof(tests) / sizeof(tests[0]);

    for (int i = 0; i < num_tests; i++) {
        run_test(&tests[i]);

        usleep(100000);
    }

    return 0;
}
