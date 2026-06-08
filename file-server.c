/*
 * file-server.c  –  simple file-serving TCP server
 *
 * Protocol (binary, big-endian):
 *
 *   Client → Server request:
 *     1 byte  cmd          (1=LS, 2=UPLOAD, 3=DOWNLOAD)
 *     -- for UPLOAD / DOWNLOAD only --
 *     4 bytes name_len     (uint32, big-endian)
 *     name_len bytes name
 *     -- for UPLOAD only --
 *     8 bytes file_size    (uint64, big-endian)
 *     file_size bytes data
 *
 *   Server → Client response:
 *     1 byte  status       (0=OK, 1=ERR)
 *     -- on ERR --
 *     4 bytes msg_len  +  msg_len bytes error string
 *     -- on OK for LS --
 *     4 bytes data_len +  data_len bytes  (newline-separated filenames)
 *     -- on OK for UPLOAD --
 *     4 bytes 0            (zero-length ack)
 *     -- on OK for DOWNLOAD --
 *     8 bytes file_size +  file_size bytes data
 */

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define CMD_LS       1
#define CMD_UPLOAD   2
#define CMD_DOWNLOAD 3

#define STATUS_OK    0
#define STATUS_ERR   1

static int read_all(int fd, void *buf, size_t n)
{
    size_t done = 0;
    while (done < n) {
        ssize_t r = read(fd, (char *)buf + done, n - done);
        if (r <= 0) return -1;
        done += (size_t)r;
    }
    return 0;
}

static int write_all(int fd, const void *buf, size_t n)
{
    size_t done = 0;
    while (done < n) {
        ssize_t w = write(fd, (const char *)buf + done, n - done);
        if (w <= 0) return -1;
        done += (size_t)w;
    }
    return 0;
}

static int write_u32(int fd, uint32_t v)
{
    uint32_t network_v = htonl(v);
    return write_all(fd, &network_v, 4);
}

static int read_u32(int fd, uint32_t *out)
{
    uint32_t v;
    if (read_all(fd, &v, 4) < 0) return -1;
    *out = ntohl(v);
    return 0;
}

static int write_u64(int fd, uint64_t v)
{
    uint32_t hi = htonl((uint32_t)(v >> 32));
    uint32_t lo = htonl((uint32_t)(v & 0xFFFFFFFFU));
    if (write_all(fd, &hi, 4) < 0) return -1;
    return write_all(fd, &lo, 4);
}

static int read_u64(int fd, uint64_t *out)
{
    uint32_t hi, lo;
    if (read_all(fd, &hi, 4) < 0) return -1;
    if (read_all(fd, &lo, 4) < 0) return -1;
    *out = ((uint64_t)ntohl(hi) << 32) | (uint64_t)ntohl(lo);
    return 0;
}

static void send_error(int fd, const char *msg)
{
    uint8_t status = STATUS_ERR;
    write_all(fd, &status, 1);
    uint32_t len = (uint32_t)strlen(msg);
    write_u32(fd, len);
    write_all(fd, msg, len);
}

static void send_ok_buf(int fd, const void *data, uint32_t len)
{
    uint8_t status = STATUS_OK;
    write_all(fd, &status, 1);
    write_u32(fd, len);
    if (len && data) write_all(fd, data, len);
}

static void cmd_ls(int fd)
{
    DIR *dir = opendir(".");
    if (!dir) {
        send_error(fd, strerror(errno));
        return;
    }

    size_t capacity = 4096, length = 0;
    char *buffer = malloc(capacity);
    if (!buffer) {
        closedir(dir);
        send_error(fd, "out of memory");
        return;
    }

    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        struct stat st;
        if (stat(entry->d_name, &st) != 0 || !S_ISREG(st.st_mode))
            continue;

        size_t name_len = strlen(entry->d_name);
        if (length + name_len + 2 >= capacity) {
            capacity = capacity * 2 + name_len + 2;
            char *new_buf = realloc(buffer, capacity);
            if (!new_buf) {
                free(buffer);
                closedir(dir);
                send_error(fd, "out of memory");
                return;
            }
            buffer = new_buf;
        }

        memcpy(buffer + length, entry->d_name, name_len);
        length += name_len;
        buffer[length++] = '\n';
    }
    closedir(dir);

    send_ok_buf(fd, buffer, (uint32_t)length);
    free(buffer);
}

