/**
 * SD_MMC.h 主机侧 stub —— 只为让 host g++ 语法检查通过，签名对齐 arduino-esp32。
 * 真正的 SD 卡访问由 ESP-IDF 提供；这里只做类型声明。
 */
#ifndef ABBOT_STUB_SD_MMC_H
#define ABBOT_STUB_SD_MMC_H

#include <cstddef>
#include <cstdint>

namespace fs {

class File {
public:
    File() {}
    size_t read(uint8_t *buf, size_t size);
    size_t read(char *buf, size_t size);
    bool seek(uint32_t pos);
    size_t position();
    void close();
    operator bool() const;
};

}  // namespace fs

using fs::File;

class SDMMCFS {
public:
    File open(const char *path);
};

extern SDMMCFS SD_MMC;

#endif /* ABBOT_STUB_SD_MMC_H */
