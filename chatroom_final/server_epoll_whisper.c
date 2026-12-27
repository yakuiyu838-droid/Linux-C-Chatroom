#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <time.h>
#include <stdint.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/epoll.h>
#include <signal.h>

#include "Socket_server_init.h"
#include "db.h"
#include "sha256.h"

#define PORT                6666
#define MAX_CLIENTS         1024
#define MAX_EVENTS          1024
#define NAME_LEN            32
#define RECV_BUF_SIZE       4096
#define SEND_BUF_SIZE       4096
#define CLIENT_IDLE_TIMEOUT 300   // 已登录连接超过该秒数无活动则踢下线
#define LOGIN_TIMEOUT       60    // 未登录连接只给这么短的时间完成注册/登录
#define DEFAULT_ROOM        "大厅"
#define DEFAULT_HISTORY     20
#define MAX_HISTORY         100

#define SALT_HEX_LEN        32    // 16 字节盐 → 32 位十六进制
#define HASH_HEX_LEN        64    // SHA-256 → 64 位十六进制

typedef struct 
{
    int    fd;                       // 客户端 socket
    int    logged_in;                // 0=未登录 1=已登录（登录后才有 name/room）
    char   name[NAME_LEN];           // 用户名（账号）
    char   room[NAME_LEN];           // 当前所在房间
    char   rbuf[RECV_BUF_SIZE];      // 接收缓冲区：解决 TCP 粘包/半包
    size_t rbuf_len;
    char   sbuf[SEND_BUF_SIZE];      // 发送缓冲区：配合非阻塞 send + EPOLLOUT
    size_t sbuf_len;
    time_t last_active;              // 最近活动时间，用于心跳/超时清理
} Client;

typedef struct 
{
    int     epfd;
    Client *c;
} SendCtx;

static Client clients[MAX_CLIENTS];
static volatile sig_atomic_t g_running = 1;

/* 前向声明：disconnect 会被 finish_login（登录时顶掉同名连接）提前调用 */
static void disconnect(int epfd, Client *c);

/* ================= 口令加盐哈希 ================= */
//进制转换器，把二进制转化为十六进制方便存数据库
static void bytes_to_hex(const uint8_t *in, size_t n, char *out)
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) 
    {
        out[i * 2]     = hex[in[i] >> 4];
        out[i * 2 + 1] = hex[in[i] & 0x0f];
    }
    out[n * 2] = '\0';
}

/* 生成 16 字节随机盐（读 /dev/urandom），输出 32 位十六进制（需 ≥33 字节缓冲） */
//随机盐生成器。它会去操作系统的 /dev/urandom 读取真正的随机数，生成一个 16 字节的随机字符串（盐）。（面试必吹：防止黑客用彩虹表撞库）
static int make_salt(char *hex_out)
{
    uint8_t raw[16];
    FILE *f = fopen("/dev/urandom", "rb");
    if (f == NULL) return -1;
    size_t got = fread(raw, 1, sizeof(raw), f);
    fclose(f);
    if (got != sizeof(raw)) return -1;
    bytes_to_hex(raw, sizeof(raw), hex_out);
    return 0;
}

/* 口令哈希 = hex(SHA256(salt_hex ":" password))，输出 64 位十六进制（需 ≥65 字节缓冲） */
//密码搅拌机。把用户输入的密码和刚才生成的盐拼在一起，扔进 SHA-256 算法里搅碎，变成一段 64 位的乱码。（面试必吹：数据库绝不存明文密码）
static void hash_password(const char *password, const char *salt_hex, char *hex_out)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "%s:%s", salt_hex, password);
    uint8_t digest[32];
    sha256((const uint8_t *)buf, strlen(buf), digest);
    bytes_to_hex(digest, 32, hex_out);
}

