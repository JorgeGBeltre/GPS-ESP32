#include "Infrastructure/Config/nvs_config.h"
#include "Infrastructure/Config/config.h"
#include <cstdio>
#include <cstring>
#include <esp_system.h>
#include <mbedtls/sha256.h>

AppConfig config;
static Preferences preferences;

static bool g_cellSimPresent = false;
static bool g_cellApnAutoDetected = false;
static bool g_cellDataConnected = false;
static char g_cellResolvedApn[64] = {0};

void setCellularProvisioningSnapshot(bool simPresent, bool apnAutoDetected, bool cellularConnected, const char* resolvedApn) {
    g_cellSimPresent = simPresent;
    g_cellApnAutoDetected = apnAutoDetected;
    g_cellDataConnected = cellularConnected;
    if (resolvedApn && resolvedApn[0] != '\0') {
        std::snprintf(g_cellResolvedApn, sizeof(g_cellResolvedApn), "%s", resolvedApn);
    } else if (!apnAutoDetected) {
        g_cellResolvedApn[0] = '\0';
    }
}

bool isCellularSimPresent() { return g_cellSimPresent; }
bool isCellularApnAutoDetected() { return g_cellApnAutoDetected; }
bool isCellularDataConnected() { return g_cellDataConnected; }
const char* getCellularResolvedApn() { return g_cellResolvedApn; }

static String getDefaultChipId() {
    uint64_t chipId = ESP.getEfuseMac();
    char buf[16];
    snprintf(buf, sizeof(buf), "%04X%08X", (uint16_t)(chipId >> 32), (uint32_t)chipId);
    return String(buf);
}

// Genera una clave criptográfica aleatoria CSPRNG única para el dispositivo (devicekey) y la persiste en NVS
static String getDefaultDeviceKey() {
    uint8_t rnd[16] = {0};
    esp_fill_random(rnd, sizeof(rnd));
    rnd[6] = (rnd[6] & 0x0F) | 0x40; // UUID v4
    rnd[8] = (rnd[8] & 0x3F) | 0x80; // RFC 4122 variant
    char buf[37];
    snprintf(buf, sizeof(buf),
             "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             rnd[0], rnd[1], rnd[2], rnd[3],
             rnd[4], rnd[5], rnd[6], rnd[7],
             rnd[8], rnd[9], rnd[10], rnd[11], rnd[12], rnd[13], rnd[14], rnd[15]);
    return String(buf);
}

void initConfig(const char* defaultDeviceId) {
    loadConfig();
    if (config.device_id.length() == 0) {
        if (defaultDeviceId && strlen(defaultDeviceId) > 0) {
            config.device_id = defaultDeviceId;
        } else {
            config.device_id = getDefaultChipId();
        }
    }
    if (config.device_key.length() == 0) {
        config.device_key = getDefaultDeviceKey();
        preferences.begin("relay-config", false);
        preferences.putString("device_key", config.device_key);
        preferences.end();
    }
}

bool isAccountBound() {
    return config.account_bound;
}

bool hasValidWifiCredentials() {
    return config.wifi_ssid.length() > 0;
}

bool hasValidCellularCredentials() {
    return config.apn.length() > 0 || g_cellApnAutoDetected;
}

bool hasValidBrokerCredentials() {
    return config.mqtt_broker.length() > 0 &&
           config.mqtt_broker != MQTT_SERVER &&
           config.mqtt_broker != "127.0.0.1" &&
           config.mqtt_user.length() > 0 &&
           config.mqtt_user != API_KEY;
}

void computeUnlinkProofHex(const char* deviceKey, const char* chipId, char outHex[33]) {
    outHex[0] = '\0';
    if (!deviceKey || !chipId || deviceKey[0] == '\0' || chipId[0] == '\0') {
        return;
    }
    char inputBuf[192];
    const int n = std::snprintf(inputBuf, sizeof(inputBuf), "%s:UNLINK:%s", deviceKey, chipId);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(inputBuf)) {
        return;
    }
    uint8_t digest[32] = {0};
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, reinterpret_cast<const unsigned char*>(inputBuf), static_cast<size_t>(n));
    mbedtls_sha256_finish(&ctx, digest);
    mbedtls_sha256_free(&ctx);

    for (size_t i = 0; i < 16; ++i) {
        std::snprintf(outHex + (i * 2), 3, "%02x", digest[i]);
    }
    outHex[32] = '\0';
}

