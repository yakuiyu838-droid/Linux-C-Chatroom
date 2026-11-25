#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "Socket_client_init.h"

#define SERVER_IP "127.0.0.1"
#define PORT      6666
#define BUF_SIZE  1024

static int g_connected = 1;   // 服务端断开时置 0，通知主线程退出

/* 把 buf 完整发送出去，处理部分发送的情况 */
static int send_all(int fd, const char *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) 
    {
        ssize_t n = send(fd, buf + sent, len - sent, 0);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

/* 只读一行（到 '\n' 为止）。仅用于登录/注册握手阶段，此时接收线程还没启动。 */
static int read_line_once(int fd, char *buf, int cap)
{
    int i = 0;
    while (i < cap - 1) 
    {
        char ch;
        ssize_t n = recv(fd, &ch, 1, 0);
        if (n <= 0) return -1;
        if (ch == '\n') break;
        buf[i++] = ch;
    }
    buf[i] = '\0';
    return i;
}

void *receive_thread(void *arg)
{
    int fd = *(int *)arg;
    char tmp[BUF_SIZE];
    char rbuf[BUF_SIZE];   // 接收缓冲：处理消息跨 recv 到达（半包）的情况
    size_t rlen = 0;

    while (g_connected) 
    {
        ssize_t n = recv(fd, tmp, sizeof(tmp) - 1, 0);
        if (n > 0) {
            if (rlen + (size_t)n > sizeof(rbuf) - 1) rlen = 0;
            memcpy(rbuf + rlen, tmp, n);
            rlen += n;

            size_t consumed = 0;
            while (consumed < rlen) 
            {
                char *nl = memchr(rbuf + consumed, '\n', rlen - consumed);
                if (nl == NULL) break;
                *nl = '\0';
                printf("\n[新消息] %s\n> ", rbuf + consumed);
                fflush(stdout);
                consumed = (size_t)(nl - rbuf) + 1;
            }
            if (consumed > 0) 
            {
                memmove(rbuf, rbuf + consumed, rlen - consumed);
                rlen -= consumed;
            }
        } 
        else if (n == 0) 
        {
            printf("\n[客户端] 服务端已断开连接\n");
            break;
        } 
        else 
        
        {
            perror("recv");
            break;
        }
    }

    g_connected = 0;
    return NULL;
}

int main(void)
{
    int fd = Socket_client_init(SERVER_IP, PORT);
    if (fd < 0) return 1;
    printf("[客户端] 已成功连接到服务端！\n");

    // ---- 注册 / 登录 ----
    char choice[8];
    printf("注册还是登录？(r=注册 / l=登录): ");
    if (fgets(choice, sizeof(choice), stdin) == NULL)
    { 
        close(fd); 
        return 1; 
    }

    char user[32], pass[64];
    printf("用户名：");
    if (fgets(user, sizeof(user), stdin) == NULL) 
    { close(fd); 
        return 1; 
    }
    user[strcspn(user, "\n")] = '\0';

    printf("密码：");
    if (fgets(pass, sizeof(pass), stdin) == NULL) 
    { 
        close(fd); 
        return 1; 
    }
    pass[strcspn(pass, "\n")] = '\0';

    char cmd[128];
    if (choice[0] == 'r' || choice[0] == 'R')
        snprintf(cmd, sizeof(cmd), "/reg %s %s\n", user, pass);
    else
        snprintf(cmd, sizeof(cmd), "/login %s %s\n", user, pass);
    if (send_all(fd, cmd, strlen(cmd)) < 0) 
    { 
        close(fd); 
        return 1; 
    }

    // 读回第一行响应，判断是否登录成功
    char resp[512];
    if (read_line_once(fd, resp, sizeof(resp)) < 0) 
    {
        printf("[客户端] 连接已断开\n");
        close(fd);
        return 1;
    }
    printf("%s\n", resp);
    if (strstr(resp, "成功") == NULL) 
    {
        close(fd);
        return 1;   // 登录/注册失败，直接退出
    }

    // ---- 开接收线程，实现收发分离的全双工 ----
    pthread_t tid;
    if (pthread_create(&tid, NULL, receive_thread, &fd) != 0) 
    {
        perror("pthread_create");
        close(fd);
        return 1;
    }
    pthread_detach(tid);

    char buf[BUF_SIZE];
    while (g_connected) 
    {
        printf("> ");
        fflush(stdout);
        if (fgets(buf, sizeof(buf), stdin) == NULL) break;

        buf[strcspn(buf, "\n")] = '\0';
        if (strcmp(buf, "exit") == 0 || strcmp(buf, "quit") == 0) break;

        if (strlen(buf) + 1 < sizeof(buf)) strcat(buf, "\n");   // 补回换行作为分帧边界
        if (send_all(fd, buf, strlen(buf)) < 0) break;
    }

    g_connected = 0;
    shutdown(fd, SHUT_RDWR);   // 让阻塞在 recv 的接收线程干净退出
    close(fd);
    printf("[客户端] 已退出聊天室\n");
    return 0;
}
