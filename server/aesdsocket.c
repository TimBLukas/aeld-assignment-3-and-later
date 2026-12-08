#define _GNU_SOURCE

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/queue.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include "../aesd-char-driver/aesd_ioctl.h"
#include <sys/ioctl.h>

#define PORT        "9000"
#define BACKLOG     10
#define CHUNK_SIZE  1024

#ifndef USE_AESD_CHAR_DEVICE
    #define USE_AESD_CHAR_DEVICE 1
#endif

#if USE_AESD_CHAR_DEVICE
    #define DATA_FILE "/dev/aesdchar"
#else
    #define DATA_FILE "/var/tmp/aesdsocketdata"
#endif

static volatile sig_atomic_t g_exit_requested = 0;
static pthread_mutex_t g_file_mutex = PTHREAD_MUTEX_INITIALIZER;

static void signal_handler(int sig)
{
    (void)sig;
    g_exit_requested = 1;
}

struct client_thread {
    pthread_t                   tid;
    int                         client_fd;
    char                        ip[INET_ADDRSTRLEN];
    atomic_bool                 done;
    SLIST_ENTRY(client_thread)  entries;
};

SLIST_HEAD(thread_list, client_thread);

/* write() until everything is written (handles short writes / EINTR) */
static int write_all(int fd, const char *buf, size_t len)
{
    while (len > 0)
    {
        ssize_t n = write(fd, buf, len);
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
        {
            errno = EIO;
            return -1;
        }
        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/* send() all data, waiting for writability after a socket send timeout. */
static int send_all(int sock, const char *buf, size_t len)
{
    while (len > 0)
    {
        ssize_t n = send(sock, buf, len, MSG_NOSIGNAL);
        if (n < 0)
        {
            if (errno == EINTR)
                continue;

            if (errno == EAGAIN || errno == EWOULDBLOCK)
            {
                struct pollfd pfd;
                int pr;

                if (g_exit_requested)
                    return -1;

                pfd.fd = sock;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                pr = poll(&pfd, 1, 1000);
                if (pr < 0 && errno == EINTR)
                    continue;
                if (pr == 0)
                    continue;
                if (pr < 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
                    return -1;
                continue;
            }
            return -1;
        }

        if (n == 0)
        {
            errno = EPIPE;
            return -1;
        }

        buf += n;
        len -= (size_t)n;
    }
    return 0;
}

/* Append data to a growing heap buffer */
static int buf_append(char **buf, size_t *len, size_t *cap,
                      const char *data, size_t data_len)
{
    if (*len + data_len > *cap)
    {
        size_t new_cap = *cap ? *cap : CHUNK_SIZE;
        while (new_cap < *len + data_len)
            new_cap *= 2;
        char *tmp = realloc(*buf, new_cap);
        if (tmp == NULL)
            return -1;
        *buf = tmp;
        *cap = new_cap;
    }
    memcpy(*buf + *len, data, data_len);
    *len += data_len;
    return 0;
}

/* Process IOCSEEKTO command */
static int process_seekto(int client_fd, const char *packet)
{
	struct aesd_seekto seekto;
	char chunk[CHUNK_SIZE];
	int fd;
	int rc = -1;
	
	if (sscanf(packet, "AESDCHAR_IOCSEEKTO:%u,%u", &seekto.write_cmd, &seekto.write_cmd_offset) != 2) 
	{
		return -1;
	}
	
	fd = open(DATA_FILE, O_RDONLY);
	if (fd == -1) 
	{
		syslog(LOG_ERR, "Open %s: %s", DATA_FILE, strerror(errno));
		return -1;
	}
	
	if (ioctl(fd, AESDCHAR_IOCSEEKTO, &seekto) == -1) 
	{
		syslog(LOG_ERR, "ioctl failed: %s", strerror(errno));
		goto cleanup;
	}
	
	for (;;) 
	{
		ssize_t n = read(fd, chunk, sizeof(chunk));
		
		if (n < 0)
		{
			if(errno == EINTR)
				continue;
				
			syslog(LOG_ERR, "read failed: %s", strerror(errno));
			goto cleanup;
		}
		if (n == 0)
		{
			break;
		}
		
		if (send_all(client_fd, chunk, (size_t)n) == -1)
			goto cleanup;
	}
	rc = 0;
	
cleanup:
	close(fd);
	return rc;
}

/* Store one packet, then send the entire stored history back to the client */
static int process_packet(int client_fd, const char *packet, size_t len)
{
    char chunk[CHUNK_SIZE];
    char *history = NULL;
    size_t hlen = 0, hcap = 0;
    int fd;
    int rc = -1;

    pthread_mutex_lock(&g_file_mutex);

#if USE_AESD_CHAR_DEVICE
	if (strncmp(packet, "AESDCHAR_IOCSEEKTO:", 19) == 0)
	{
		rc = process_seekto(client_fd, packet);
		pthread_mutex_unlock(&g_file_mutex);
		return rc;
	}
	
    fd = open(DATA_FILE, O_RDWR);                   /* fresh fd => f_pos starts at 0 */
#else
    fd = open(DATA_FILE, O_RDWR | O_CREAT | O_APPEND, 0644);
#endif
    if (fd == -1)
    {
        syslog(LOG_ERR, "open %s: %s", DATA_FILE, strerror(errno));
        goto unlock;
    }

    if (write_all(fd, packet, len) == -1)
    {
        syslog(LOG_ERR, "write to %s failed: %s", DATA_FILE, strerror(errno));
        goto close_fd;
    }

    /* Rewind after writing so the response starts at the beginning. */
    if (lseek(fd, 0, SEEK_SET) == (off_t)-1)
    {
        syslog(LOG_ERR, "lseek on %s failed: %s", DATA_FILE, strerror(errno));
        goto close_fd;
    }

    for (;;)
    {
        ssize_t n = read(fd, chunk, sizeof(chunk));
        if (n < 0)
        {
            if (errno == EINTR)
                continue;
            syslog(LOG_ERR, "read from %s failed: %s", DATA_FILE, strerror(errno));
            goto close_fd;
        }
        if (n == 0)
            break;                                  /* end of history */
        if (buf_append(&history, &hlen, &hcap, chunk, (size_t)n) == -1)
            goto close_fd;
    }
    rc = 0;

close_fd:
    close(fd);
unlock:
    pthread_mutex_unlock(&g_file_mutex);

    if (rc == 0 && send_all(client_fd, history, hlen) == -1)
    {
        syslog(LOG_ERR, "sending data failed: %s", strerror(errno));
        rc = -1;
    }
    free(history);
    return rc;
}

/* Receive packets (newline terminated) from one client until it disconnects */
static int handle_client(int client_fd)
{
    char chunk[CHUNK_SIZE];
    char *packet = NULL;
    size_t len = 0, cap = 0;
    int ret = 0;

    while (!g_exit_requested)
    {
        ssize_t n = recv(client_fd, chunk, sizeof(chunk), 0);
        if (n == 0)
            break;                      /* client closed connection */
        if (n < 0)
        {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;               /* receive timeout: re-check the exit flag */
            syslog(LOG_ERR, "recv failed: %s", strerror(errno));
            ret = -1;
            break;
        }

        size_t start = 0;
        for (size_t i = 0; i < (size_t)n; i++)
        {
            if (chunk[i] != '\n')
                continue;

            /* complete packet = buffered part + chunk[start..i] */
            if (buf_append(&packet, &len, &cap, chunk + start, i + 1 - start) == -1)
            {
                syslog(LOG_ERR, "malloc failed, discarding packet");
                len = 0;
                start = i + 1;
                continue;
            }
            start = i + 1;

            if (process_packet(client_fd, packet, len) == -1)
            {
                ret = -1;
                goto out;
            }
            len = 0;
        }

        /* keep the incomplete tail for the next recv() */
        if (start < (size_t)n)
        {
            if (buf_append(&packet, &len, &cap, chunk + start, (size_t)n - start) == -1)
            {
                syslog(LOG_ERR, "malloc failed, discarding partial packet");
                len = 0;
            }
        }
    }

out:
    free(packet);
    return ret;
}

static void *client_thread_fn(void *arg)
{
    struct client_thread *t = arg;

    /* 1s timeouts so a blocked recv()/send() notices a shutdown request */
    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(t->client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(t->client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    syslog(LOG_INFO, "Accepted connection from %s", t->ip);
    handle_client(t->client_fd);
    close(t->client_fd);
    syslog(LOG_INFO, "Closed connection from %s", t->ip);

    atomic_store(&t->done, true);
    return NULL;
}

#if !USE_AESD_CHAR_DEVICE
static void *timestamp_thread(void *arg)
{
    (void)arg;

    while (!g_exit_requested)
    {
        for (int i = 0; i < 10 && !g_exit_requested; i++)
            sleep(1);                   /* 1s steps so shutdown is not delayed by 10s */

        if (g_exit_requested)
            break;

        time_t now = time(NULL);
        struct tm tm_now;
        char line[96];
        localtime_r(&now, &tm_now);
        size_t n = strftime(line, sizeof(line), "timestamp:%a, %d %b %Y %T %z\n", &tm_now);
        if (n == 0)
            continue;

        pthread_mutex_lock(&g_file_mutex);
        int fd = open(DATA_FILE, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (fd == -1)
            syslog(LOG_ERR, "open %s: %s", DATA_FILE, strerror(errno));
        else
        {
            if (write_all(fd, line, n) == -1)
                syslog(LOG_ERR, "write failed: %s", strerror(errno));
            close(fd);
        }
        pthread_mutex_unlock(&g_file_mutex);
    }
    return NULL;
}
#endif

/* Join finished threads (or all of them) and free their list entries */
static void reap_threads(struct thread_list *list, bool all)
{
    struct client_thread *t = SLIST_FIRST(list);

    while (t != NULL)
    {
        struct client_thread *next = SLIST_NEXT(t, entries);
        if (all || atomic_load(&t->done))
        {
            pthread_join(t->tid, NULL);
            SLIST_REMOVE(list, t, client_thread, entries);
            free(t);
        }
        t = next;
    }
}

static int daemonize(void)
{
    pid_t pId = fork();
    if (pId < 0)
        return -1;

    if (pId > 0)
        _exit(0);

    /* Child Process - Daemon */
    pid_t sId = setsid();
    if (sId == -1)
        return -1;

    if (chdir("/") == -1)
        return -1;

    int devnull = open("/dev/null", O_RDWR);
    if (devnull == -1)
        return -1;

    dup2(devnull, STDIN_FILENO);
    dup2(devnull, STDOUT_FILENO);
    dup2(devnull, STDERR_FILENO);
    if (devnull > STDERR_FILENO)
        close(devnull);

    return 0;
}

int main(int argc, char *argv[])
{
    int ret = 0;
    int server_fd = -1;

    int cli_opt;
    int daemon_mode = 0;

    while ((cli_opt = getopt(argc, argv, "d")) != -1)
    {
        if (cli_opt == 'd')
        {
            daemon_mode = 1;
        }
        else
        {
            fprintf(stderr, "Usage: %s [-d]\n", argv[0]);
            return -1;
        }
    }

    openlog("aesdsocket", LOG_PID, LOG_USER);

    /* Signals: no SA_RESTART so accept()/recv() return EINTR */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    if (sigaction(SIGINT, &sa, NULL) == -1 || sigaction(SIGTERM, &sa, NULL) == -1)
    {
        syslog(LOG_ERR, "sigaction failed: %s", strerror(errno));
        closelog();
        return -1;
    }

    /* Block the signals here; threads created later inherit this mask, so only
     * the main thread, inside ppoll(), ever takes them */
    sigset_t block_mask, orig_mask;
    sigemptyset(&block_mask);
    sigaddset(&block_mask, SIGINT);
    sigaddset(&block_mask, SIGTERM);

    if (pthread_sigmask(SIG_BLOCK, &block_mask, &orig_mask) != 0)
    {
        syslog(LOG_ERR, "pthread_sigmask failed");
        closelog();
        return -1;
    }

    struct addrinfo hints, *result = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags    = AI_PASSIVE;     /* bind to 0.0.0.0, not loopback */

    int rc = getaddrinfo(NULL, PORT, &hints, &result);
    if (rc != 0)
    {
        syslog(LOG_ERR, "getaddrinfo: %s", gai_strerror(rc));
        closelog();
        return -1;
    }

    server_fd = socket(result->ai_family, result->ai_socktype, result->ai_protocol);
    if (server_fd == -1)
    {
        syslog(LOG_ERR, "socket: %s", strerror(errno));
        freeaddrinfo(result);
        closelog();
        return -1;
    }

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    if (bind(server_fd, result->ai_addr, result->ai_addrlen) == -1)
    {
        syslog(LOG_ERR, "bind: %s", strerror(errno));
        freeaddrinfo(result);
        close(server_fd);
        closelog();
        return -1;
    }
    freeaddrinfo(result);

    if (listen(server_fd, BACKLOG) == -1)
    {
        syslog(LOG_ERR, "listen: %s", strerror(errno));
        close(server_fd);
        closelog();
        return -1;
    }

    /* AFTER bind and listen, so moving to the background is safe */
    if (daemon_mode && daemonize() == -1)
    {
        syslog(LOG_ERR, "failed to daemonize");
        close(server_fd);
        closelog();
        return -1;
    }

#if !USE_AESD_CHAR_DEVICE
    pthread_t timer_tid;
    if (pthread_create(&timer_tid, NULL, timestamp_thread, NULL) != 0)
    {
        syslog(LOG_ERR, "failed to start timestamp thread");
        close(server_fd);
        unlink(DATA_FILE);
        closelog();
        return -1;
    }
#endif

    struct thread_list threads = SLIST_HEAD_INITIALIZER(threads);
    struct pollfd pfd = { .fd = server_fd, .events = POLLIN };
    const struct timespec timeout = { .tv_sec = 1, .tv_nsec = 0 };

    while (!g_exit_requested)
    {
        /* ppoll atomically unblocks SIGINT/SIGTERM while waiting: no lost-signal race */
        int pr = ppoll(&pfd, 1, &timeout, &orig_mask);
        reap_threads(&threads, false);

        if (pr == 0)
            continue;
        if (pr == -1)
        {
            if (errno == EINTR)
                continue;
            syslog(LOG_ERR, "ppoll: %s", strerror(errno));
            ret = -1;
            break;
        }

        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int client_fd = accept(server_fd, (struct sockaddr *)&peer, &peer_len);
        if (client_fd == -1)
        {
            if (errno == EINTR || errno == ECONNABORTED)
                continue;
            syslog(LOG_ERR, "accept: %s", strerror(errno));
            ret = -1;
            break;
        }

        struct client_thread *t = calloc(1, sizeof(*t));
        if (t == NULL)
        {
            syslog(LOG_ERR, "calloc failed, dropping connection");
            close(client_fd);
            continue;
        }
        t->client_fd = client_fd;
        inet_ntop(AF_INET, &peer.sin_addr, t->ip, sizeof(t->ip));
        atomic_init(&t->done, false);

        if (pthread_create(&t->tid, NULL, client_thread_fn, t) != 0)
        {
            syslog(LOG_ERR, "pthread_create failed");
            close(client_fd);
            free(t);
            continue;
        }
        SLIST_INSERT_HEAD(&threads, t, entries);
    }

    if (g_exit_requested)
        syslog(LOG_INFO, "Caught signal, exiting");
    g_exit_requested = 1;               /* also covers the error-exit path */

    reap_threads(&threads, true);       /* join every client thread */
#if !USE_AESD_CHAR_DEVICE
    pthread_join(timer_tid, NULL);
#endif

    close(server_fd);
#if !USE_AESD_CHAR_DEVICE
    unlink(DATA_FILE);                  /* never remove /dev/aesdchar */
#endif
    closelog();

    return ret;
}
