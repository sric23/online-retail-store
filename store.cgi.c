#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>

#define REQ_FIFO "/tmp/retail_req.fifo"
#define MAX_BUF 16384

int main(void) {
    printf("Content-Type: text/plain\r\n\r\n");

    char *len_str = getenv("CONTENT_LENGTH");
    int len = len_str ? atoi(len_str) : 0;
    if (len <= 0 || len >= 1500) {
        printf("ERR|Invalid request length");
        return 0;
    }

    char body[1536];
    size_t nread = fread(body, 1, (size_t)len, stdin);
    body[nread] = '\0';

    for (size_t i = 0; i < nread; i++) {
        if (body[i] == '\n' || body[i] == '\r') body[i] = ' ';
    }

    umask(0);
    char reply_fifo[128];
    snprintf(reply_fifo, sizeof(reply_fifo), "/tmp/retail_res_%d.fifo", getpid());
    unlink(reply_fifo);
    if (mkfifo(reply_fifo, 0666) < 0) {
        printf("ERR|Failed to create IPC reply pipe");
        return 0;
    }

    int req_fd = open(REQ_FIFO, O_WRONLY | O_NONBLOCK);
    if (req_fd < 0) {
        unlink(reply_fifo);
        printf("ERR|Backend store_daemon is offline. Start ./store_daemon in terminal.");
        return 0;
    }

    char packet[2048];
    int pkt_len = snprintf(packet, sizeof(packet), "%s|%s\n", reply_fifo, body);
    write(req_fd, packet, (size_t)pkt_len);
    close(req_fd);

    int res_fd = open(reply_fifo, O_RDONLY);
    if (res_fd >= 0) {
        char response[MAX_BUF];
        ssize_t total = 0, r;
        while ((r = read(res_fd, response + total, sizeof(response) - 1 - (size_t)total)) > 0) {
            total += r;
        }
        response[total] = '\0';
        close(res_fd);
        printf("%s", response);
    } else {
        printf("ERR|No response from store_daemon");
    }

    unlink(reply_fifo);
    return 0;
}
