# 编译器与编译选项
CC = gcc
# 用 gnu11 而不是 c11：本项目用到 epoll/pthread 等 Linux/POSIX 接口，
# 纯 c11 会把这些接口藏起来导致隐式声明报错（gcc 14+ 直接报 error）
CFLAGS = -Wall -Wextra -g -std=gnu11 -Ichatroom_final -Ithird_party
LDLIBS = -lm   # SQLite amalgamation 可能用到数学函数

# 目标文件
SERVER_TARGET = server
CLIENT_TARGET = client

# 源文件路径
SRC_DIR = chatroom_final
TP_DIR  = third_party
SERVER_SRCS = $(SRC_DIR)/server_epoll_whisper.c $(SRC_DIR)/Socket_server_init.c \
              $(SRC_DIR)/db.c $(SRC_DIR)/sha256.c $(TP_DIR)/sqlite3.c
CLIENT_SRCS = $(SRC_DIR)/client_m3.c $(SRC_DIR)/Socket_client_init.c

# 默认目标：编译服务端和客户端
all: $(SERVER_TARGET) $(CLIENT_TARGET)

# 编译服务端（含 SQLite 持久化层 + SHA-256 哈希）
$(SERVER_TARGET): $(SERVER_SRCS)
	$(CC) $(CFLAGS) $^ -o $@ $(LDLIBS)

# 编译客户端（注意：只有客户端需要 -pthread）
$(CLIENT_TARGET): $(CLIENT_SRCS)
	$(CC) $(CFLAGS) $^ -o $@ -pthread

# 压测：默认起 200 个并发客户端，每个发 5 条消息（需先启动 ./server）
bench:
	python3 bench/benchmark.py --clients 200 --messages 5

# 清理编译产物与数据库文件
clean:
	rm -f $(SERVER_TARGET) $(CLIENT_TARGET) chatroom.db chatroom.db-wal chatroom.db-shm

# 声明伪目标，防止同名文件冲突
.PHONY: all clean bench