/* ================= 基础工具 ================= */
//优雅退出的开关。收到 Ctrl+C 时，不立刻死掉，而是把 g_running 改成 0，告诉主循环准备下班。
static void handle_sigint(int sig)
{
    (void)sig;
    g_running = 0;   // 只置标志位，真正的清理动作回主循环做
}
//非阻塞开关。用 fcntl 把 socket 变成非阻塞，配合 epoll 的 ET 模式用。
static int set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}
//按号找人。遍历 1024 个槽位，根据 fd 找到对应的客户端结构体
static Client *find_by_fd(int fd)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd == fd) return &clients[i];
    return NULL;
}
//按名找人。遍历槽位，根据用户名找客户端（私聊、顶号时用）。
static Client *find_by_name(const char *name)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd != -1 && clients[i].logged_in && strcmp(clients[i].name, name) == 0)
            return &clients[i];
    return NULL;
}
//分配座位。找个空座位（fd == -1）。
static int alloc_slot(void)
{
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd == -1) return i;
    return -1;
}
//退房打扫。清空座位，把 fd 置 -1，名字、房间、缓冲区长度全部清零，防止下个客人串台。
static void reset_slot(Client *c)
{
    c->fd = -1;
    c->logged_in = 0;
    c->name[0] = '\0';
    c->room[0] = '\0';
    c->rbuf_len = 0;
    c->sbuf_len = 0;
}

/* 从接收缓冲区取一条以 '\n' 结尾的完整消息（粘包/半包处理的关键） */
//裁缝剪刀。从 rbuf 里找 \n。找到了就切出一句话，剩下的半包用 memmove 移到最前面；找不到就返回 0，等下次再拼。
static int extract_line(Client *c, char *line, size_t line_size)
{
    char *nl = memchr(c->rbuf, '\n', c->rbuf_len);
    if (nl == NULL) 
    {
        if (c->rbuf_len >= RECV_BUF_SIZE - 1) c->rbuf_len = 0;   // 超长非法数据直接清空
        return 0;
    }
    size_t line_len = (size_t)(nl - c->rbuf);
    if (line_len >= line_size) line_len = line_size - 1;
    memcpy(line, c->rbuf, line_len);
    line[line_len] = '\0';

    size_t remain = c->rbuf_len - line_len - 1;
    if (remain > 0) memmove(c->rbuf, c->rbuf + line_len + 1, remain);
    c->rbuf_len = remain;
    return 1;
}

/* 发送数据：能直接发就发，发不出去/发不完进发送缓冲区，交给 EPOLLOUT 刷 */
//快递发货员。先尝试直接 send。如果发不出去（EAGAIN），就把数据塞进 sbuf 发送缓冲区，并注册 EPOLLOUT。
static int client_send(Client *c, const char *data, size_t len)
{
    if (c->fd == -1) return -1;

    if (c->sbuf_len > 0) 
    {                       // 已有积压，统一追加排队避免乱序
        if (c->sbuf_len + len > SEND_BUF_SIZE) return -1;
        memcpy(c->sbuf + c->sbuf_len, data, len);
        c->sbuf_len += len;
        return 1;
    }

    ssize_t sent = send(c->fd, data, len, 0);
    if (sent < 0) 
    {
        if (errno == EAGAIN || errno == EWOULDBLOCK) 
        {   // 内核发送缓冲满，进队列
            if (len > SEND_BUF_SIZE) return -1;
            memcpy(c->sbuf, data, len);
            c->sbuf_len = len;
            return 1;
        }
        return -1;
    }
    if ((size_t)sent < len) 
    {                    // 只发出去一部分
        size_t remain = len - (size_t)sent;
        memcpy(c->sbuf, data + sent, remain);
        c->sbuf_len = remain;
        return 1;
    }
    return 0;
}

