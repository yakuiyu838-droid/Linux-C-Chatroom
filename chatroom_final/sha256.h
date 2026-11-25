#ifndef SHA256_H
#define SHA256_H

#include <stddef.h>
#include <stdint.h>

/* 计算 SHA-256 摘要（FIPS 180-4 标准实现）。
 * data: 输入数据；len: 字节数；out: 必须指向 32 字节的缓冲区，输出二进制摘要。
 * 本项目用它来做「口令加盐哈希」，不存明文密码。 */
void sha256(const uint8_t *data, size_t len, uint8_t out[32]);

#endif
