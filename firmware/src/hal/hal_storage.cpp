/**
 * hal_storage.cpp —— TF 卡存储（SD_MMC 1-Bit）
 *
 * 契约: abbot/doc/02 §3.5（挂载 / 降级 / 空间回收）+ doc/04 §2.1（目录树）
 *       + doc/04 §2.3（防掉电原子写入四步）
 *
 * 关键约束：
 * - 引脚顺序 SD_MMC.setPins(CLK, CMD, D0) —— CLK 在前（doc/02 §3.5 强制）
 * - 1-Bit 模式挂载
 * - 掉卡不崩溃：返回 HAL_ERR_UNSUPPORTED，上层切「纯在线阅后即焚模式」
 * - 写入走四步原子替换：.tmp → flush → 校验长度 → .bak → 重命名
 * - 剩余空间低于 100MB 时**回收**（2026-12-12 自查 M4 已实现）：
 *   策略在 src/hal/storage_reclaim.c（纯 C，主机侧可单测）：
 *   缓存与 .tmp 残留按 mtime 升序整份删除，错题日志截尾保留最近 64KB；
 *   学习进度 / 书签 / 配网档案 / 下载内容**一律不动**。
 * - 回收后仍写不下 → 返回 HAL_ERR_NO_SPACE，由 UI 上报「空间不足」
 *   （以前是静默失败：学习进度 / 书签悄悄丢，用户毫无感知）
 */
#include <Arduino.h>
#include <SD_MMC.h>
#include <sys/stat.h>
#include <string.h>

#include "board_config.h"
#include "hal_interfaces.h"
#include "hal_shared.h"
#include <esp_heap_caps.h>
#include "storage_reclaim.h"

static const char *TAG = "hal_storage";

/* 卡片维护标志：格式化 / 清空 / 恢复出厂期间为 true。
 * 音频任务播 TTS 时会自己开卡读 /cache 的 wav（不经存储队列），
 * 维护期间那把 File 句柄会当场失效 -> 崩溃。详见 hal_interfaces.h 的说明。
 * （定义提前到这里：低空间回收要在 atomic_write 之前用它做护栏。）
 */
static volatile bool g_card_maintenance = false;

/* SDMMC 连续块预留（见 hal_storage_init_and_scaffold 里的说明）。 */
static void *s_sdmmc_guard = NULL;

/* 前置声明：回收要删 /cache 下的 wav，而音频任务可能正开着它播 -> 先等它播完。 */
static void hal_storage_wait_audio_idle(void);
/* 前置声明：启动清扫（实现在回收收集器旁边）。 */
static void hal_storage_sweep_junk(void);

/* doc/04 §2.1 标准目录树 */
static const char *kDirs[] = {
    "/config",
    "/subjects",
    "/books",
    "/records",
    "/cache",
    "/logs",
};

/* 空白卡自愈：缺失时创建的核心文件（doc/04 §2.1） */
typedef struct {
    const char *path;
    const char *content;
} kDefaultFile;

static const kDefaultFile kDefaultFiles[] = {
    {"/config/profile.json", "{\n  \"schema_version\": 1,\n  \"edu_stage\": \"JUNIOR\",\n  \"enrollment_year\": 2026,\n  \"daily_quota\": 10,\n  \"quota_used_count\": 0,\n  \"volume_level\": 3,\n  \"brightness_level\": 3\n}\n"},
    {"/config/schedule.json", "{\n  \"lessons\": []\n}\n"},
    {"/subjects/manifest.json", "{\n  \"packs\": []\n}\n"},
    {"/records/progress.json", "{\n  \"cards\": {}\n}\n"},
    {"/records/card_pos.json", "{}\n"},
    {"/records/mistakes.jsonl", ""},
    {"/records/bookmarks.json", "{\n  \"books\": {}\n}\n"},
    {"/cache/weather.json", "{}\n"},
    {"/logs/crash.log", ""},
};

/* ---------- 底层工具 ---------- */

/**
 * 剥离路径前缀，返回纯文件名。
 * ESP32 Arduino SD_MMC 在不同版本下 entry.name() 可能返回 "/books/a.txt"
 * 或 "a.txt"，统一取最后一个 '/' 之后的部分，避免上层拼接出重复路径。
 */
static const char *entry_basename(const char *raw)
{
    if (raw == NULL) {
        return "";
    }
    const char *slash = strrchr(raw, '/');
    return (slash != NULL) ? (slash + 1) : raw;
}

/* TF 卡读写回环自检 —— 挂载后立刻验「这张卡到底能不能读」。
 *
 * 为什么必须有：SD_MMC.begin() 的频率参数默认是 BOARD_MAX_SDMMC_FREQ（ESP32-S3 上 40MHz），
 * 1bit 总线上这是超速运行。症状极具迷惑性：卡能认出来（card=30GB）、scaffold 写得进去，
 * 但之后所有读都报 sdmmc_read_blocks failed (0x101 地址错)，连 FAT 表都读不出来 →
 * open() 报 no permits for creation。所以「能挂上」不等于「能用」，必须写一段再读回来比对。
 */