/* 把发送缓冲区积压的数据尽量刷出去 */
//清理积压库存。当 EPOLLOUT 触发时，循环把 sbuf 里的数据发出去，发完就取消 EPOLLOUT 监听。
static int flush_send(Client *c)
{
    while (c->sbuf_len > 0) 
    {
        ssize_t sent = send(c->fd, c->sbuf, c->sbuf_len, 0);
        if (sent < 0) 
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return 1;
            return -1;
        }
        memmove(c->sbuf, c->sbuf + sent, c->sbuf_len - sent);
        c->sbuf_len -= sent;
    }
    return 0;
}
//修改监控列表。通过 epoll_ctl(MOD) 动态调整对这个 fd 的监听（比如加上或去掉 EPOLLOUT）。
static void update_events(int epfd, Client *c, int want_write)
{
    struct epoll_event ev;
    ev.events = EPOLLIN | (want_write ? EPOLLOUT : 0);
    ev.data.fd = c->fd;
    epoll_ctl(epfd, EPOLL_CTL_MOD, c->fd, &ev);
}

/* ================= 发送 / 广播 ================= */

/* 给单个客户端发一条系统消息（带格式化） */
//私人秘书。给特定的某个客户端发一条系统提示（支持类似 printf 的变长参数）
static void sys_msg(int epfd, Client *c, const char *fmt, ...)
{
    char buf[4096];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
    if (client_send(c, buf, (size_t)n) == 1) update_events(epfd, c, 1);
}

/* 给所有已登录用户广播（全局，用于上下线通知） */

//全服大喇叭。给所有已登录的用户发消息（比如有人上线/下线时播报）
static void broadcast_all(int epfd, int except_fd, const char *msg)
{
    size_t len = strlen(msg);
    for (int i = 0; i < MAX_CLIENTS; i++) 
    {
        Client *c = &clients[i];
        if (c->fd == -1 || c->fd == except_fd || !c->logged_in) continue;
        if (client_send(c, msg, len) == 1) update_events(epfd, c, 1);
    }
}

/* 给某个房间内所有用户广播（多房间的关键：按 room 过滤） */
//房间专属喇叭。只给和自己处于同一个 room 的人发消息。（面试必吹：多房间路由）
static void broadcast_room(int epfd, const char *room, int except_fd, const char *msg)
{
    size_t len = strlen(msg);
    for (int i = 0; i < MAX_CLIENTS; i++) 
    {
        Client *c = &clients[i];
        if (c->fd == -1 || c->fd == except_fd || !c->logged_in) continue;
        if (strcmp(c->room, room) != 0) continue;
        if (client_send(c, msg, len) == 1) update_events(epfd, c, 1);
    }
}

/* 安全的字符串拼接，避免多行内容（房间/在线列表）撑爆缓冲区 */
//安全拼接器。用于把多个房间名、在线用户拼接成一条长消息时，防止 sprintf 导致缓冲区溢出（类似网关里的 snprintf 思想）
static int append_str(char *buf, int cap, int off, const char *fmt, ...)
{
    if (off >= cap) return cap;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + off, (size_t)(cap - off), fmt, ap);
    va_end(ap);
    if (n < 0) return off;
    if (off + n >= cap) return cap;
    return off + n;
}

/* ================= 账户 + 登录 ================= */

/* 补发离线私聊消息 */
//离线消息快递员。一个回调函数，每查到一条离线消息，就通过 client_send 发给刚上线的人
static void offline_cb(void *ctx, const char *sender, const char *content)
{
    SendCtx *sc = (SendCtx *)ctx;
    char buf[2048];
    int n = snprintf(buf, sizeof(buf), "[离线] %s: %s\n", sender, content);
    if (n < 0) return;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;   // 截断时按实际写入长度发，避免越界读
    if (client_send(sc->c, buf, (size_t)n) == 1) update_events(sc->epfd, sc->c, 1);
}
//补发离线消息。登录成功后，去数据库里把这个人的离线私聊全查出来，交给 offline_cb 发出去
static void flush_offline(int epfd, Client *c)
{
    SendCtx ctx = { epfd, c };
    int n = db_offline_flush(c->name, offline_cb, &ctx);
    if (n > 0) sys_msg(epfd, c, "[系统] 你有 %d 条离线消息已送达\n", n);
}

/* 注册 / 登录共用：把 client 标记为已登录、进默认房间、广播、补发离线消息 */
/*  登录成功总指挥。无论注册还是登录，成功后都会走这里：
    检查有没有同名在线（有就踢掉旧的，顶号）。
    设置 logged_in = 1，分配默认房间。
    全服广播“xxx进入了”。
    调用 flush_offline 补发离线消息  */
