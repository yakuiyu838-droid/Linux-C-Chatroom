#!/usr/bin/env python3
"""
Linux-C-Chatroom 压测脚本

用法:
    python3 bench/benchmark.py --clients 200 --messages 5
    python3 bench/benchmark.py --host 127.0.0.1 --port 6666 --clients 500 --messages 10

说明:
    - 每个客户端连接后先发 /reg 注册登录，再发若干条群聊消息
    - 每次运行用随机会话后缀生成不同用户名，避免重复注册冲突
    - 结束后统计连接数、收发消息数、总耗时和吞吐
    - 只依赖 Python3 标准库（socket / threading / time / argparse）
"""

import socket
import threading
import time
import argparse
import random
import string

received_count = 0
lock = threading.Lock()


def run_client(idx, host, port, messages, failures, session):
    """单个压测客户端：连接 -> 注册登录 -> 发消息 -> 统计收到多少条广播。"""
    global received_count
    try:
        s = socket.create_connection((host, port), timeout=5)
        s.sendall(("/reg %s_%d pass1234\n" % (session, idx)).encode())
        # 稍等，确保服务端完成注册登录后再发消息，避免消息被当成未登录丢弃
        time.sleep(0.05)
        for m in range(messages):
            s.sendall(("hello from %s_%d msg %d\n" % (session, idx, m)).encode())

        # 读一小段时间，统计这个客户端实际收到了多少条广播
        s.settimeout(1.0)
        local = 0
        try:
            while True:
                data = s.recv(4096)
                if not data:
                    break
                local += data.count(b"\n")
        except socket.timeout:
            pass

        with lock:
            received_count += local
        s.close()
    except Exception as e:
        with lock:
            failures.append((idx, str(e)))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=6666)
    ap.add_argument("--clients", type=int, default=200)
    ap.add_argument("--messages", type=int, default=5)
    args = ap.parse_args()

    session = ''.join(random.choices(string.ascii_lowercase, k=6))
    print("开始压测：%d 个客户端 x 每个 %d 条消息 (会话 %s) ..." % (args.clients, args.messages, session))
    start = time.time()
    threads = []
    failures = []
    for i in range(args.clients):
        t = threading.Thread(target=run_client,
                             args=(i, args.host, args.port, args.messages, failures, session))
        t.start()
        threads.append(t)
    for t in threads:
        t.join()
    elapsed = time.time() - start

    print("=" * 50)
    print("压测结果")
    print("=" * 50)
    print("客户端总数        : %d" % args.clients)
    print("成功连接          : %d" % (args.clients - len(failures)))
    print("失败连接          : %d" % len(failures))
    print("客户端收到消息总数: %d" % received_count)
    print("总耗时            : %.2f 秒" % elapsed)
    if elapsed > 0:
        print("连接吞吐          : %.1f 连接/秒" % (args.clients / elapsed))
    if failures:
        print("\n前 5 个失败样例:")
        for idx, e in failures[:5]:
            print("  %s_%d: %s" % (session, idx, e))
    print("=" * 50)


if __name__ == "__main__":
    main()
