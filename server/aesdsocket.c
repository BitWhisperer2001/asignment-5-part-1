/*
 * aesdsocket - TCP server on port 9000
 *
 * - Accepts connections in a loop until SIGINT/SIGTERM.
 * - Each newline-terminated packet is appended to /var/tmp/aesdsocketdata,
 *   then the full file content is sent back to the client.
 * - Optional -d argument runs the program as a daemon (fork after listen()).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <syslog.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

#define PORT           "9000"
#define BACKLOG        10
#define DATA_FILE      "/var/tmp/aesdsocketdata"
#define RECV_BUF_SIZE  1024

static volatile sig_atomic_t exit_requested = 0;

/* The handler only sets a flag; all cleanup is done by main(). */
static void signal_handler(int signo)
{
    (void)signo;
    exit_requested = 1;
}

static int setup_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;   /* no SA_RESTART: accept()/recv() must return EINTR */

    if (sigaction(SIGINT, &sa, NULL) == -1 || sigaction(SIGTERM, &sa, NULL) == -1) {
        syslog(LOG_ERR, "sigaction failed: %s", strerror(errno));
        return -1;
    }
    return 0;
}

/* Append n bytes to a dynamic buffer. Returns -1 if allocation fails
 * (*buf is left untouched, the caller must free it). */
static int buffer_append(char **buf, size_t *len, const char *data, size_t n)
{
    char *tmp = realloc(*buf, *len + n);
    if (tmp == NULL) {
        return -1;
    }
    memcpy(tmp + *len, data, n);
    *buf = tmp;
    *len += n;
    return 0;
}

/* Append one packet to DATA_FILE, creating the file if needed. */
static int append_to_file(const char *data, size_t len)
{
    int fd = open(DATA_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd == -1) {
        syslog(LOG_ERR, "open %s failed: %s", DATA_FILE, strerror(errno));
        return -1;
    }

    size_t written = 0;
    while (written < len) {
        ssize_t n = write(fd, data + written, len - written);
        if (n == -1) {
            if (errno == EINTR) {
                continue;
            }
            syslog(LOG_ERR, "write failed: %s", strerror(errno));
            close(fd);
            return -1;
        }
        written += (size_t)n;
    }

    close(fd);
    return 0;
}

/* Send the whole content of DATA_FILE to the client, chunk by chunk,
 * so memory usage stays constant regardless of file size. */
static int send_file_to_client(int clientfd)
{
    int fd = open(DATA_FILE, O_RDONLY);
    if (fd == -1) {
        syslog(LOG_ERR, "open %s for read failed: %s", DATA_FILE, strerror(errno));
        return -1;
    }

    char buf[RECV_BUF_SIZE];
    ssize_t nread;

    while ((nread = read(fd, buf, sizeof(buf))) != 0) {
        if (nread == -1) {
            if (errno == EINTR) {
                continue;
            }
            syslog(LOG_ERR, "read failed: %s", strerror(errno));
            close(fd);
            return -1;
        }

        size_t sent = 0;
        while (sent < (size_t)nread) {
            ssize_t n = send(clientfd, buf + sent, (size_t)nread - sent, MSG_NOSIGNAL);
            if (n == -1) {
                if (errno == EINTR) {
                    continue;
                }
                syslog(LOG_ERR, "send failed: %s", strerror(errno));
                close(fd);
                return -1;
            }
            sent += (size_t)n;
        }
    }

    close(fd);
    return 0;
}

/* Receive data until the client disconnects (or a signal arrives).
 * Returns 0 on normal end, -1 on error. */
static int receive_packets(int clientfd)
{
    char recv_buf[RECV_BUF_SIZE];
    char *packet = NULL;        /* packet being assembled */
    size_t packet_len = 0;
    bool discarding = false;    /* skipping an over-long packet (malloc failed) */
    int ret = 0;
    ssize_t n;

    while ((n = recv(clientfd, recv_buf, sizeof(recv_buf), 0)) != 0) {
        if (n == -1) {
            if (errno == EINTR) {
                if (exit_requested) {
                    break;
                }
                continue;
            }
            syslog(LOG_ERR, "recv failed: %s", strerror(errno));
            ret = -1;
            break;
        }

        size_t start = 0;
        for (size_t i = 0; i < (size_t)n; i++) {
            if (recv_buf[i] != '\n') {
                continue;
            }

            /* Complete packet: bytes [start, i], including the '\n' */
            size_t chunk = i - start + 1;
            if (!discarding) {
                if (buffer_append(&packet, &packet_len, recv_buf + start, chunk) == -1) {
                    syslog(LOG_ERR, "malloc failed, discarding packet");
                } else if (append_to_file(packet, packet_len) == -1) {
                    ret = -1;
                    goto out;
                } else if (send_file_to_client(clientfd) == -1) {
                    ret = -1;
                    goto out;
                }
            }

            free(packet);
            packet = NULL;
            packet_len = 0;
            discarding = false;
            start = i + 1;
        }

        /* Leftover bytes without '\n': keep them for the next recv() */
        if (start < (size_t)n && !discarding) {
            if (buffer_append(&packet, &packet_len, recv_buf + start, (size_t)n - start) == -1) {
                syslog(LOG_ERR, "malloc failed, discarding packet");
                free(packet);
                packet = NULL;
                packet_len = 0;
                discarding = true;   /* drop everything up to the next '\n' */
            }
        }
    }

out:
    free(packet);
    return ret;
}