static void finish_login(int epfd, Client *c, const char *username)
{
    // 同名账号已在线 → 顶掉旧连接（模拟「单点登录」）
    Client *old = find_by_name(username);
    if (old != NULL && old != c) 
    {
        const char *kick = "[系统] 你的账号在别处登录，本连接已断开\n";
        if (client_send(old, kick, strlen(kick)) == 1) update_events(epfd, old, 1);
        disconnect(epfd, old);
    }

    c->logged_in = 1;
    strncpy(c->name, username, NAME_LEN - 1); c->name[NAME_LEN - 1] = '\0';
    strncpy(c->room, DEFAULT_ROOM, NAME_LEN - 1); c->room[NAME_LEN - 1] = '\0';

    sys_msg(epfd, c, "[系统] 登录成功，欢迎 %s！当前房间：%s（输入 /help 查看命令）\n", c->name, c->room);

    char sys[128];
    snprintf(sys, sizeof(sys), "[系统] %s 进入了聊天室\n", c->name);
    broadcast_all(epfd, c->fd, sys);

    flush_offline(epfd, c);
}
//注册处理。校验格式、生成盐、算哈希、写数据库，然后调用 finish_login
static void handle_reg(int epfd, Client *c, const char *line)
{
    char user[NAME_LEN], pass[64];
    if (sscanf(line, "/reg %31s %63s", user, pass) != 2)
    {
        sys_msg(epfd, c, "[系统] 格式：/reg <用户名> <密码>\n");
        return;
    }
    if (strlen(user) < 3) { sys_msg(epfd, c, "[系统] 用户名至少 3 个字符\n"); return; }
    if (strlen(pass) < 4) { sys_msg(epfd, c, "[系统] 密码至少 4 个字符\n"); return; }

    char salt[SALT_HEX_LEN + 1], hash[HASH_HEX_LEN + 1];
    if (make_salt(salt) != 0) { sys_msg(epfd, c, "[系统] 生成盐失败\n"); return; }
    hash_password(pass, salt, hash);

    int rc = db_user_register(user, hash, salt);
    if (rc == 1) { sys_msg(epfd, c, "[系统] 注册失败：用户名已存在\n"); return; }
    if (rc != 0) { sys_msg(epfd, c, "[系统] 注册失败：数据库错误\n"); return; }

    finish_login(epfd, c, user);   // 注册成功直接登录
}
//登录处理。去库里查密码哈希，比对成功后，调用 finish_login
static void handle_login(int epfd, Client *c, const char *line)
{
    char user[NAME_LEN], pass[64];
    if (sscanf(line, "/login %31s %63s", user, pass) != 2) 
    {
        sys_msg(epfd, c, "[系统] 格式：/login <用户名> <密码>\n");
        return;
    }

    char stored_hash[HASH_HEX_LEN + 1], stored_salt[SALT_HEX_LEN + 1];
    int rc = db_user_find(user, stored_hash, sizeof(stored_hash), stored_salt, sizeof(stored_salt));
    if (rc == 1) { sys_msg(epfd, c, "[系统] 登录失败：用户不存在\n"); return; }
    if (rc != 0) { sys_msg(epfd, c, "[系统] 登录失败：数据库错误\n"); return; }

    char hash[HASH_HEX_LEN + 1];
    hash_password(pass, stored_salt, hash);
    if (strcmp(hash, stored_hash) != 0) 
    {
        sys_msg(epfd, c, "[系统] 登录失败：密码错误\n");
        return;
    }

    finish_login(epfd, c, user);
}

/* ================= 聊天 / 私聊 ================= */
//群聊。把普通消息拼上 [房间名] 用户名: 内容，扔给 broadcast_room，并存入数据库（db_msg_insert）
static void handle_chat(int epfd, Client *c, const char *line)
{
    char buf[2048];
    snprintf(buf, sizeof(buf), "[%s] %s: %s\n", c->room, c->name, line);
    broadcast_room(epfd, c->room, c->fd, buf);

    db_msg_insert("group", c->room, c->name, NULL, line, 1);
}

