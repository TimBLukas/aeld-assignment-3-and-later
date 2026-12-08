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


