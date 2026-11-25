#include "db.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

sqlite3 *g_db = NULL;

int db_init(const char *db_name)
{
    if (sqlite3_open(db_name, &g_db) != SQLITE_OK) return -1;

    // 并发读写时偶发 SQLITE_BUSY（database is locked），设个等待时间让 SQLite 自己重试
    sqlite3_busy_timeout(g_db, 1000);
    // WAL 模式：允许「一边写一边读」，写消息时查历史不用等写锁
    sqlite3_exec(g_db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);

    const char *sql_users =
        "CREATE TABLE IF NOT EXISTS users ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " username TEXT UNIQUE NOT NULL,"
        " pass_hash TEXT NOT NULL,"
        " salt TEXT NOT NULL,"
        " created_at INTEGER NOT NULL);";
    if (sqlite3_exec(g_db, sql_users, NULL, NULL, NULL) != SQLITE_OK) return -1;

    const char *sql_msg =
        "CREATE TABLE IF NOT EXISTS messages ("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " kind TEXT NOT NULL,"
        " room TEXT NOT NULL DEFAULT '',"
        " sender TEXT NOT NULL,"
        " target TEXT,"
        " content TEXT NOT NULL,"
        " ts INTEGER NOT NULL,"
        " delivered INTEGER NOT NULL DEFAULT 1);";
    if (sqlite3_exec(g_db, sql_msg, NULL, NULL, NULL) != SQLITE_OK) return -1;

    // 两个常用查询路径建索引：按房间拉历史、按收件人捞离线消息
    sqlite3_exec(g_db, "CREATE INDEX IF NOT EXISTS idx_msg_group ON messages(kind, room, id);", NULL, NULL, NULL);
    sqlite3_exec(g_db, "CREATE INDEX IF NOT EXISTS idx_msg_offline ON messages(kind, target, delivered);", NULL, NULL, NULL);

    return 0;
}

void db_close(void)
{
    if (g_db) { sqlite3_close(g_db); g_db = NULL; }
}

int db_user_register(const char *username, const char *pass_hash, const char *salt)
{
    const char *sql = "INSERT INTO users (username, pass_hash, salt, created_at) VALUES (?,?,?,?);";
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;

    // SQLITE_TRANSIENT：让 SQLite 自己拷贝一份，因为传入的字符串缓冲区会被复用
    sqlite3_bind_text(stmt, 1, username,  -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, pass_hash, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, salt,      -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 4, (sqlite3_int64)time(NULL));

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);

    if (rc == SQLITE_DONE) return 0;
    if (rc == SQLITE_CONSTRAINT) return 1;   // username 有 UNIQUE 约束，冲突即「已存在」
    return -1;
}

int db_user_find(const char *username, char *hash_out, int hash_cap, char *salt_out, int salt_cap)
{
    const char *sql = "SELECT pass_hash, salt FROM users WHERE username=?;";
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, username, -1, SQLITE_TRANSIENT);

    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        const char *h = (const char *)sqlite3_column_text(stmt, 0);
        const char *s = (const char *)sqlite3_column_text(stmt, 1);
        snprintf(hash_out, hash_cap, "%s", h ? h : "");
        snprintf(salt_out, salt_cap, "%s", s ? s : "");
        sqlite3_finalize(stmt);
        return 0;
    }
    sqlite3_finalize(stmt);
    if (rc == SQLITE_DONE) return 1;   // 查不到 = 用户不存在
    return -1;
}

int db_msg_insert(const char *kind, const char *room, const char *sender, const char *target, const char *content, int delivered)
{
    const char *sql =
        "INSERT INTO messages (kind, room, sender, target, content, ts, delivered)"
        " VALUES (?,?,?,?,?,?,?);";
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;

    sqlite3_bind_text(stmt, 1, kind,    -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, room,    -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, sender,  -1, SQLITE_TRANSIENT);
    if (target)
        sqlite3_bind_text(stmt, 4, target, -1, SQLITE_TRANSIENT);
    else
        sqlite3_bind_null(stmt, 4);
    sqlite3_bind_text(stmt, 5, content, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(stmt, 6, (sqlite3_int64)time(NULL));
    sqlite3_bind_int(stmt, 7, delivered);

    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return rc == SQLITE_DONE ? 0 : -1;
}

int db_offline_flush(const char *username, db_msg_cb cb, void *ctx)
{
    const char *sql =
        "SELECT sender, content FROM messages"
        " WHERE kind='private' AND target=? AND delivered=0 ORDER BY id ASC;";
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, username, -1, SQLITE_TRANSIENT);

    int count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *s = (const char *)sqlite3_column_text(stmt, 0);
        const char *c = (const char *)sqlite3_column_text(stmt, 1);
        if (cb) cb(ctx, s ? s : "", c ? c : "");
        count++;
    }
    sqlite3_finalize(stmt);

    if (count > 0) {
        // 一次性把这些离线消息标记为已送达
        const char *upd =
            "UPDATE messages SET delivered=1 WHERE kind='private' AND target=? AND delivered=0;";
        sqlite3_stmt *u;
        if (sqlite3_prepare_v2(g_db, upd, -1, &u, NULL) == SQLITE_OK) {
            sqlite3_bind_text(u, 1, username, -1, SQLITE_TRANSIENT);
            sqlite3_step(u);
            sqlite3_finalize(u);
        }
    }
    return count;
}

int db_history(const char *room, int limit, db_msg_cb cb, void *ctx)
{
    // 子查询先取「最近 limit 条」，外层再按 id 升序，实现「从旧到新」的展示顺序
    const char *sql =
        "SELECT sender, content FROM ("
        " SELECT id, sender, content FROM messages"
        " WHERE kind='group' AND room=? ORDER BY id DESC LIMIT ?"
        ") ORDER BY id ASC;";
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
    sqlite3_bind_text(stmt, 1, room, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int(stmt, 2, limit);

    int count = 0;
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *s = (const char *)sqlite3_column_text(stmt, 0);
        const char *c = (const char *)sqlite3_column_text(stmt, 1);
        if (cb) cb(ctx, s ? s : "", c ? c : "");
        count++;
    }
    sqlite3_finalize(stmt);
    return count;
}