/*  私聊。解析出目标用户和内容。
    若对方在线：直接发，存数据库。
    若对方不在线：查库确认对方存在后，将消息存入数据库并标记为“未发送”（db_msg_insert 的最后一个参数为 0）*/
static void handle_whisper(int epfd, Client *c, const char *line)
{
    char target[NAME_LEN], msg[1024];
    if (sscanf(line, "/w %31s %1023[^\n]", target, msg) != 2) 
    {
        sys_msg(epfd, c, "[系统] 格式：/w <用户名> <消息>\n");
        return;
    }
    if (strcmp(target, c->name) == 0) 
    {
        sys_msg(epfd, c, "[系统] 不能私聊自己\n");
        return;
    }

    Client *t = find_by_name(target);
    if (t != NULL) 
    {
        // 在线 → 直接送达 + 落库（已送达）
        char buf[2048];
        int n = snprintf(buf, sizeof(buf), "[私聊] %s: %s\n", c->name, msg);
        if (n < 0) n = 0;
        if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;
        if (client_send(t, buf, (size_t)n) == 1) update_events(epfd, t, 1);
        db_msg_insert("private", "", c->name, target, msg, 1);
        sys_msg(epfd, c, "[系统] 已私聊 %s\n", target);
    } 
    else 
    {
        // 不在线 → 检查对方是否注册用户，决定存不存离线消息
        char h[HASH_HEX_LEN + 1], s[SALT_HEX_LEN + 1];
        int rc = db_user_find(target, h, sizeof(h), s, sizeof(s));
        if (rc == 0) {
            db_msg_insert("private", "", c->name, target, msg, 0);
            sys_msg(epfd, c, "[系统] %s 不在线，消息已保存，对方上线后自动送达\n", target);
        } else if (rc == 1) {
            sys_msg(epfd, c, "[系统] 用户 %s 不存在\n", target);
        } else {
            sys_msg(epfd, c, "[系统] 数据库错误\n");
        }
    }
}

/* ================= 多房间 ================= */
//切房间。先向旧房间广播“我走了”，修改 room 变量，再向新房间广播“我来了”
static void handle_join(int epfd, Client *c, const char *line)
{
    char room[NAME_LEN];
    if (sscanf(line, "/join %31s", room) != 1) 
    {
        sys_msg(epfd, c, "[系统] 格式：/join <房间名>\n");
        return;
    }
    if (strcmp(room, c->room) == 0) 
    {
        sys_msg(epfd, c, "[系统] 你已经在房间 %s\n", room);
        return;
    }

    // 通知旧房间的人离开，切换，再通知新房间的人进入
    char leave[128];
    snprintf(leave, sizeof(leave), "[系统] %s 离开了房间 %s\n", c->name, c->room);
    broadcast_room(epfd, c->room, c->fd, leave);

    strncpy(c->room, room, NAME_LEN - 1); c->room[NAME_LEN - 1] = '\0';

    char join[128];
    snprintf(join, sizeof(join), "[系统] %s 加入了房间 %s\n", c->name, c->room);
    broadcast_room(epfd, c->room, c->fd, join);

    sys_msg(epfd, c, "[系统] 你已切换到房间 %s（输入 /history 查看聊天记录）\n", c->room);
}
//查房间。遍历所有的客户端，统计一下每个房间里有多少人，然后打印给用户看
static void handle_rooms(int epfd, Client *c)
{
    typedef struct { char name[NAME_LEN]; int count; } RoomStat;
    RoomStat rooms[MAX_CLIENTS];
    int nroom = 0;

    for (int i = 0; i < MAX_CLIENTS; i++) 
    {
        Client *u = &clients[i];
        if (u->fd == -1 || !u->logged_in) continue;
        int found = -1;
        for (int j = 0; j < nroom; j++)
            if (strcmp(rooms[j].name, u->room) == 0) { found = j; break; }
        if (found == -1) {
            strncpy(rooms[nroom].name, u->room, NAME_LEN - 1);
            rooms[nroom].name[NAME_LEN - 1] = '\0';
            rooms[nroom].count = 1;
            nroom++;
        } 
        else 
        {
            rooms[found].count++;
        }
    }

    char buf[4096];
    int off = append_str(buf, sizeof(buf), 0, "[系统] 房间列表：\n");
    for (int j = 0; j < nroom; j++)
        off = append_str(buf, sizeof(buf), off, "  %s (%d 人)%s\n", rooms[j].name, rooms[j].count,
                         strcmp(rooms[j].name, c->room) == 0 ? " ← 你在这里" : "");
    sys_msg(epfd, c, "%s", buf);
}
//查在线。遍历所有客户端，把名字和所在的房间列出来发给用户看。
static void handle_online(int epfd, Client *c)
{
    char buf[4096];
    int off = append_str(buf, sizeof(buf), 0, "[系统] 在线用户：\n");
    int count = 0;
    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        Client *u = &clients[i];
        if (u->fd == -1 || !u->logged_in) continue;
        count++;
        off = append_str(buf, sizeof(buf), off, "  %s [%s]%s\n", u->name, u->room,
                         u == c ? " ← 你" : "");
    }
    off = append_str(buf, sizeof(buf), off, "[系统] 共 %d 人在线\n", count);
    sys_msg(epfd, c, "%s", buf);
}

