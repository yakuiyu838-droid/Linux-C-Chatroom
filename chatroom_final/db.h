#ifndef DB_H
#define DB_H

#include "sqlite3.h"

/* 持久化层：统一封装账户（users）与消息（messages）两张表的读写。
 * 服务端是 epoll 单线程，SQLite 查询很短，直接在事件循环里同步调用即可；
 * 网关那种「线程池 + DB」是因为查询重、要解耦，聊天室广播更重，不必上线程池。 */

extern sqlite3 *g_db;

/* 回调：遍历到一条消息时调用。ctx 透传；sender/content 是发送者和内容。 */
typedef void (*db_msg_cb)(void *ctx, const char *sender, const char *content);

/* 打开数据库并建表（文件不存在会自动创建），失败返回 -1 */
int db_init(const char *db_name);
void db_close(void);

/* ---- 账户体系 ---- */
/* 注册：成功返回 0，用户名已存在返回 1，其它错误返回 -1 */
int db_user_register(const char *username, const char *pass_hash, const char *salt);
/* 查用户：找到返回 0（回填 hash/salt），不存在返回 1，错误返回 -1 */
int db_user_find(const char *username, char *hash_out, int hash_cap, char *salt_out, int salt_cap);

/* ---- 消息持久化 ---- */
/* 插入一条消息。kind: "group" 群聊 / "private" 私聊；target 私聊收件人（群聊传 NULL）；
 * delivered: 私聊离线消息先传 0，上线补发后再置 1。 */
int db_msg_insert(const char *kind, const char *room, const char *sender, const char *target, const char *content, int delivered);

/* 取出 username 所有未送达的私聊（按时间升序）逐条回调，然后统一标记已送达；返回条数，出错返回 -1 */
int db_offline_flush(const char *username, db_msg_cb cb, void *ctx);

/* 取出 room 房间最近 limit 条群聊（按时间升序）逐条回调；返回条数，出错返回 -1 */
int db_history(const char *room, int limit, db_msg_cb cb, void *ctx);

#endif
