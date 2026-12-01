#pragma once

#include <WebServer.h>
#include <WiFiUdp.h>
#include <cstdint>
#include <functional>
#include <string>
#include "Application/Services/RelayService.h"
#include "Application/Services/TelemetryService.h"
#include "Application/Services/TimerSchedulerService.h"
#include "Domain/Interfaces/IConfigRepository.h"
#include "Domain/Interfaces/IGpsProvider.h"
#include "Domain/Interfaces/IIndicator.h"

namespace relay::infra {

/**
 * @brief Servidor HTTP LAN local en el puerto 8081 (/zeroconf/*) + mDNS (_iot._tcp) + UDP :48899
 * Soporta control en red local (texto claro JSON y sobre cifrado AES-128-CBC con MD5(deviceKey)),
 * sincronizado en tiempo real con RelayService y TelemetryService (MQTT 5.0).
 */
class LanZeroconfServer {
public:
    using UnlinkCallback = std::function<void()>;

    LanZeroconfServer(app::RelayService& relays,
                      app::TelemetryService& telemetry,
                      app::TimerSchedulerService& timerScheduler,
                      domain::IIndicator& indicator,
                      domain::IConfigRepository& configRepo,
                      const std::string& activeDeviceId,
                      const std::string& relayDeviceId,
                      uint16_t port = 8081);

    void setUnlinkCallback(UnlinkCallback cb) { unlinkCallback_ = std::move(cb); }
    void setGpsProvider(domain::IGpsProvider* gps) { gpsProvider_ = gps; }
    void loop(bool wifiConnected);
    void notifyMdnsStateChange();

private:
    static constexpr size_t kSeenIvRingSize = 32;

    void startServer();
    void stopServer();
    void handleDiscoveryUdp();
    void registerEndpoint(const char* uri);
    void dispatchZeroconf(const char* uri, const String& rawBody, char* respBuf, size_t respBufSize, int& httpStatusOut);
    bool hasSeenRawIv(const uint8_t iv[16]) const;
    void recordRawIv(const uint8_t iv[16]);

    app::RelayService& relays_;
    app::TelemetryService& telemetry_;
    app::TimerSchedulerService& timerScheduler_;
    domain::IIndicator& indicator_;
    domain::IConfigRepository& configRepo_;
    domain::IGpsProvider* gpsProvider_ = nullptr;
    std::string activeDeviceId_;
    std::string relayDeviceId_;
    uint16_t port_;

    WebServer server_;
    WiFiUDP discoveryUdp_;
    UnlinkCallback unlinkCallback_;
    bool running_ = false;
    bool udpRunning_ = false;
    bool otaUnlocked_ = false;
    uint32_t sequence_ = 1;
    uint8_t seenRawIvs_[kSeenIvRingSize][16] = {};
    size_t seenRawIvCount_ = 0;
    size_t seenRawIvWriteIdx_ = 0;
};

} // namespace relay::infra