/* ================= 历史记录 ================= */
//历史消息播报员。查库时的回调函数，查到一条历史记录就发给客户端
static void history_cb(void *ctx, const char *sender, const char *content)
{
    SendCtx *sc = (SendCtx *)ctx;
    char buf[2048];
    int n = snprintf(buf, sizeof(buf), "  %s: %s\n", sender, content);
    if (n < 0) return;
    if ((size_t)n >= sizeof(buf)) n = (int)sizeof(buf) - 1;   // 截断时按实际写入长度发，避免越界读
    if (client_send(sc->c, buf, (size_t)n) == 1) update_events(sc->epfd, sc->c, 1);
}
//查历史。限制用户查询的条数（默认20，最大100），调用数据库查询历史记录
static void handle_history(int epfd, Client *c, const char *line)
{
    int limit = DEFAULT_HISTORY, n = 0;
    if (sscanf(line, "/history %d", &n) == 1) 
    {
        if (n < 1) n = 1;
        if (n > MAX_HISTORY) n = MAX_HISTORY;
        limit = n;
    }

    sys_msg(epfd, c, "[系统] 房间 %s 最近 %d 条消息：\n", c->room, limit);
    SendCtx ctx = { epfd, c };
    int count = db_history(c->room, limit, history_cb, &ctx);
    if (count == 0) sys_msg(epfd, c, "[系统] （暂无历史消息）\n");
}

/* ================= 帮助 / 命令分发 ================= */
//说明书。直接发一段长文本，告诉用户怎么玩
static void send_help(int epfd, Client *c)
{
    const char *help =
        "[系统] 可用命令：\n"
        "  /reg <用户名> <密码>    注册并登录\n"
        "  /login <用户名> <密码>  登录\n"
        "  /w <用户名> <消息>      私聊（对方离线会自动保存）\n"
        "  /join <房间名>          切换/创建房间\n"
        "  /rooms                  查看房间列表\n"
        "  /online                 查看在线用户\n"
        "  /history [条数]         查看当前房间历史（默认 20，最多 100）\n"
        "  /help                   显示本帮助\n"
        "  直接输入文字            发到当前房间\n";
    if (client_send(c, help, strlen(help)) == 1) update_events(epfd, c, 1);
}

/* 核心路由器。收到完整的一行字后，靠它分发：
   没登录？只能走 /reg 和 /login。
   登录了？以 /w 开头的走私聊，/join 的走切房间，普通文字走群聊。 */
