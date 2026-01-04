// Compile: gcc -Wall -Wextra main.c -luring -lpthread -o main

#include <errno.h>
#include <fcntl.h>
#include <liburing.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#ifndef SPLICE_F_NONBLOCK
#define SPLICE_F_NONBLOCK 0x02
#endif

const size_t buf_len = 20;

void *test(void *arg) {
    (void)arg;
    struct io_uring ring;
    struct io_uring_params params;
    memset(&params, 0, sizeof(params));
    params.flags = IORING_SETUP_SQPOLL;
    params.sq_thread_idle = 1000;

    int ret = io_uring_queue_init_params(4, &ring, &params);
    if (ret < 0) {
        fprintf(stderr, "io_uring_queue_init failed: %d\n", ret);
        return NULL;
    }

    int fd_src =
        open("/tmp/test_io_uring_splice_src", O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd_src < 0) {
        perror("open src");
        io_uring_queue_exit(&ring);
        return NULL;
    }

    int fd_dst = open("/tmp/test_io_uring_splice_dest",
                      O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd_dst < 0) {
        perror("open dst");
        close(fd_src);
        io_uring_queue_exit(&ring);
        return NULL;
    }

    uint8_t buffer_write[buf_len];
    memset(buffer_write, 97, buf_len);
    uint8_t buffer_read[buf_len];
    memset(buffer_read, 98, buf_len);
    uint8_t verify_buffer[buf_len];
    memset(verify_buffer, 0, buf_len);

    if (write(fd_src, buffer_write, buf_len) != (ssize_t)buf_len) {
        perror("write");
        close(fd_src);
        close(fd_dst);
        io_uring_queue_exit(&ring);
        return NULL;
    }
    lseek(fd_src, 0, SEEK_SET);

    int pipe_fds[2] = {-1, -1};
    if (pipe(pipe_fds) < 0) {
        perror("pipe");
        goto cleanup;
    }

    struct io_uring_sqe *sqe = NULL;

    int flags = fcntl(pipe_fds[0], F_GETFL, 0);
    fcntl(pipe_fds[0], F_SETFL, flags | O_NONBLOCK);
    flags = fcntl(pipe_fds[1], F_GETFL, 0);
    fcntl(pipe_fds[1], F_SETFL, flags | O_NONBLOCK);

    sqe = io_uring_get_sqe(&ring);
    io_uring_prep_splice(sqe, fd_src, 0, pipe_fds[1], -1, 20, SPLICE_F_NONBLOCK);
    sqe->user_data = 1;
    sqe->flags |= IOSQE_IO_LINK;

    sqe = io_uring_get_sqe(&ring);
    io_uring_prep_splice(sqe, pipe_fds[0], -1, fd_dst, 10, 20, SPLICE_F_NONBLOCK);
    sqe->user_data = 2;

    ret = io_uring_submit(&ring);
    if (ret < 0) {
        goto cleanup;
    }

    struct io_uring_cqe *cqe;

    for (int i = 0; i < 2; i++) {
        ret = io_uring_wait_cqe(&ring, &cqe);
        if (ret < 0) {
            goto cleanup;
        }

        printf("CQE #%d: user_data=%llu, res=%d, flags=0x%x",
               i+1, (unsigned long long)cqe->user_data, cqe->res, cqe->flags);

        if (cqe->res < 0) {
            printf(" (ERROR: %s)\n", strerror(-cqe->res));
            io_uring_cqe_seen(&ring, cqe);
            goto cleanup;
        } else if (cqe->res != 20) {
            printf(" (WARNING: expected 20 bytes, got %d)\n", cqe->res);
        } else {
            printf(" (OK)\n");
        }

        io_uring_cqe_seen(&ring, cqe);
    }

    memset(verify_buffer, 0, buf_len);
    lseek(fd_dst, 10, SEEK_SET);
    ssize_t bytes_read = read(fd_dst, verify_buffer, buf_len);

    if (bytes_read != (ssize_t)buf_len) {
        fprintf(stderr, "Verification read failed: got %zd bytes, expected %zu\n",
                bytes_read, buf_len);
        goto cleanup;
    }

    int valid = 1;
    for (size_t i = 0; i < buf_len; i++) {
        if (verify_buffer[i] != 97) {
            fprintf(stderr, "Verification failed at byte %zu: expected 97, got %u\n",
                    i, verify_buffer[i]);
            valid = 0;
            break;
        }
    }

    if (valid) {
        printf("Test passed! Data verified correctly.\n");
    } else {
        fprintf(stderr, "Test FAILED: Data verification error\n");
    }

cleanup:
    if (pipe_fds[0] >= 0) close(pipe_fds[0]);
    if (pipe_fds[1] >= 0) close(pipe_fds[1]);
    if (fd_src >= 0) close(fd_src);
    if (fd_dst >= 0) close(fd_dst);
    io_uring_queue_exit(&ring);
    unlink("/tmp/test_io_uring_splice_src");
    unlink("/tmp/test_io_uring_splice_dest");

    return NULL;
}

long get_time_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

int main() {
    pthread_t thread;
    long start, end;

    printf("\n=== Main Thread ===\n");
    start = get_time_ns();
    test(NULL);
    end = get_time_ns();
    printf("Main thread test took: %.3f ms\n\n", (end - start) / 1000000.0);

    printf("=== Spawned Thread ===\n");
    start = get_time_ns();
    pthread_create(&thread, NULL, test, NULL);
    pthread_join(thread, NULL);
    end = get_time_ns();
    printf("Spawned thread test took: %.3f ms\n\n", (end - start) / 1000000.0);

    return 0;
}