bool verifyUnlinkProof(const char* deviceKey, const char* chipId, const char* providedHex) {
    if (!providedHex || std::strlen(providedHex) != 32) {
        return false;
    }
    char expectedHex[33] = {0};
    computeUnlinkProofHex(deviceKey, chipId, expectedHex);
    if (expectedHex[0] == '\0') {
        return false;
    }
    uint8_t diff = 0;
    for (size_t i = 0; i < 32; ++i) {
        char a = providedHex[i];
        if (a >= 'A' && a <= 'F') {
            a = static_cast<char>(a - 'A' + 'a');
        }
        diff |= static_cast<uint8_t>(a ^ expectedHex[i]);
    }
    return diff == 0;
}

const char* resolveDeviceConfigState(bool wifiConnected, bool cellularConnected, bool mqttConnected) {
    const bool anyNet = wifiConnected || cellularConnected;
    if (!hasValidWifiCredentials() && !hasValidCellularCredentials() && !anyNet) {
        return "unconfigured";
    }
    if (!hasValidBrokerCredentials() && !isAccountBound()) {
        return anyNet ? "wifi_connected" : "incomplete";
    }
    if (anyNet && mqttConnected) {
        return "online";
    }
    if (anyNet) {
        return "wifi_connected";
    }
    if (config.last_wifi_error.length() > 0) {
        return "connection_failed";
    }
    return "configured_disconnected";
}

const char* resolveDeviceCredentialMode(bool wifiConnected) {
    if (!isAccountBound() &&
        (g_cellApnAutoDetected || g_cellDataConnected || wifiConnected || config.apn.length() > 0)) {
        return "adopt_only";
    }
    if (!g_cellApnAutoDetected && config.apn.length() == 0) {
        return "apn";
    }
    return "adopt_only";
}

bool isProvisioned() {
    preferences.begin("relay-config", true);
    const bool ok = preferences.getBool("provisioned", false);
    const bool acct = preferences.getBool("acct_bound", false);
    const String ssid = preferences.getString("wifi_ssid", "");
    const String apn = preferences.getString("apn", "");
    preferences.end();
    return ok && (acct || ssid.length() > 0 || apn.length() > 0);
}

void loadConfig() {
    preferences.begin("relay-config", true);
    config.apn              = preferences.getString("apn", "");
    config.apn_user         = preferences.getString("apn_user", "");
    config.apn_pass         = preferences.getString("apn_pass", "");
    config.emergency_phone  = preferences.getString("emerg_ph", EMERGENCY_PHONE);
    config.sms_enabled      = preferences.getBool("sms_en", SMS_ALERTS_ENABLED);
    config.sensitivity      = preferences.getInt("acc_sens", ACCIDENT_SENSITIVITY);
    config.rollover_angle   = preferences.getInt("roll_deg", ROLLOVER_ANGLE_DEG);
    config.wifi_ssid        = preferences.getString("wifi_ssid", "");
    config.wifi_pass        = preferences.getString("wifi_pass", "");
    config.mqtt_broker      = preferences.getString("mqtt_broker", MQTT_SERVER);
    config.mqtt_port        = preferences.getInt("mqtt_port", MQTT_PORT);
    config.mqtt_user        = preferences.getString("mqtt_user", API_KEY);
    config.mqtt_pass        = preferences.getString("mqtt_pass", "");
    config.device_id        = preferences.getString("device_id", "");
    config.device_key       = preferences.getString("device_key", "");
    config.bind_token       = preferences.getString("bind_token", "");
    config.ota_hmac_key     = preferences.getString("ota_hmac", "");
    config.startup_mode     = preferences.getUChar("startup", 0);
    config.last_relay_state = preferences.getBool("last_rly", false);
    config.pulse_enabled    = preferences.getBool("pulse_en", false);
    config.pulse_width_ms   = preferences.getUInt("pulse_w", 500);
    config.sled_online      = preferences.getBool("sled_on", true);
    config.last_wifi_error  = preferences.getString("wifi_err", "");
    const bool hasAcctBoundKey = preferences.isKey("acct_bound");
    const bool storedAcctBound = preferences.getBool("acct_bound", false);
    preferences.end();

    config.account_bound = hasAcctBoundKey ? storedAcctBound : hasValidBrokerCredentials();

    if (config.device_key.length() == 0) {
        config.device_key = getDefaultDeviceKey();
    }
}

