#ifndef ABBOT_STUB_WIFICLIENTSECURE_H
#define ABBOT_STUB_WIFICLIENTSECURE_H
#include "WiFi.h"
/* 主机侧语法检查 stub：只建模本固件用到的成员（arduino-esp32 2.0.17 的 WiFiClientSecure） */
class WiFiClientSecure : public WiFiClient {
public:
    void setInsecure() {}
};
#endif