static bool hal_storage_sd_rw_probe(void)
{
    const char *probe = "/.sdprobe";
    uint8_t wbuf[64];
    uint8_t rbuf[64];
    for (size_t i = 0; i < sizeof(wbuf); i++) {
        wbuf[i] = (uint8_t)(0xA5 ^ i);
    }
    File f = SD_MMC.open(probe, FILE_WRITE);
    if (!f) {
        return false;
    }
    size_t w = f.write(wbuf, sizeof(wbuf));
    f.close();
    if (w != sizeof(wbuf)) {
        SD_MMC.remove(probe);
        return false;
    }
    File r = SD_MMC.open(probe, FILE_READ);
    if (!r) {
        return false;
    }
    size_t n = r.read(rbuf, sizeof(rbuf));
    r.close();
    SD_MMC.remove(probe);
    return n == sizeof(rbuf) && memcmp(wbuf, rbuf, sizeof(wbuf)) == 0;
}

static bool path_exists(const char *path)
{
    if (path == NULL || path[0] == 0) {
        return false;
    }
    /* 用 stat 判存在：SD_MMC.open 探测缺失文件会刷 E 日志（no permits for creation） */
    char full[160];
    snprintf(full, sizeof full, "/sdcard%s", path);
    struct stat st;
    return stat(full, &st) == 0;
}

static bool ensure_dir(const char *path)
{
    if (path_exists(path)) {
        return true;
    }
    if (!SD_MMC.mkdir(path)) {
        /* 已存在（并发或父目录刚建）不算失败 */
        return path_exists(path);
    }
    return true;
}

static bool remove_if_exists(const char *path)
{
    if (!path_exists(path)) {
        return true;
    }
    return SD_MMC.remove(path);
}

/* 目录内文件总字节数（递归，够用于空间判断） */
static uint64_t dir_usage(const char *dir_path, int depth)
{
    uint64_t total = 0;
    if (depth > 4) {
        return 0;
    }
    File dir = SD_MMC.open(dir_path);
    if (!dir) {
        return 0;
    }
    for (;;) {
        File entry = dir.openNextFile();
        if (!entry) {
            break;
        }
        String raw = entry.name();
        const char *name = entry_basename(raw.c_str());
        if (name[0] != '\0' && strcmp(name, ".") != 0 && strcmp(name, "..") != 0) {
            if (entry.isDirectory()) {
                String sub = String(dir_path) + "/" + name;
                total += dir_usage(sub.c_str(), depth + 1);
            } else {
                total += entry.size();
            }
        }
        entry.close();
    }
    dir.close();
    return total;
}

/* ---------- 挂载与自愈 ---------- */

hal_status_t hal_storage_init_and_scaffold(void)
{
    /* 引脚顺序：CLK 在前，CMD 在后（doc/02 §3.5） */
    /* 引脚顺序：CLK 在前，CMD 在后（doc/02 §3.5） */
    SD_MMC.setPins(TF_PIN_CLK, TF_PIN_CMD, TF_PIN_D0);
    /* Arduino-ESP32 2.0.x 的签名：
     *   begin(mountpoint, mode1bit, format_if_mount_failed, sdmmc_frequency, maxOpenFiles)
     * 之前只传了前两个 → 频率走默认 BOARD_MAX_SDMMC_FREQ（ESP32-S3 上 40MHz），
     * 1bit 总线超速 → 卡认得到、写得进去、之后读全挂（0x101 地址错）。
     * 现在按 20 → 10 → 4MHz 逐级试，用读写回环自检挑出真能用的那个。
     * （硬件侧建议：CMD/DATA 各加 10k 上拉 —— 板载 SD 槽常常没有。） */
    static const int kSdFreqs[3] = {20000000, 10000000, 4000000};
    bool mounted = false;
    for (int i = 0; i < 3; i++) {
        if (!SD_MMC.begin("/sdcard", /* mode1bit = */ true,
                          /* format_if_mount_failed = */ false, kSdFreqs[i])) {
            Serial.printf("[%s] SD_MMC mount FAILED @ %dMHz\n", TAG, kSdFreqs[i]);
            continue;
        }
        if (hal_storage_sd_rw_probe()) {
            Serial.printf("[%s] mounted, card=%uMB, sdclk=%dMHz (读写自检通过)\n",
                         TAG, (unsigned)(SD_MMC.cardSize() / (1024 * 1024)), kSdFreqs[i] / 1000000);
            mounted = true;
            break;
        }
        Serial.printf("[%s] SD_MMC @ %dMHz 读写自检失败，降频重试\n", TAG, kSdFreqs[i]);
        SD_MMC.end();
    }
    if (!mounted) {
        Serial.printf("[%s] SD_MMC 挂载失败 —— 切纯在线阅后即焚模式\n", TAG);
        return HAL_ERR_UNSUPPORTED;
    }

    for (size_t i = 0; i < sizeof(kDirs) / sizeof(kDirs[0]); i++) {
        ensure_dir(kDirs[i]);
    }
    for (size_t i = 0; i < sizeof(kDefaultFiles) / sizeof(kDefaultFiles[0]); i++) {
        if (!path_exists(kDefaultFiles[i].path)) {
            hal_storage_atomic_write_text(kDefaultFiles[i].path, kDefaultFiles[i].content,
                                          (uint32_t)strlen(kDefaultFiles[i].content));
        }
    }
    /*
     * 2026-12-13 黑屏复盘（承重保险）：
     *
     * 真机故障链是「内部 RAM 被切成碎片 → largest_free_block=0 → FatFs 的
     * sector buffer 落 PSRAM → SDMMC DMA 不收 PSRAM 地址 → 读盘全灭」。
     *
     * 上面已做的两件事（LVGL 改走 PSRAM、砍队列长度）是**从源头止血**。
     * 这里再加一道「预先占住」：刚挂载完、内存还干净的时候，先拿一块
     * 连续的内部 RAM 不放 —— 相当于把这一块**锁在堆的顶部**，后续的
     * 小分配只能在剩下的区域里切，不会再把它切碎。
     *
     * 为什么不现在就直接给 FatFs 用：FatFs 的窗口缓冲由驱动层按需 malloc，
     * 我们拿不到它的申请点。这里的作用是「减少可被切碎的碎片空间 + 如果
     * 以后需要可以在 free 后立刻给别的模块」，属于低成本保险。
     *
     * 失败也不报错 —— 只是没拿到保险，不影响功能。
     */
    /* 2026-12-16：不再预留这 8KB 保险块 —— 内部 RAM 现在要留给摄像头的 32KB guard
     * （进拍照页时 esp_camera_init 要 30720 字节连续块，见 hal_camera.cpp）。
     * 这块保险本来只是「把堆顶部锁住减少碎片」的锦上添花，撤掉不影响功能。 */

    hal_storage_sweep_junk();

    Serial.printf("[%s] scaffold done, /records usage=%llu\n", TAG,
                  (unsigned long long)dir_usage("/records", 0));
    return HAL_OK;
}

