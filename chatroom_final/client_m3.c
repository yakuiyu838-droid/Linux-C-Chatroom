#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <termios.h>
#include <signal.h>
#include <ctype.h>

#include "Socket_client_init.h"

#define SERVER_IP "127.0.0.1"
#define PORT      6666
#define BUF_SIZE  4096  

// 【新增】定义最大允许发送的字符数（这里设定为 500 字节，约 160 个汉字）
#define MAX_MSG_LEN 500 

static volatile sig_atomic_t g_connected = 1;

/* 把 buf 完整发送出去，处理部分发送的情况 */
static int send_all(int fd, const char *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len)
    {
        ssize_t n = send (fd, buf + sent, len - sent, 0);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

/* 只读一行（到 '\n' 为止）。仅用于登录/注册握手阶段 */
static int read_line_once(int fd, char *buf, int cap)
{
    int i = 0;
    while(i < cap - 1)
    {
        char ch;
        ssize_t n = recv(fd, &ch, 1, 0);
        if ( n <= 0 ) return -1;
        if (ch == '\n') break;
        buf[i ++] = ch;
    }
    buf[i] = '\0';
    return i;
}


static void safe_gets(char *buf, size_t size)
{
    /* 填空1：调用 fgets 读取，若返回 NULL，把 buf[0] 置 '\0' 并 return */
    if(fgets(buf, size, stdin) == NULL)
    {
        buf[0] = '\0';
        return;
    }

    /* 填空2：用 strcspn 找到换行符下标，把该位置写成 '\0' */
    buf[strcspn(buf, "\n")] = '\0';
}

/* ------------------------------------------------------------
 * 2) get_password：隐形输入密码（关闭终端回显）
 *    要点：① 保存旧 termios；② c_lflag 清掉 ECHO；③ 立即应用；
 *          ④ 读完密码后恢复旧配置，并补打印一个换行。
 * ------------------------------------------------------------ */
static void get_password(char *buf, size_t size)
{
    struct termios oldt, newt;
    /* 填空3：获取当前终端属性到 oldt，并拷贝一份到 newt */
    tcgetattr(STDIN_FILENO, &oldt); // 【获取当前配置】
    newt = oldt;
    
    /* 填空4：用位运算只关闭 newt 的 ECHO 标志，其余保持不变 */
    newt.c_lflag &= ~(ECHO);
    /* 填空5：立即应用 newt（TCSANOW） */
    tcsetattr(STDIN_FILENO, TCSANOW, &newt);

    safe_gets(buf, size);              /* 复用上面的安全读取 */
    /* 填空6：恢复旧配置 oldt，并 printf 一个换行 */
    tcsetattr(STDIN_FILENO, TCSANOW, &oldt); // 【恢复原始配置】
    printf("\n");
}

/* ------------------------------------------------------------
 * 3) receive_thread：后台接收线程（粘包/半包处理 = 全项目核心）
 *    算法：recv 到的数据先拼进 rbuf；用「消费游标 consumed」从前往后
 *          找 '\n'：找到就切成一条打印；找不到(break)留作半包等下次；
 *          一轮结束后把残余数据 memmove 到 rbuf 头部。
 * ------------------------------------------------------------ */
void *receive_thread(void *arg)
{
    int fd = *(int *)arg;
    char tmp[BUF_SIZE];
    char rbuf[BUF_SIZE];
    size_t rlen = 0;                   /* rbuf 中当前有效字节数 */

    while (g_connected)
    {
        ssize_t n = recv(fd, tmp, sizeof(tmp) - 1, 0);
        if (n > 0)
        {
            /* 填空7：若拼接后会撑爆 rbuf，把 rlen 归零（简单丢弃） */
            if( rlen + (size_t)n > sizeof(rbuf) - 1)
            {
                rlen = 0;
            }
            /* 填空8：把 tmp 的 n 个字节接到 rbuf 有效数据末尾，并更新 rlen */
            memmove(rbuf + rlen, tmp, n);
            rlen += n;

            size_t consumed = 0;       /* 消费游标 */
            while (consumed < rlen)
            {
                /* 填空9：在 [rbuf+consumed, 长度 rlen-consumed] 内用 memchr 找 '\n'，
                 *        找不到就 break（半包，等下次 recv） */
                char *nl = memchr(rbuf + consumed, '\n', rlen - consumed);
                if ( nl == NULL) break;
                /* 填空10：把找到的 '\n' 改成 '\0'，打印这条完整消息
                 *         （前缀 "\r\033[K[新消息] %s\n> " 清行防重叠），fflush(stdout) */
                *nl = '\0';
                printf(" \r\033[K[新消息] %s\n> ", rbuf +consumed);
                fflush(stdout);
                /* 填空11：consumed 前进到 '\n' 的下一个位置 */
                consumed = (size_t)(nl - rbuf) + 1;
            }

            /* 填空12：若 consumed>0，把 rbuf 中未处理的残余(consumed 之后)
             *         用 memmove 挪到头部（源/目的可能重叠，不能用 memcpy），
             *         并把 rlen 减去 consumed */
            if (consumed > 0)
            {
                memmove(rbuf, rbuf + consumed, rlen - consumed);
                rlen -=  consumed;
            }
        }
        else if (n == 0)
        {
            printf("\r\033[K[客户端] 服务端已断开连接\n");
            break;
        }
        else
        {
            if (g_connected) perror("recv");
            break;
        }
    }
    g_connected = 0;                   /* 通知主线程一起退出 */
    return NULL;
}

/* ------------------------------------------------------------
 * 4) main：连接 -> 注册/登录 -> 开接收线程 -> 循环发送 -> 优雅退出
 * ------------------------------------------------------------ */
int main(void)
{
    int fd = Socket_client_init(SERVER_IP, PORT);
    if (fd < 0) return 1;
    printf("[客户端] 已成功连接到服务端！\n");

    /* --- 收集选择 / 用户名 / 密码 --- */
    char choice[8], user[32], pass[64];
    printf("注册还是登录？(r=注册 / l=登录): ");
    safe_gets(choice, sizeof(choice));
    if (choice[0] == '\0') { close(fd); return 1; }

    printf("用户名：");
    safe_gets(user, sizeof(user));
    if (user[0] == '\0') { close(fd); return 1; }

    printf("密码：");
    get_password(pass, sizeof(pass));
    if (pass[0] == '\0') { close(fd); return 1; }

    /* --- 拼协议 + 发送 + 等回包校验 --- */
    char cmd[128];
    /* 填空13：根据 choice 用 snprintf 拼出 "/reg 用户名 密码\n" 或 "/login 用户名 密码\n" */
    if (choice[0] == 'r' || choice[0] == 'R')
       snprintf(cmd, sizeof(cmd), "/reg %s %s\n", user, pass);
    else
       snprintf(cmd, sizeof(cmd), "/login %s %s\n", user, pass);
    if (send_all(fd, cmd, strlen(cmd)) < 0) { close(fd); return 1; }

    char resp[512];
    /* 填空14：read_line_once 读回包；<0 说明断开，关 fd 退出 */
    if (read_line_once(fd, resp, sizeof(resp)) < 0)      
    {
        printf("[客户端] 连接已断开\n");
        close(fd); return 1;
    }
    printf("%s\n", resp);
    /* 填空15：用 strstr 判断回包里是否含 "成功"，没有则关 fd 退出 */
    if (strstr(resp, "成功") == NULL)
    { 
        close(fd); 
        return 1; 
    }
    /* --- 开启接收线程（收发分离 = 全双工） --- */
    pthread_t tid;
    if (pthread_create(&tid, NULL, receive_thread, &fd) != 0) 
    {
        perror("pthread_create"); close(fd); return 1;
    }
    pthread_detach(tid);               /* 分离：结束自动回收，无需 join */

    /* --- 主循环：读输入 -> 校验 -> 发送 --- */
    char buf[BUF_SIZE];
    while (g_connected)
    {
        printf("> "); fflush(stdout);
        if (fgets(buf, sizeof(buf), stdin) == NULL) break;
        buf[strcspn(buf, "\n")] = '\0';        /* 去换行 */

        if (strcmp(buf, "exit") == 0 || strcmp(buf, "quit") == 0) break;
        if (strlen(buf) == 0) continue;        /* 空输入跳过 */

        /* 填空16：超过 MAX_MSG_LEN 时，打印过长提示并 continue（拒绝发送） */
         if (strlen(buf) > MAX_MSG_LEN)                    /* 填空16：过长拦截 */
        {
            printf("\r\033[K[系统提示] 消息过长（当前 %zu 字节，最大允许 %d 字节），无法发送！请精简内容。\n",
            strlen(buf), MAX_MSG_LEN);
            continue;
        }
        strcat(buf, "\n");  
        /* 填空17：合法消息补回换行符（配合服务端按行读取协议），再用 send_all 发送，
         *         发送失败则 break */
        if (send_all(fd, buf, strlen(buf)) < 0) break;
    }

    /* --- 优雅退出 --- */
    /* 填空18：置 g_connected=0；shutdown(fd, SHUT_RDWR) 唤醒阻塞在 recv 的子线程；
     *         再 close(fd)，打印退出提示 */
    shutdown(fd, SHUT_RDWR);
    close(fd);
    printf("[客户端] 已退出聊天室\n");
    return 0;
}