static void cmd_download(int fd, const char *name)
{
    if (strchr(name, '/') || strstr(name, "..")) {
        send_error(fd, "invalid filename");
        return;
    }

    int file_fd = open(name, O_RDONLY);
    if (file_fd < 0) {
        send_error(fd, strerror(errno));
        return;
    }

    struct stat st;
    if (fstat(file_fd, &st) < 0) {
        close(file_fd);
        send_error(fd, strerror(errno));
        return;
    }

    uint64_t size = (uint64_t)st.st_size;
    uint8_t status = STATUS_OK;
    write_all(fd, &status, 1);
    write_u64(fd, size);

    char buffer[65536];
    ssize_t bytes_read;
    while ((bytes_read = read(file_fd, buffer, sizeof buffer)) > 0) {
        if (write_all(fd, buffer, (size_t)bytes_read) < 0)
            break;
    }
    close(file_fd);
}

static void drain_bytes(int fd, uint64_t n)
{
    char buffer[65536];
    while (n > 0) {
        size_t chunk = n > sizeof buffer ? sizeof buffer : (size_t)n;
        if (read_all(fd, buffer, chunk) < 0)
            break;
        n -= chunk;
    }
}

static void cmd_upload(int fd, const char *name, uint64_t size)
{
    if (strchr(name, '/') || strstr(name, "..")) {
        send_error(fd, "invalid filename");
        drain_bytes(fd, size);
        return;
    }

    int file_fd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file_fd < 0) {
        send_error(fd, strerror(errno));
        drain_bytes(fd, size);
        return;
    }

    char buffer[65536];
    uint64_t remaining = size;
    int error = 0;

    while (remaining > 0) {
        size_t chunk = remaining > sizeof buffer ? sizeof buffer : (size_t)remaining;
        if (read_all(fd, buffer, chunk) < 0) {
            error = 1;
            break;
        }
        if (write_all(file_fd, buffer, chunk) < 0) {
            error = 1;
            break;
        }
        remaining -= chunk;
    }
    close(file_fd);

    if (error)
        send_error(fd, "I/O error during upload");
    else
        send_ok_buf(fd, NULL, 0);
}

static void handle_client(int fd)
{
    uint8_t cmd;
    if (read_all(fd, &cmd, 1) < 0)
        return;

    if (cmd == CMD_LS) {
        cmd_ls(fd);
        return;
    }

    uint32_t name_len;
    if (read_u32(fd, &name_len) < 0)
        return;
    if (name_len == 0 || name_len > 4096) {
        send_error(fd, "bad filename length");
        return;
    }

    char *name = malloc(name_len + 1);
    if (!name) {
        send_error(fd, "out of memory");
        return;
    }

    if (read_all(fd, name, name_len) < 0) {
        free(name);
        return;
    }
    name[name_len] = '\0';

    if (cmd == CMD_DOWNLOAD) {
        cmd_download(fd, name);
    } else if (cmd == CMD_UPLOAD) {
        uint64_t size;
        if (read_u64(fd, &size) < 0) {
            free(name);
            return;
        }
        cmd_upload(fd, name, size);
    } else {
        send_error(fd, "unknown command");
    }
    free(name);
}

static void reap_children(int sig)
{
    (void)sig;
    int saved = errno;
    while (waitpid(-1, NULL, WNOHANG) > 0);
    errno = saved;
}

int main(int argc, char *argv[])
{
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <port>\n", argv[0]);
        return 1;
    }

    int port = atoi(argv[1]);
    if (port < 1 || port > 65535) {
        fprintf(stderr, "Invalid port: %s\n", argv[1]);
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);

    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) {
        fprintf(stderr, "socket: %s\n", strerror(errno));
        return 1;
    }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof opt);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)port);

    if (bind(server_fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
        fprintf(stderr, "bind: %s\n", strerror(errno));
        return 1;
    }

    if (listen(server_fd, 128) < 0) {
        fprintf(stderr, "listen: %s\n", strerror(errno));
        return 1;
    }

    printf("Listening on %d...\n", port);
    fflush(stdout);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = reap_children;
    sa.sa_flags = SA_RESTART | SA_NOCLDSTOP;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGCHLD, &sa, NULL);

    for (;;) {
        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof client_addr;
        int client_fd = accept(server_fd, (struct sockaddr *)&client_addr, &addr_len);

        if (client_fd < 0) {
            if (errno == EINTR)
                continue;
            perror("accept");
            continue;
        }

        pid_t pid = fork();
        if (pid < 0) {
            perror("fork");
            close(client_fd);
        } else if (pid == 0) {
            close(server_fd);
            handle_client(client_fd);
            close(client_fd);
            _exit(0);
        } else {
            close(client_fd);
        }
    }
}