bool hal_storage_is_mounted(void)
{
    return SD_MMC.cardType() != CARD_NONE;
}

/* ---------- 读 ---------- */

/*
 * 打开文件；打不开时尝试 .bak 自愈（doc/04 §2.3）。
 *
 * 为什么必须是**统一入口**：原子写是「正式文件改名 .bak → 写 .tmp → .tmp 改名正式文件」
 * 三步，掉电可能正好落在两步之间 —— 那时正式文件不存在、只剩 .bak。
 * 以前只有 read_text 带这个自愈，**正文分页（read_range）、目录列举（list_files）、
 * 取大小（get_file_size）都没有** → 掉电后打开的书是空白页，而且**不会自愈**。
 */
static bool path_ends_with_str(const char *path, const char *suf)
{
    size_t lp = strlen(path);
    size_t ls = strlen(suf);
    return ls <= lp && strcmp(path + (lp - ls), suf) == 0;
}

static File hal_storage_open_with_bak(const char *path)
{
    if (path == NULL) {
        return File();
    }
    File f = SD_MMC.open(path);
    if (f) {
        return f;
    }
    /* 本身就是 .bak（UI 自愈会直接读 .bak）：别再拼一层 .bak.bak */
    if (path_ends_with_str(path, ".bak")) {
        return f;
    }
    String bak = String(path) + ".bak";
    if (path_exists(bak.c_str()) && SD_MMC.rename(bak.c_str(), path)) {
        f = SD_MMC.open(path);
    }
    return f;
}

hal_status_t hal_storage_get_file_size(const char *path, uint32_t *out_size)
{
    if (path == NULL || out_size == NULL) {
        return HAL_ERR_INVALID;
    }
    File f = hal_storage_open_with_bak(path);
    if (!f) {
        return HAL_ERR_NOT_FOUND;
    }
    *out_size = (uint32_t)f.size();
    f.close();
    return HAL_OK;
}

hal_status_t hal_storage_read_range(const char *path, uint32_t offset,
                                    uint8_t *buf, uint32_t len, uint32_t *out_read)
{
    if (path == NULL || buf == NULL) {
        return HAL_ERR_INVALID;
    }
    File f = hal_storage_open_with_bak(path);
    if (!f) {
        return HAL_ERR_NOT_FOUND;
    }
    if (!f.seek(offset)) {
        f.close();
        return HAL_ERR_IO;
    }
    size_t n = f.read(buf, len);
    f.close();
    if (out_read != NULL) {
        *out_read = (uint32_t)n;
    }
    return (n > 0) ? HAL_OK : HAL_ERR_IO;
}