static void handle_line(int epfd, Client *c, char *line)
{
    if (line[0] == '\0') return;

    // 未登录：只放行注册/登录/帮助
    if (!c->logged_in) 
    {
        if (strncmp(line, "/reg ", 5) == 0)      { handle_reg(epfd, c, line); return; }
        if (strncmp(line, "/login ", 7) == 0)    { handle_login(epfd, c, line); return; }
        if (strcmp(line, "/help") == 0)          { send_help(epfd, c); return; }
        sys_msg(epfd, c, "[系统] 请先 /reg <用户名> <密码> 或 /login <用户名> <密码>\n");
        return;
    }

    // 已登录
    if (line[0] != '/')                          { handle_chat(epfd, c, line); return; }
    if (strncmp(line, "/w ", 3) == 0)            { handle_whisper(epfd, c, line); return; }
    if (strncmp(line, "/join ", 6) == 0)         { handle_join(epfd, c, line); return; }
    if (strcmp(line, "/rooms") == 0)             { handle_rooms(epfd, c); return; }
    if (strcmp(line, "/online") == 0)            { handle_online(epfd, c); return; }
    if (strncmp(line, "/history", 8) == 0)       { handle_history(epfd, c, line); return; }
    if (strcmp(line, "/help") == 0)              { send_help(epfd, c); return; }
    if (strncmp(line, "/reg ", 5) == 0 || strncmp(line, "/login ", 7) == 0)
    {
        sys_msg(epfd, c, "[系统] 你已登录，如需切换账号请重新连接\n");
        return;
    }
    sys_msg(epfd, c, "[系统] 未知命令，输入 /help 查看\n");
}

/* ================= 连接管理 ================= */

/*抽水机。recv 网络数据，追加到 rbuf，然后循环调用 */
static int handle_recv(int epfd, Client *c)
{
    char tmp[RECV_BUF_SIZE];
    ssize_t n = recv(c->fd, tmp, sizeof(tmp), 0);

    if (n == 0) return 0;
    if (n < 0) 
    {
        if (errno == EAGAIN || errno == EWOULDBLOCK) return 1;
        return 0;
    }
    if (c->rbuf_len + (size_t)n > RECV_BUF_SIZE) return 0;
    memcpy(c->rbuf + c->rbuf_len, tmp, n);
    c->rbuf_len += n;
    c->last_active = time(NULL);

    char line[RECV_BUF_SIZE];
    while (extract_line(c, line, sizeof(line)))
        handle_line(epfd, c, line);
    return 1;
}
//送客与打扫。从 epoll 删除，给其他人发下线广播，关闭 fd，reset_slot 清理槽位
static void disconnect(int epfd, Client *c)
{
    if (c->fd == -1) return;
    epoll_ctl(epfd, EPOLL_CTL_DEL, c->fd, NULL);

    if (c->logged_in) 
    {
        char sys_buf[128];
        snprintf(sys_buf, sizeof(sys_buf), "[系统] %s 离开了聊天室\n", c->name);
        broadcast_all(epfd, c->fd, sys_buf);
    }
    close(c->fd);
    reset_slot(c);
}

