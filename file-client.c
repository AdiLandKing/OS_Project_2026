/*
 * file-client.c  –  command-line client for file-server
 *
 * Usage:
 *   ./file-client <host> <port> ls
 *   ./file-client <host> <port> upload <local-path> [uploaded-name]
 *   ./file-client <host> <port> download <file-name> [local-path]
 *
 * See file-server.c for the binary protocol description.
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
#include <sys/socket.h>
#include <sys/stat.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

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

static const char *path_basename(const char *path)
{
    const char *p = strrchr(path, '/');
    return p ? p + 1 : path;
}

static int connect_server(const char *host, const char *port_str)
{
    struct addrinfo hints, *results;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    int r = getaddrinfo(host, port_str, &hints, &results);
    if (r != 0) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(r));
        return -1;
    }

    int fd = -1;
    for (struct addrinfo *p = results; p; p = p->ai_next) {
        fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0)
            continue;
        if (connect(fd, p->ai_addr, p->ai_addrlen) == 0)
            break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(results);

    if (fd < 0)
        fprintf(stderr, "connect: %s\n", strerror(errno));
    return fd;
}

static int read_status(int fd)
{
    uint8_t status;
    if (read_all(fd, &status, 1) < 0) {
        fprintf(stderr, "error: connection lost\n");
        return -1;
    }

    if (status == STATUS_ERR) {
        uint32_t len;
        if (read_u32(fd, &len) < 0)
            return -1;

        char *msg = malloc(len + 1);
        if (!msg)
            return -1;

        if (read_all(fd, msg, len) < 0) {
            free(msg);
            return -1;
        }

        msg[len] = '\0';
        fprintf(stderr, "error: %s\n", msg);
        free(msg);
        return -1;
    }

    return 0;
}

static int do_ls(int fd)
{
    uint8_t cmd = CMD_LS;
    if (write_all(fd, &cmd, 1) < 0) {
        fprintf(stderr, "write: %s\n", strerror(errno));
        return 1;
    }

    if (read_status(fd) < 0)
        return 1;

    uint32_t len;
    if (read_u32(fd, &len) < 0) {
        fprintf(stderr, "error: read error\n");
        return 1;
    }

    if (len == 0)
        return 0;

    char *buffer = malloc(len + 1);
    if (!buffer)
        return 1;

    if (read_all(fd, buffer, len) < 0) {
        free(buffer);
        fprintf(stderr, "error: read error\n");
        return 1;
    }

    buffer[len] = '\0';
    printf("%s", buffer);
    free(buffer);
    return 0;
}

static int do_upload(int fd, const char *local_path, const char *remote_name)
{
    if (!remote_name || remote_name[0] == '\0')
        remote_name = path_basename(local_path);

    int file_fd = open(local_path, O_RDONLY);
    if (file_fd < 0) {
        fprintf(stderr, "error: open %s: %s\n", local_path, strerror(errno));
        return 1;
    }

    struct stat st;
    if (fstat(file_fd, &st) < 0) {
        fprintf(stderr, "error: stat %s: %s\n", local_path, strerror(errno));
        close(file_fd);
        return 1;
    }

    uint64_t size = (uint64_t)st.st_size;

    uint8_t cmd = CMD_UPLOAD;
    uint32_t name_len = (uint32_t)strlen(remote_name);
    write_all(fd, &cmd, 1);
    write_u32(fd, name_len);
    write_all(fd, remote_name, name_len);
    write_u64(fd, size);

    char buffer[65536];
    ssize_t bytes_read;
    while ((bytes_read = read(file_fd, buffer, sizeof buffer)) > 0) {
        if (write_all(fd, buffer, (size_t)bytes_read) < 0) {
            fprintf(stderr, "error: write: %s\n", strerror(errno));
            close(file_fd);
            return 1;
        }
    }
    close(file_fd);

    if (read_status(fd) < 0)
        return 1;

    uint32_t ack_len;
    if (read_u32(fd, &ack_len) < 0)
        return 1;

    return 0;
}

static int do_download(int fd, const char *remote_name, const char *local_path)
{
    if (!local_path || local_path[0] == '\0')
        local_path = remote_name;

    uint8_t cmd = CMD_DOWNLOAD;
    uint32_t name_len = (uint32_t)strlen(remote_name);
    write_all(fd, &cmd, 1);
    write_u32(fd, name_len);
    write_all(fd, remote_name, name_len);

    if (read_status(fd) < 0)
        return 1;

    uint64_t size;
    if (read_u64(fd, &size) < 0) {
        fprintf(stderr, "error: read error\n");
        return 1;
    }

    int file_fd = open(local_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (file_fd < 0) {
        fprintf(stderr, "error: open %s: %s\n", local_path, strerror(errno));
        return 1;
    }

    char buffer[65536];
    uint64_t remaining = size;
    int error = 0;

    while (remaining > 0) {
        size_t chunk = remaining > sizeof buffer ? sizeof buffer : (size_t)remaining;
        if (read_all(fd, buffer, chunk) < 0) {
            fprintf(stderr, "error: connection lost\n");
            error = 1;
            break;
        }
        if (write_all(file_fd, buffer, chunk) < 0) {
            fprintf(stderr, "error: write %s: %s\n", local_path, strerror(errno));
            error = 1;
            break;
        }
        remaining -= chunk;
    }
    close(file_fd);

    if (error) {
        unlink(local_path);
        return 1;
    }

    return 0;
}

int main(int argc, char *argv[])
{
    if (argc < 4) {
        fprintf(stderr,
                "Usage: %s <host> <port> <ls|upload|download> [args...]\n",
                argv[0]);
        return 1;
    }

    signal(SIGPIPE, SIG_IGN);

    const char *host = argv[1];
    const char *port_str = argv[2];
    const char *cmd = argv[3];

    int port = atoi(port_str);
    if (port < 1 || port > 65535) {
        fprintf(stderr, "Invalid port: %s\n", port_str);
        return 1;
    }

    int fd = connect_server(host, port_str);
    if (fd < 0)
        return 1;

    int ret = 1;

    if (strcmp(cmd, "ls") == 0) {
        ret = do_ls(fd);
    } else if (strcmp(cmd, "upload") == 0) {
        if (argc < 5) {
            fprintf(stderr, "upload: missing <local-path>\n");
        } else {
            const char *local = argv[4];
            const char *remote = argc >= 6 ? argv[5] : NULL;
            ret = do_upload(fd, local, remote);
        }
    } else if (strcmp(cmd, "download") == 0) {
        if (argc < 5) {
            fprintf(stderr, "download: missing <file-name>\n");
        } else {
            const char *remote = argv[4];
            const char *local = argc >= 6 ? argv[5] : NULL;
            ret = do_download(fd, remote, local);
        }
    } else {
        fprintf(stderr, "unknown command: %s\n", cmd);
    }

    close(fd);
    return ret;
}