hal_status_t hal_storage_read_text(const char *path, char *buf, uint32_t max_len, uint32_t *out_len)
{
    if (path == NULL || buf == NULL || max_len == 0) {
        return HAL_ERR_INVALID;
    }
    File f = hal_storage_open_with_bak(path);
    if (!f) {
        /* 打开失败时把内部堆余量打出来：FatFs 的窗口缓冲走 malloc，
         * 内部 RAM 不足时会落到 PSRAM，SDMMC 的 DMA 不接受 PSRAM 地址
         * → sdmmc_read_blocks failed (257=ESP_ERR_INVALID_ARG)。
         * 这个数字能直接判定是不是这个原因。 */
        Serial.printf("[%s] open FAILED %s | internal_free=%u largest=%u psram_free=%u\n",
                      "hal_storage", path,
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                      (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        return HAL_ERR_NOT_FOUND;
    }
    size_t n = f.read((uint8_t *)buf, max_len - 1);
    f.close();
    buf[n] = '\0';
    if (out_len != NULL) {
        *out_len = (uint32_t)n;
    }
    return HAL_OK;
}

hal_status_t hal_storage_list_files(const char *dir_path, void (*cb)(const char *, void *), void *ctx)
{
    if (dir_path == NULL || cb == NULL) {
        return HAL_ERR_INVALID;
    }
    File dir = SD_MMC.open(dir_path);
    if (!dir) {
        return HAL_ERR_NOT_FOUND;
    }
    for (;;) {
        File entry = dir.openNextFile();
        if (!entry) {
            break;
        }
        String raw = entry.name();
        const char *name = entry_basename(raw.c_str());
        if (name[0] != '\0' && strcmp(name, ".") != 0 && strcmp(name, "..") != 0) {
            cb(name, ctx);
        }
        entry.close();
    }
    dir.close();
    return HAL_OK;
}

hal_status_t hal_storage_delete_file(const char *path)
{
    if (path == NULL) {
        return HAL_ERR_INVALID;
    }
    return remove_if_exists(path) ? HAL_OK : HAL_ERR_IO;
}

hal_status_t hal_storage_delete_dir(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return HAL_ERR_INVALID;
    }
    /* 递归删目录：SD_MMC.remove() 只能删**空**目录，
       学科包目录（/subjects/<pack_id>/）里有 meta.json / index.idx /
       cards.enc / source.json 四个文件 —— 不先删文件，目录永远删不掉。 */
    File dir = SD_MMC.open(path);
    if (!dir) {
        return HAL_ERR_NOT_FOUND;
    }
    for (;;) {
        File entry = dir.openNextFile();
        if (!entry) {
            break;
        }
        String raw = entry.name();
        const char *name = entry_basename(raw.c_str());
        bool is_dir = entry.isDirectory();
        entry.close();
        if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        String sub = String(path) + "/" + name;
        if (is_dir) {
            hal_storage_delete_dir(sub.c_str());
        } else {
            SD_MMC.remove(sub.c_str());
        }
    }
    dir.close();
    return SD_MMC.remove(path) ? HAL_OK : HAL_ERR_IO;
}

hal_status_t hal_storage_get_dir_usage(const char *dir_path, uint64_t *out_bytes)
{
    if (dir_path == NULL || out_bytes == NULL) {
        return HAL_ERR_INVALID;
    }
    *out_bytes = dir_usage(dir_path, 0);
    return HAL_OK;
}

hal_status_t hal_storage_get_file_mtime(const char *path, uint32_t *out_epoch)
{
    if (path == NULL || out_epoch == NULL) {
        return HAL_ERR_INVALID;
    }
    File f = SD_MMC.open(path);
    if (!f) {
        return HAL_ERR_NOT_FOUND;
    }
    *out_epoch = (uint32_t)f.getLastWrite();
    f.close();
    return HAL_OK;
}

/* ---------- 写（原子四步，doc/04 §2.3） ---------- */

/* ---------- 低空间回收（2026-12-12 自查 M4） ---------- */

/* 回收候选表：静态数组，不占栈（固件主任务栈只有 4KB）。 */
static storage_reclaim_item_t s_reclaim_items[STORAGE_RECLAIM_MAX_ITEMS];

/** 卡上剩余字节数；没挂卡返回 0。 */
static uint64_t storage_free_bytes(void)
{
    uint64_t total = SD_MMC.totalBytes();
    if (total == 0) {
        return 0;
    }
    uint64_t used = SD_MMC.usedBytes();
    return (used < total) ? (total - used) : 0;
}

/**
 * 递归收集「可回收」的候选文件（只收 DELETE / TRIM 两类，KEEP 直接跳过）。
 * depth 0 = 只看这一层。
 */
/* ---------- 启动清扫：残留 .tmp / 过期 .bak / 旧语音缓存 ----------
 *
 * 为什么要有这一步：原子写掉电会留下 <file>.tmp（半截文件），成功后还会留着
 * <file>.bak（上一版）。它们平时只在「空间不足回收」时才被顺带删，于是卡上
 * 越攒越多，用户看到一堆 .tmp 觉得莫名其妙。
 *
 * 启动时（scaffold 完成、还没有任何写者）统一清一次：
 *   - 所有 *.tmp —— 纯垃圾（正式文件还在 / 缺失时已由自愈逻辑补好）；
 *   - 与正式文件同名的 *.bak —— 正式文件在，兜底那份就没用了；
 *   - /cache/tts 下的文件 —— 语音改为边下边播后不再落盘，这个目录整体退役；
 *   - /cache/voice_tmp.wav —— 旧语音临时文件（AUDIO_TMP_PATH）。
 */
static int s_sweep_removed = 0;

static bool path_ends_with(const char *path, const char *suffix)
{
    size_t lp = strlen(path);
    size_t ls = strlen(suffix);
    return ls <= lp && strcmp(path + (lp - ls), suffix) == 0;
}

static void sweep_junk_dir(const char *dir_path, int depth)
{
    File dir = SD_MMC.open(dir_path);
    if (!dir) {
        return;
    }
    for (;;) {
        File entry = dir.openNextFile();
        if (!entry) {
            break;
        }
        String raw = entry.name();
        const char *name = entry_basename(raw.c_str());
        bool is_dir = entry.isDirectory();
        entry.close();
        if (name[0] == 0 || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        String full = String(dir_path);
        size_t plen = strlen(dir_path);
        if (plen == 0 || dir_path[plen - 1] != '/') {
            full += "/";
        }
        full += name;
        if (is_dir) {
            if (depth > 0) {
                sweep_junk_dir(full.c_str(), depth - 1);
            }
            continue;
        }
        const char *p = full.c_str();
        bool main_exists = false;
        if (path_ends_with(p, ".bak")) {
            String main_path(full.substring(0, full.length() - 4));
            main_exists = path_exists(main_path.c_str());
        }
        bool junk = storage_reclaim_boot_junk(p, main_exists);
        if (junk && SD_MMC.remove(p)) {
            s_sweep_removed++;
            Serial.printf("[%s] 清扫删除 %s\n", TAG, p);
        }
    }
    dir.close();
}

/** 启动清扫（幂等；只在 scaffold 之后、其它写者之前调一次）。 */
static void hal_storage_sweep_junk(void)
{
    if (g_card_maintenance) {
        return;
    }
    s_sweep_removed = 0;
    sweep_junk_dir("/", 3);
    if (path_exists("/cache/tts")) { /* 已退役；空了才删得掉（先判存在，避免 rmdir E 日志） */
        SD_MMC.rmdir("/cache/tts");
    }
    if (s_sweep_removed > 0) {
        Serial.printf("[%s] 启动清扫：删除 %d 个残留文件\n", TAG, s_sweep_removed);
    }
}

static void reclaim_collect(const char *dir_path, int depth)
{
    File dir = SD_MMC.open(dir_path);
    if (!dir) {
        return;
    }
    for (;;) {
        File entry = dir.openNextFile();
        if (!entry) {
            break;
        }
        String raw = entry.name();
        const char *name = entry_basename(raw.c_str());
        bool is_dir = entry.isDirectory();
        uint32_t size = (uint32_t)entry.size();
        uint32_t mtime = (uint32_t)entry.getLastWrite();
        entry.close();
        if (name[0] == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
            continue;
        }
        String full = String(dir_path);
        /* 拼路径：末尾没有 / 才补 —— 不用 endsWith（桩里没有，真机有，
         * 但没必要赌 —— 直接看末字符更直白）。 */
        size_t plen = strlen(dir_path);
        if (plen == 0 || dir_path[plen - 1] != '/') {
            full += "/";
        }
        full += name;
        if (is_dir) {
            if (depth > 0) {
                reclaim_collect(full.c_str(), depth - 1);
            }
            continue;
        }
        storage_reclaim_class_t cls = storage_reclaim_classify(full.c_str());
        if (cls == STORAGE_RECLAIM_KEEP) {
            continue;
        }
        for (int i = 0; i < STORAGE_RECLAIM_MAX_ITEMS; i++) {
            if (s_reclaim_items[i].path[0] == '\0') {
                strncpy(s_reclaim_items[i].path, full.c_str(),
                        sizeof(s_reclaim_items[i].path) - 1);
                s_reclaim_items[i].size = size;
                s_reclaim_items[i].mtime = mtime;
                s_reclaim_items[i].cls = (uint8_t)cls;
                break;
            }
        }
    }
    dir.close();
}

/**
 * 日志截尾：保留最近 keep_bytes 字节，且**从整行开头开始**
 * （半行 JSON 留着会让上层解析出错）。返回释放的字节数。
 *
 * 全程**分块流式**（块大小 512B）：不把尾巴整块读进内存 ——
 * ESP32 内部堆只有几百 KB，一次读 64KB+ 会把堆打穿。
 */
/* 截尾用的分块缓冲：静态，不占栈。 */
static uint8_t s_trim_buf[512];

static uint64_t reclaim_trim_file(const char *path, uint32_t keep_bytes)
{
    File f = SD_MMC.open(path, FILE_READ);
    if (!f) {
        return 0;
    }
    uint32_t size = (uint32_t)f.size();
    if (size <= keep_bytes) {
        f.close();
        return 0;
    }

    /*
     * 找切点 cut：保留区从 cut 开始，且 cut 必须落在**行首**。
     * 理想切点 = size - keep_bytes（保留最近 keep_bytes 字节）。
     *   - 理想切点正好在行首（前一字节是 '\n'）→ 就用它；
     *   - 否则往后找下一个换行（丢掉开头那半行）；
     *   - 往后找不到 → 说明最后一条记录比 keep_bytes 还大 → 往前找上一个换行，
     *     宁可多留（留整条记录），也不能把最后一条记录弄成残行。
     */
    uint32_t ideal = size - keep_bytes;
    uint32_t cut = ideal;
    bool found = false;

    if (ideal > 0 && f.seek(ideal - 1) && f.read(s_trim_buf, 1) == 1 &&
        s_trim_buf[0] == (uint8_t)'\n') {
        cut = ideal; /* 正好行首 */
        found = true;
    }
    if (!found) {
        /* 往后找换行 */
        uint32_t pos = ideal;
        while (pos < size) {
            uint32_t want = (size - pos > (uint32_t)sizeof(s_trim_buf))
                                ? (uint32_t)sizeof(s_trim_buf)
                                : (size - pos);
            if (!f.seek(pos)) {
                break;
            }
            int got = f.read(s_trim_buf, want);
            if (got <= 0) {
                break;
            }
            uint32_t nl = storage_reclaim_line_start((const char *)s_trim_buf, (uint32_t)got);
            if (nl < (uint32_t)got) {
                cut = pos + nl;
                found = true;
                break;
            }
            pos += (uint32_t)got;
        }
    }
    if (!found) {
        /* 往前找上一个换行：保留整条最后记录（可能比 keep_bytes 还大）。 */
        uint32_t pos = ideal;
        while (pos > 0) {
            uint32_t back = (pos > (uint32_t)sizeof(s_trim_buf))
                                ? (uint32_t)sizeof(s_trim_buf)
                                : pos;
            uint32_t start = pos - back;
            if (!f.seek(start)) {
                break;
            }
            int got = f.read(s_trim_buf, back);
            if (got <= 0) {
                break;
            }
            for (int i = got - 1; i >= 0; i--) {
                if (s_trim_buf[i] == (uint8_t)'\n') {
                    cut = start + (uint32_t)i + 1u;
                    found = true;
                    break;
                }
            }
            if (found) {
                break;
            }
            pos = start;
        }
    }
    if (!found) {
        f.close();
        return 0; /* 整段没有换行 → 无从对齐，不动它 */
    }

    uint32_t keep_len = size - cut;

    /* 分块把 [cut, size) 拷到临时文件。 */
    String tmp = String(path) + ".tmp";
    File w = SD_MMC.open(tmp.c_str(), FILE_WRITE);
    if (!w) {
        f.close();
        return 0;
    }
    uint32_t copied = 0;
    if (f.seek(cut)) {
        while (copied < keep_len) {
            uint32_t want = (keep_len - copied > (uint32_t)sizeof(s_trim_buf))
                                ? (uint32_t)sizeof(s_trim_buf)
                                : (keep_len - copied);
            int got = f.read(s_trim_buf, want);
            if (got <= 0) {
                break;
            }
            size_t wn = w.write(s_trim_buf, (size_t)got);
            if (wn != (size_t)got) {
                break;
            }
            copied += (uint32_t)got;
        }
    }
    w.flush();
    w.close();
    f.close();
    if (copied != keep_len) {
        SD_MMC.remove(tmp.c_str());
        return 0;
    }
    if (!SD_MMC.rename(tmp.c_str(), path)) {
        SD_MMC.remove(tmp.c_str());
        return 0;
    }
    return (uint64_t)cut;
}

/**
 * 执行回收。
 *
 * 顺序：**先删**（缓存、.tmp 残留 —— 纯垃圾，最安全），**再截尾**（日志）。
 * 学习进度 / 书签 / 配网档案 / 下载的书与学科包**永远不动**
 * （策略在 storage_reclaim.c 里定死，这里只是执行者）。
 *
 * @param need_bytes 希望至少腾出多少字节
 * @return 实际释放的字节数
 */
static uint64_t hal_storage_reclaim(uint64_t need_bytes)
{
    if (g_card_maintenance || SD_MMC.totalBytes() == 0) {
        return 0;
    }
    for (int i = 0; i < STORAGE_RECLAIM_MAX_ITEMS; i++) {
        s_reclaim_items[i].path[0] = '\0';
    }

    /*
     * 音频任务可能正开着 /cache 里的 wav 在播 -> 删了会踩它的 File 句柄。
     *
     * 只**短等** 200ms（不等满 2 秒：回收跑在存储任务里，堵太久会让 UI 的
     * 1500ms 超时全部失败）。还没播完就跳过 .wav（下面删的时候判断），
     * 其余文件（.tmp / 天气缓存）与播放无关，照删。
     */
    {
        uint32_t t0 = millis();
        while (hal_audio_is_busy() && (uint32_t)(millis() - t0) < 200u) {
            delay(20);
        }
    }

    reclaim_collect("/cache", 2);
    reclaim_collect("/records", 1);
    reclaim_collect("/logs", 1);
    reclaim_collect("/", 0); /* 根目录下的 .tmp 残留 */

    int count = 0;
    for (int i = 0; i < STORAGE_RECLAIM_MAX_ITEMS; i++) {
        if (s_reclaim_items[i].path[0] != '\0') {
            count++;
        }
    }
    if (count == 0) {
        return 0;
    }
    storage_reclaim_sort_oldest_first(s_reclaim_items, count);

    uint64_t freed = 0;
    int idx[STORAGE_RECLAIM_MAX_ITEMS];
    int n = storage_reclaim_plan(s_reclaim_items, count, need_bytes, idx,
                                 STORAGE_RECLAIM_MAX_ITEMS);
    for (int i = 0; i < n; i++) {
        const char *p = s_reclaim_items[idx[i]].path;
        uint32_t sz = s_reclaim_items[idx[i]].size;
        /* 正在播的音频：句柄还被音频任务握着，删了会踩它 —— 跳过。 */
        if (hal_audio_is_busy() && strstr(p, ".wav") != NULL) {
            continue;
        }
        if (SD_MMC.remove(p)) {
            freed += sz;
            Serial.printf("[%s] 回收删除 %s (%uB)\n", TAG, p, (unsigned)sz);
        }
    }
    /* 还不够 -> 截尾日志（错题记录保留最近的，丢掉最老的）。 */
    if (freed < need_bytes) {
        for (int i = 0; i < count && freed < need_bytes; i++) {
            if (s_reclaim_items[i].cls != (uint8_t)STORAGE_RECLAIM_TRIM) {
                continue;
            }
            uint64_t got = reclaim_trim_file(s_reclaim_items[i].path,
                                             STORAGE_RECLAIM_TRIM_BYTES);
            if (got > 0) {
                freed += got;
                Serial.printf("[%s] 回收截尾 %s (-%lluB)\n", TAG,
                              s_reclaim_items[i].path, (unsigned long long)got);
            }
        }
    }
    return freed;
}

/**
 * 四步原子替换：
 * ① 写 <file>.tmp 并 flush
 * ② 校验实际写入字节数 == 预期长度；不一致则删 .tmp 并**保留原正式文件**
 * ③ 正式文件存在则先删旧 .bak，再把正式文件改名为 .bak
 * ④ .tmp 改名为正式文件
 */
/** 父目录不存在则逐级创建（学科包 /subjects/<pack_id>/ 需要）。 */
static void ensure_parent_dirs(const char *path)
{
    if (path == NULL) {
        return;
    }
    for (const char *p = path + 1; *p != '\0'; p++) {
        if (*p != '/') {
            continue;
        }
        String dir(path, (size_t)(p - path));
        if (dir.length() == 0) {
            continue;
        }
        if (!SD_MMC.exists(dir.c_str())) {
            SD_MMC.mkdir(dir.c_str());
        }
    }
}

static hal_status_t atomic_write(const char *path, const uint8_t *data, uint32_t len)
{
    ensure_parent_dirs(path);
    String tmp = String(path) + ".tmp";
    String bak = String(path) + ".bak";

    /*
     * 空间不够 -> 先回收再写。
     *
     * 以前这里只有一句 printf（"低空间 —— 回收 /records 旧记录"），回收根本没实现，
     * 接着硬写 -> 写不满 -> 返回 HAL_ERR_NO_SPACE -> **调用方大多不看返回值**
     * -> 学习进度 / 书签 / 设置静默丢失，用户毫无感知。
     *
     * 现在：回收真的跑一遍；回收后仍写不下就明确返回 HAL_ERR_NO_SPACE，
     * 由 UI 层出「空间不足」提示。
     */
    uint64_t free_bytes = storage_free_bytes();
    if (free_bytes > 0 && free_bytes < STORAGE_LOW_SPACE_BYTES) {
        uint64_t need = (STORAGE_LOW_SPACE_BYTES - free_bytes) + len;
        uint64_t freed = hal_storage_reclaim(need);
        free_bytes = storage_free_bytes();
        Serial.printf("[%s] 剩余 %lluMB，回收 %lluKB 后剩余 %lluMB\n", TAG,
                      (unsigned long long)(free_bytes / (1024u * 1024u)),
                      (unsigned long long)(freed / 1024u),
                      (unsigned long long)(free_bytes / (1024u * 1024u)));
    }

    File f = SD_MMC.open(tmp.c_str(), FILE_WRITE);
    if (!f) {
        return HAL_ERR_IO;
    }
    size_t written = (len > 0) ? f.write(data, len) : 0;
    f.flush();
    f.close();

    if (written != len) {
        /* 空间不足导致写入不全 —— 删临时文件，原正式文件保持不动 */
        remove_if_exists(tmp.c_str());
        return HAL_ERR_NO_SPACE;
    }

    if (path_exists(path)) {
        remove_if_exists(bak.c_str());
        if (!SD_MMC.rename(path, bak.c_str())) {
            remove_if_exists(tmp.c_str());
            return HAL_ERR_IO;
        }
    }
    if (!SD_MMC.rename(tmp.c_str(), path)) {
        /* 失败则把 .bak 改回正式文件，避免数据丢失 */
        if (path_exists(bak.c_str())) {
            SD_MMC.rename(bak.c_str(), path);
        }
        remove_if_exists(tmp.c_str());
        return HAL_ERR_IO;
    }
    /* 成功之后 .bak 就没用了：它只在「正式文件已改名、.tmp 还没改过来」那段
     * 掉电窗口里兜底。留着它等于卡上每个可写文件永久多一份旧副本，
     * 用户看着像一堆莫名其妙的 .bak。 */
    remove_if_exists(bak.c_str());
    return HAL_OK;
}

hal_status_t hal_storage_atomic_write_text(const char *path, const char *text, uint32_t len)
{
    if (path == NULL || (text == NULL && len > 0)) {
        return HAL_ERR_INVALID;
    }
    return atomic_write(path, (const uint8_t *)text, len);
}

hal_status_t hal_storage_write_binary(const char *path, const uint8_t *data, uint32_t len)
{
    if (path == NULL || (data == NULL && len > 0)) {
        return HAL_ERR_INVALID;
    }
    return atomic_write(path, data, len);
}

hal_status_t hal_storage_append_chunk(const char *path, uint32_t offset,
                                       const uint8_t *data, uint32_t len)
{
    if (path == NULL || (data == NULL && len > 0)) {
        return HAL_ERR_INVALID;
    }
    if (g_card_maintenance || !hal_storage_is_mounted()) {
        return HAL_ERR_UNSUPPORTED;
    }
    if (offset == 0) {
        ensure_parent_dirs(path);
        remove_if_exists(path);
    }
    File f = SD_MMC.open(path, (offset == 0) ? FILE_WRITE : FILE_APPEND);
    if (!f) {
        return HAL_ERR_IO;
    }
    size_t w = (len > 0) ? f.write(data, len) : 0;
    f.flush();
    f.close();
    return (w == len) ? HAL_OK : HAL_ERR_NO_SPACE;
}


/* ---------- 整卡格式化 / 内容清空 / 空间查询 ---------- */

bool hal_storage_card_maintenance(void)
{
    return g_card_maintenance;
}

/* 进入维护前，等正在播的音频做完（最多 2 秒）——
 * 否则格式化会在播放中途卸载卡，把音频任务的 File 句柄作废。 */
static void hal_storage_wait_audio_idle(void)
{
    uint32_t t0 = millis();
    while (hal_audio_is_busy() && (uint32_t)(millis() - t0) < 2000u) {
        delay(20);
    }
}

hal_status_t hal_storage_format_card(void)
{
    /*
     * 必须先 end() 卸载 —— Arduino 的 SDMMCFS::begin() 开头就是
     * `if (_card) return true;`：卡已挂着时再调 begin() 只会原样返回成功，
     * 根本不会重新挂载，更不会触发 IDF 的 format_if_mount_failed 分支。
     * 「卸载 → 带 format 标志重挂」是唯一能让格式化真正发生的路径。
     */
    g_card_maintenance = true;
    hal_storage_wait_audio_idle();
    SD_MMC.end();

    SD_MMC.setPins(TF_PIN_CLK, TF_PIN_CMD, TF_PIN_D0);
    /* 第三参数 format_if_mount_failed=true：挂载失败且错误是
     * FR_NO_FILESYSTEM / FR_INT_ERR 时，IDF 会写分区表 + f_mkfs。 */
    if (!SD_MMC.begin("/sdcard", /* mode1bit = */ true,
                      /* format_if_mount_failed = */ true, 20000000)) {
        Serial.printf("[%s] 格式化失败 —— 卡读不到（物理问题？）\n", TAG);
        g_card_maintenance = false;
        return HAL_ERR_UNSUPPORTED;
    }
    Serial.printf("[%s] 格式化完成，card=%uMB\n", TAG,
                  (unsigned)(SD_MMC.cardSize() / (1024 * 1024)));

    /* 格式化后目录树与默认文件全没了，重新建一遍。 */
    for (size_t i = 0; i < sizeof(kDirs) / sizeof(kDirs[0]); i++) {
        ensure_dir(kDirs[i]);
    }
    for (size_t i = 0; i < sizeof(kDefaultFiles) / sizeof(kDefaultFiles[0]); i++) {
        hal_storage_atomic_write_text(kDefaultFiles[i].path, kDefaultFiles[i].content,
                                      (uint32_t)strlen(kDefaultFiles[i].content));
    }
    g_card_maintenance = false;
    return HAL_OK;
}

hal_status_t hal_storage_clear_content(void)
{
    g_card_maintenance = true;
    hal_storage_wait_audio_idle();
    /* 保留 /config（配网档案）与 /logs，删掉内容类目录。 */
    static const char *kClearDirs[] = {"/books", "/subjects", "/records", "/cache"};
    for (size_t i = 0; i < sizeof(kClearDirs) / sizeof(kClearDirs[0]); i++) {
        hal_storage_delete_dir(kClearDirs[i]);
    }
    /* 目录本身要重建（删了就没了）。 */
    for (size_t i = 0; i < sizeof(kDirs) / sizeof(kDirs[0]); i++) {
        ensure_dir(kDirs[i]);
    }
    for (size_t i = 0; i < sizeof(kDefaultFiles) / sizeof(kDefaultFiles[0]); i++) {
        if (!path_exists(kDefaultFiles[i].path)) {
            hal_storage_atomic_write_text(kDefaultFiles[i].path, kDefaultFiles[i].content,
                                          (uint32_t)strlen(kDefaultFiles[i].content));
        }
    }
    Serial.printf("[%s] 内容已清空（保留 /config）\n", TAG);
    g_card_maintenance = false;
    return HAL_OK;
}

hal_status_t hal_storage_factory_reset(void)
{
    /* 先清内容（保留 /config 目录本身） */
    hal_status_t st = hal_storage_clear_content();
    if (st != HAL_OK) {
        return st;
    }
    /* 再把 /config 下的档案恢复成默认（登记标志 false 等） */
    for (size_t i = 0; i < sizeof(kDefaultFiles) / sizeof(kDefaultFiles[0]); i++) {
        if (strncmp(kDefaultFiles[i].path, "/config/", 8) != 0) {
            continue;
        }
        remove_if_exists(kDefaultFiles[i].path);
        hal_storage_atomic_write_text(kDefaultFiles[i].path, kDefaultFiles[i].content,
                                      (uint32_t)strlen(kDefaultFiles[i].content));
    }
    Serial.printf("[%s] 恢复出厂完成（档案已重置）\n", TAG);
    return HAL_OK;
}

hal_status_t hal_storage_get_space(uint64_t *out_total, uint64_t *out_used)
{
    if (out_total == NULL || out_used == NULL) {
        return HAL_ERR_INVALID;
    }
    if (SD_MMC.cardType() == CARD_NONE) {
        return HAL_ERR_UNSUPPORTED;
    }
    *out_total = SD_MMC.totalBytes();
    *out_used = SD_MMC.usedBytes();
    return HAL_OK;
}