int main(void)
{
    signal(SIGINT, handle_sigint);
    signal(SIGPIPE, SIG_IGN);   // 防止向已关闭连接写数据触发 SIGPIPE 把进程干掉

    for (int i = 0; i < MAX_CLIENTS; i++) 
    { 
        clients[i].fd = -1; 
        clients[i].logged_in = 0; 
    }

    if (db_init("chatroom.db") != 0) 
    {
        fprintf(stderr, "[服务端] 数据库初始化失败\n");
        return 1;
    }
    printf("[服务端] 数据库就绪 (chatroom.db)\n");

    int listen_fd = Socket_server_init(PORT);
    if (listen_fd < 0) 
    { 
        db_close(); 
        return 1; 
    }
    set_nonblocking(listen_fd);
    printf("[服务端] 启动成功，epoll 监听端口 %d...\n", PORT);

    int epfd = epoll_create(1);
    if (epfd < 0) 
    { 
        perror("epoll_create"); 
        close(listen_fd); 
        db_close(); 
        return 1; 
    }

    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.fd = listen_fd;
    epoll_ctl(epfd, EPOLL_CTL_ADD, listen_fd, &ev);

    struct epoll_event events[MAX_EVENTS];

    while (g_running) 
    {
        int n = epoll_wait(epfd, events, MAX_EVENTS, 1000);   // 1s 超时顺便做超时清理
        if (n < 0) 
        {
            if (errno == EINTR) continue;
            perror("epoll_wait");
            break;
        }

        time_t now = time(NULL);

        for (int i = 0; i < n; i++) 
        {
            int fd = events[i].data.fd;
            uint32_t evs = events[i].events;
//分支 A：有新客人（fd == listen_fd）accept 接客，设置非阻塞，给他分配一个空闲槽位（alloc_slot），然后把他的 fd 注册到 epoll 里。
            if (fd == listen_fd) 
            {
                struct sockaddr_in c_addr;
                socklen_t c_len = sizeof(c_addr);
                int c_fd = accept(listen_fd, (struct sockaddr *)&c_addr, &c_len);
                if (c_fd < 0) continue;
                set_nonblocking(c_fd);

                int slot = alloc_slot();
                if (slot < 0) 
                { 
                    close(c_fd); 
                    continue; 
                }
                Client *c = &clients[slot];
                c->fd = c_fd;
                c->logged_in = 0;
                c->name[0] = '\0';
                c->room[0] = '\0';
                c->rbuf_len = 0;
                c->sbuf_len = 0;
                c->last_active = now;

                struct epoll_event nev;
                nev.events = EPOLLIN;
                nev.data.fd = c_fd;
                epoll_ctl(epfd, EPOLL_CTL_ADD, c_fd, &nev);
                printf("新客户端连入, fd=%d\n", c_fd);
            } 
            else 
            {
                Client *c = find_by_fd(fd);
                if (c == NULL) continue;
//分支 D：连接异常断开（EPOLLERR / EPOLLHUP）比如对方拔网线了，直接调用 disconnect 清理。
                if (evs & (EPOLLERR | EPOLLHUP)) 
                { 
                    disconnect(epfd, c); 
                    continue; 
                }
//分支 B：有数据可读（EPOLLIN）调用 handle_recv 去 recv 数据，扔进缓冲区拆包。如果对方断开（返回 0），直接 disconnect 送客。
                if (evs & EPOLLIN) 
                {
                    if (handle_recv(epfd, c) == 0)
                    { 
                        disconnect(epfd, c); 
                        continue; 
                    }
                }
//分支 C：有数据可写（EPOLLOUT）调用 flush_send，把之前积压在 sbuf 里没发完的数据继续发出去。发完了就通过 update_events 把写事件撤掉。
                if (evs & EPOLLOUT)
                {
                    int r = flush_send(c);
                    if (r < 0) 
                    { 
                        disconnect(epfd, c); 
                        continue; 
                    }
                    if (r == 0) update_events(epfd, c, 0);
                }
            }
        }

        // 心跳/超时清理：未登录连接只给 LOGIN_TIMEOUT 秒
        for (int i = 0; i < MAX_CLIENTS; i++) 
        {
            Client *c = &clients[i];
            int timeout = c->logged_in ? CLIENT_IDLE_TIMEOUT : LOGIN_TIMEOUT;
            if (c->fd != -1 && now - c->last_active > timeout) 
            {
                printf("客户端 fd=%d 超过 %d 秒无活动，已踢下线\n", c->fd, timeout);
                disconnect(epfd, c);
            }
        }
    }

    printf("\n[服务端] 收到退出信号，正在优雅关闭...\n");
    const char *bye = "[系统] 服务器关闭，再见\n";
    for (int i = 0; i < MAX_CLIENTS; i++) 
    {
        Client *c = &clients[i];
        if (c->fd != -1) 
        {
            send(c->fd, bye, strlen(bye), 0);
            close(c->fd);
            c->fd = -1;
        }
    }
    close(listen_fd);
    close(epfd);
    db_close();
    printf("[服务端] 已释放所有资源，正常退出\n");
    return 0;
}
