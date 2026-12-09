/*
 * mbedtls/sha256.h —— **host 渲染器专用的最小桩**
 *
 * 为什么需要它:
 *   固件的 include/ota_client.h 里有一行 `#include <mbedtls/sha256.h>`，
 *   用来声明 SHA-256 上下文类型（ota_sha_stream_t 的成员）。
 *   ui_ota_page.cpp / host_stubs.cpp 都会拉进 ota_client.h，
 *   于是 host 编译链里就出现了 <mbedtls/sha256.h>。
 *
 *   真实 mbedtls 是**系统包**（libmbedtls-dev）。开发机碰巧装了它，编译就过；
 *   CI runner 没装 —— 门禁会因为「这台机器装了什么」而不是「代码对不对」变红。
 *   那种依赖是假的，��能靠「CI 里也装一下」来补：装了就等于把门禁的成败
 *   继续绑在环境上，而且 mbedtls 2.x / 3.x 的 API 还不一样。
 *
 * 这里给的是**只含类型的桩**:
 *   - host 渲染器只需要这个类型能编译（结构体成员）；
 *   - host 构建**不编译** src/net/ota_client.c，也不调用任何 mbedtls 函数
 *     （host 渲染器不碰 OTA 校验），所以不需要真实实现。
 *   - 若将来真要把 ota_client.c 编进 host，这里会立刻链接失败
 *     （mbedtls_sha256_init 等符号不存在）—— 响亮地失败，而不是静默算错。
 *
 * 桩放在 test/host_render/stubs/ 而不是 test/host_stubs/：
 *   后者被 host_check_arduino.sh 和 CI 的向量测试共用，那些要**真实** mbedtls
 *   （test_ota.c 链接 -lmbedtls）。桩放那儿会盖掉真头，把真实测试搞坏。
 *   独立目录只被 test/host_render/build.sh 的 -I 引入，作用范围最小。
 */
#ifndef ABBOT_HOST_STUB_MBEDTLS_SHA256_H
#define ABBOT_HOST_STUB_MBEDTLS_SHA256_H

#include <stddef.h>
#include <stdint.h>

/*
 * 上下文类型。字段内容无意义 —— host 侧没有任何代码读它。
 * 保留一块足够大的 opaque 空间，避免万一有代码按值拷贝时长度不够。
 */
typedef struct {
    uint8_t opaque[128];
} mbedtls_sha256_context;

#endif /* ABBOT_HOST_STUB_MBEDTLS_SHA256_H */