/* Turn the process into a daemon. The parent exits with status 0,
 * the child returns 0. Returns -1 on error (in the child). */
static int daemonize(void)
{
    pid_t pid = fork();
    if (pid == -1) {
        syslog(LOG_ERR, "fork failed: %s", strerror(errno));
        return -1;
    }
    if (pid > 0) {
        exit(0);
    }

    if (setsid() == -1) {
        syslog(LOG_ERR, "setsid failed: %s", strerror(errno));
        return -1;
    }

    if (chdir("/") == -1) {
        syslog(LOG_ERR, "chdir failed: %s", strerror(errno));
        return -1;
    }

    int devnull = open("/dev/null", O_RDWR);
    if (devnull == -1) {
        syslog(LOG_ERR, "open /dev/null failed: %s", strerror(errno));
        return -1;
    }
    if (dup2(devnull, STDIN_FILENO) == -1 ||
        dup2(devnull, STDOUT_FILENO) == -1 ||
        dup2(devnull, STDERR_FILENO) == -1) {
        syslog(LOG_ERR, "dup2 failed: %s", strerror(errno));
        close(devnull);
        return -1;
    }
    if (devnull > STDERR_FILENO) {
        close(devnull);
    }

    return 0;
}

int main(int argc, char *argv[])
{
    bool daemon_mode = false;
    int opt;

    while ((opt = getopt(argc, argv, "d")) != -1) {
        switch (opt) {
        case 'd':
            daemon_mode = true;
            break;
        default:
            fprintf(stderr, "Usage: %s [-d]\n", argv[0]);
            return -1;
        }
    }

    openlog("aesdsocket", LOG_PID, LOG_USER);

    struct addrinfo hints;
    struct addrinfo *res = NULL;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;      /* IPv4 */
    hints.ai_socktype = SOCK_STREAM;  /* TCP */
    hints.ai_flags    = AI_PASSIVE;   /* bind to all local addresses */

    int rc = getaddrinfo(NULL, PORT, &hints, &res);
    if (rc != 0) {
        syslog(LOG_ERR, "getaddrinfo failed: %s", gai_strerror(rc));
        closelog();
        return -1;
    }

    int sockfd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (sockfd == -1) {
        syslog(LOG_ERR, "socket failed: %s", strerror(errno));
        freeaddrinfo(res);
        closelog();
        return -1;
    }

    int optval = 1;
    if (setsockopt(sockfd, SOL_SOCKET, SO_REUSEADDR, &optval, sizeof(optval)) == -1) {
        syslog(LOG_ERR, "setsockopt failed: %s", strerror(errno));
        close(sockfd);
        freeaddrinfo(res);
        closelog();
        return -1;
    }

    if (bind(sockfd, res->ai_addr, res->ai_addrlen) == -1) {
        syslog(LOG_ERR, "bind failed: %s", strerror(errno));
        close(sockfd);
        freeaddrinfo(res);
        closelog();
        return -1;
    }

    freeaddrinfo(res);

    if (listen(sockfd, BACKLOG) == -1) {
        syslog(LOG_ERR, "listen failed: %s", strerror(errno));
        close(sockfd);
        closelog();
        return -1;
    }

    /* Fork only after bind() and listen() succeeded, so the parent's exit
     * guarantees the port is already accepting connections. */
    if (daemon_mode) {
        if (daemonize() == -1) {
            close(sockfd);
            closelog();
            return -1;
        }
    }

    if (setup_signals() == -1) {
        close(sockfd);
        closelog();
        return -1;
    }

    int ret = 0;

    while (!exit_requested) {
        struct sockaddr_in client_addr;
        socklen_t client_len = sizeof(client_addr);

        int clientfd = accept(sockfd, (struct sockaddr *)&client_addr, &client_len);
        if (clientfd == -1) {
            if (errno == EINTR) {
                continue;   /* the while condition checks exit_requested */
            }
            syslog(LOG_ERR, "accept failed: %s", strerror(errno));
            ret = -1;
            break;
        }

        char client_ip[INET_ADDRSTRLEN];
        if (inet_ntop(AF_INET, &client_addr.sin_addr, client_ip, sizeof(client_ip)) == NULL) {
            syslog(LOG_ERR, "inet_ntop failed: %s", strerror(errno));
            close(clientfd);
            ret = -1;
            break;
        }

        syslog(LOG_INFO, "Accepted connection from %s", client_ip);

        /* An error with one client must not stop the server */
        receive_packets(clientfd);

        close(clientfd);
        syslog(LOG_INFO, "Closed connection from %s", client_ip);
    }

    if (exit_requested) {
        syslog(LOG_INFO, "Caught signal, exiting");
    }

    if (unlink(DATA_FILE) == -1 && errno != ENOENT) {
        syslog(LOG_ERR, "unlink %s failed: %s", DATA_FILE, strerror(errno));
    }

    close(sockfd);
    closelog();
    return ret;
}