void saveConfig() {
    if (config.device_key.length() == 0) {
        config.device_key = getDefaultDeviceKey();
    }
    if (hasValidBrokerCredentials() || config.bind_token.length() > 0) {
        config.account_bound = true;
    }
    preferences.begin("relay-config", false);
    preferences.putString("apn",         config.apn);
    preferences.putString("apn_user",    config.apn_user);
    preferences.putString("apn_pass",    config.apn_pass);
    preferences.putString("emerg_ph",    config.emergency_phone);
    preferences.putBool("sms_en",        config.sms_enabled);
    preferences.putInt("acc_sens",       config.sensitivity);
    preferences.putInt("roll_deg",       config.rollover_angle);
    preferences.putString("wifi_ssid",   config.wifi_ssid);
    preferences.putString("wifi_pass",   config.wifi_pass);
    preferences.putString("mqtt_broker", config.mqtt_broker);
    preferences.putInt("mqtt_port",      config.mqtt_port);
    preferences.putString("mqtt_user",   config.mqtt_user);
    preferences.putString("mqtt_pass",   config.mqtt_pass);
    preferences.putString("device_id",   config.device_id);
    preferences.putString("device_key",  config.device_key);
    preferences.putString("bind_token",  config.bind_token);
    preferences.putString("ota_hmac",    config.ota_hmac_key);
    preferences.putUChar("startup",      config.startup_mode);
    preferences.putBool("last_rly",      config.last_relay_state);
    preferences.putBool("pulse_en",      config.pulse_enabled);
    preferences.putUInt("pulse_w",       config.pulse_width_ms);
    preferences.putBool("sled_on",       config.sled_online);
    preferences.putBool("acct_bound",    config.account_bound);
    preferences.putString("wifi_err",    config.last_wifi_error);
    preferences.putBool("provisioned",
                        config.account_bound ||
                        hasValidBrokerCredentials() ||
                        config.wifi_ssid.length() > 0 ||
                        config.apn.length() > 0);
    preferences.end();
}

void resetConfig() {
    preferences.begin("relay-config", false);
    preferences.clear();
    preferences.end();
    config = AppConfig{};
    config.device_id = getDefaultChipId();
    config.device_key = getDefaultDeviceKey();
}

bool saveLastRelayStateNvs(bool state) {
    config.last_relay_state = state;
    if (!preferences.begin("relay-config", false)) return false;
    preferences.putBool("last_rly", state);
    preferences.end();
    return true;
}

bool saveStartupModeNvs(uint8_t mode) {
    config.startup_mode = mode;
    if (!preferences.begin("relay-config", false)) return false;
    preferences.putUChar("startup", mode);
    preferences.end();
    return true;
}

bool savePulseConfigNvs(bool enabled, uint32_t widthMs) {
    config.pulse_enabled = enabled;
    config.pulse_width_ms = widthMs;
    if (!preferences.begin("relay-config", false)) return false;
    preferences.putBool("pulse_en", enabled);
    preferences.putUInt("pulse_w", widthMs);
    preferences.end();
    return true;
}

bool saveSledOnlineNvs(bool enabled) {
    config.sled_online = enabled;
    if (!preferences.begin("relay-config", false)) return false;
    preferences.putBool("sled_on", enabled);
    preferences.end();
    return true;
}

bool saveTimersNvs(const relay::domain::ScheduledTimer* timers, size_t count) {
    if (!preferences.begin("relay-config", false)) return false;
    const size_t safeCount = (count > 8) ? 8 : count;
    preferences.putUChar("tmr_cnt", static_cast<uint8_t>(safeCount));
    if (safeCount > 0 && timers) {
        preferences.putBytes("tmr_blob", timers, safeCount * sizeof(relay::domain::ScheduledTimer));
    }
    preferences.end();
    return true;
}

size_t loadTimersNvs(relay::domain::ScheduledTimer* timers, size_t maxCount) {
    if (!timers || maxCount == 0) return 0;
    if (!preferences.begin("relay-config", true)) return 0;
    const uint8_t storedCount = preferences.getUChar("tmr_cnt", 0);
    const size_t safeCount = (storedCount > maxCount) ? maxCount : storedCount;
    if (safeCount > 0) {
        preferences.getBytes("tmr_blob", timers, safeCount * sizeof(relay::domain::ScheduledTimer));
    }
    preferences.end();
    return safeCount;
}
