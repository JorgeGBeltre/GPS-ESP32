#include "Application/Controllers/RelayFirmwareController.h"
#include <cctype>
#include <cstdlib>

namespace relay::app {

namespace {

bool containsSensitiveToken(const std::string& payload) {
    std::string lower;
    lower.reserve(payload.size());
    for (unsigned char c : payload) {
        lower.push_back(static_cast<char>(std::tolower(c)));
    }
    return lower.find("password") != std::string::npos ||
           lower.find("wifi_pass") != std::string::npos ||
           lower.find("apn_pass") != std::string::npos ||
           lower.find("mqtt_pass") != std::string::npos ||
           lower.find("device_key") != std::string::npos ||
           lower.find("bind_token") != std::string::npos ||
           lower.find("ota_hmac_key") != std::string::npos;
}

std::string extractJsonStringField(const std::string& json, const char* key) {
    std::string needle = std::string("\"") + key + "\"";
    size_t kPos = json.find(needle);
    if (kPos == std::string::npos) return "";
    size_t colon = json.find(':', kPos + needle.size());
    if (colon == std::string::npos) return "";
    size_t pos = json.find_first_not_of(" \t\r\n", colon + 1);
    if (pos == std::string::npos) return "";
    if (json[pos] == '"') {
        size_t end = json.find('"', pos + 1);
        if (end == std::string::npos) return "";
        return json.substr(pos + 1, end - (pos + 1));
    }
    size_t end = json.find_first_of(",} \t\r\n", pos);
    return (end == std::string::npos) ? json.substr(pos) : json.substr(pos, end - pos);
}

bool extractJsonSequence(const std::string& json, uint64_t& outSeq) {
    std::string raw = extractJsonStringField(json, "sequence");
    if (raw.empty()) raw = extractJsonStringField(json, "seq");
    if (raw.empty()) return false;
    char* endPtr = nullptr;
    unsigned long long v = std::strtoull(raw.c_str(), &endPtr, 10);
    if (endPtr == raw.c_str()) return false;
    outSeq = static_cast<uint64_t>(v);
    return true;
}

} // namespace

float RelayFirmwareController::effectiveCutoffSpeedKmph() const {
    if (!relays_.isSpeedSafeCutoffEnabled()) {
        return 0.0f;
    }
    if (!gpsProvider_ || !gpsProvider_->hasConfirmedGnssFix()) {
        return 999.0f;
    }
    return gpsProvider_->currentSpeedKmph();
}

RelayFirmwareController::RelayFirmwareController(
    RelayService& relays,
    ConnectivityService& connectivity,
    TelemetryService& telemetry,
    domain::IOtaService& ota,
    domain::IIndicator& indicator,
    domain::ISystemControl& system,
    domain::ITimeProvider& timeProvider,
    domain::IClock& clock,
    domain::ILogger& logger,
    const MqttTopics& topics,
    ApTriggerCallback apCallback,
    AccidentService* accidentService,
    domain::IGpsProvider* gpsProvider,
    TimerSchedulerService* timerScheduler,
    domain::IConfigRepository* configRepo,
    unsigned long statusIntervalMs,
    unsigned long timeSyncIntervalMs,
    unsigned long gpsIntervalMs)
    : relays_(relays), connectivity_(connectivity), telemetry_(telemetry),
      ota_(ota), indicator_(indicator), system_(system), timeProvider_(timeProvider),
      clock_(clock), log_(logger), topics_(topics), apCallback_(std::move(apCallback)),
      accidentService_(accidentService), gpsProvider_(gpsProvider),
      timerScheduler_(timerScheduler), configRepo_(configRepo),
      statusIntervalMs_(statusIntervalMs), timeSyncIntervalMs_(timeSyncIntervalMs),
      gpsIntervalMs_(gpsIntervalMs) {}

void RelayFirmwareController::registerButton(domain::IButtonHandler& button,
                                             const std::string& targetDeviceId) {
    button.init();
    buttons_.push_back(ButtonBinding{&button, targetDeviceId});
}

void RelayFirmwareController::updateIndicatorForConnectivity() {
    if (ota_.isInProgress()) {
        indicator_.show(domain::IndicatorStatus::OtaProgress);
        return;
    }
    if (!connectivity_.network().isConnected()) {
        indicator_.show(domain::IndicatorStatus::Disconnected);
    } else if (!connectivity_.transport().isConnected()) {
        indicator_.show(domain::IndicatorStatus::Connecting);
    } else {
        indicator_.show(domain::IndicatorStatus::Operational);
    }
}

void RelayFirmwareController::setup(bool relaysAlreadyInitialized) {
    if (!relaysAlreadyInitialized) {
        log_.info("[CTRL] Inicializando sistema de relés...");
        relays_.init();
    }

    if (timerScheduler_) {
        timerScheduler_->loadFromStorage();
    }

    if (gpsProvider_) {
        log_.info("[CTRL] Inicializando proveedor GPS...");
        gpsProvider_->begin();
    }

    indicator_.show(domain::IndicatorStatus::Disconnected);

    connectivity_.transport().onMessage([this](const std::string& topic, const std::string& payload) {
        this->handleIncomingMessage(topic, payload);
    });

    connectivity_.transport().onConnect([this]() {
        this->onMqttConnected();
    });

    if (connectivity_.connect()) {
        state_ = State::Operational;
        indicator_.show(domain::IndicatorStatus::Operational);
        log_.info("[CTRL] Sistema OPERACIONAL");
    } else {
        state_ = State::Connecting;
        lastReconnectAttemptMs_ = clock_.nowMs();
        hasAttemptedReconnect_ = true;
        updateIndicatorForConnectivity();
        log_.info("[CTRL] Operando en modo OFFLINE-FIRST (Botón físico, GNSS/MPU6050 y LAN activos)");
    }
}

void RelayFirmwareController::onMqttConnected() {
    reconnectBackoffMs_ = RECONNECT_BASE_MS;
    reconnectAttempts_ = 0;
    log_.info("[CTRL] MQTT conectado: suscribiendo a tópicos...");

    connectivity_.transport().subscribe(topics_.commands);
    connectivity_.transport().subscribe(topics_.deviceEvents);

    for (const auto& r : relays_.getAllStates()) {
        connectivity_.transport().subscribe(topics_.relay(r.topic, "/state"));
        connectivity_.transport().subscribe(topics_.relay(r.topic, "/command"));
        connectivity_.transport().subscribe(topics_.relay(r.topic, "_state"));
    }

    telemetry_.publishEvent("MQTT_CONNECTED", "Conexión MQTTv5 establecida");
    telemetry_.requestCurrentStates();
    telemetry_.publishStatus();

    if (gpsProvider_) {
        telemetry_.publishGpsTelemetry();
    }
}

void RelayFirmwareController::tick() {
    const unsigned long now = clock_.nowMs();

    // 1. Entrada física y temporizadores locales siempre activos (Offline-First)
    handleButtonEvents();
    relays_.flushDeferredSave(now);

    if (gpsProvider_) {
        gpsProvider_->update();
    }
    const float liveCutoffSpeedKmh = effectiveCutoffSpeedKmph();

    std::string pulsedDevice;
    if (relays_.updatePulseTimer(now, pulsedDevice, liveCutoffSpeedKmh)) {
        log_.info("[PULSE] Auto-OFF por temporizador de pulso en " + pulsedDevice);
        if (onLocalStateChangeCb_) {
            onLocalStateChangeCb_();
        }
        telemetry_.publishEvent("PULSE_AUTO_OFF", "Pulso finalizado automáticamente", "off");
        telemetry_.publishRelayState(pulsedDevice);
    }

    if (timerScheduler_) {
        const uint32_t epochSec = timeProvider_.epochSeconds();
        if (epochSec > 1000000000U && epochSec != lastEvaluatedEpochSec_) {
            lastEvaluatedEpochSec_ = epochSec;
            if (timerScheduler_->evaluate(epochSec, now, liveCutoffSpeedKmh) > 0) {
                if (onLocalStateChangeCb_) {
                    onLocalStateChangeCb_();
                }
                telemetry_.publishEvent("TIMER_TRIGGERED", "Temporizador programado ejecutado");
                telemetry_.publishAllRelayStates();
            }
        }
    }

    // 2. Detección de Accidentes + Corte Seguro por Velocidad (GTDOS)
    if (gpsProvider_ && gpsProvider_->hasConfirmedGnssFix()) {
        std::string safeCutoffDev;
        if (relays_.evaluatePendingSpeedSafeCutoff(gpsProvider_->currentSpeedKmph(), now, safeCutoffDev)) {
            log_.info("[GTDOS] Corte seguro ejecutado al descender la velocidad en " + safeCutoffDev);
            if (onLocalStateChangeCb_) {
                onLocalStateChangeCb_();
            }
            telemetry_.publishEvent("SPEED_SAFE_CUTOFF_EXECUTED",
                                    "Corte de relé ejecutado tras descenso a velocidad segura", "off");
            telemetry_.publishRelayState(safeCutoffDev);
        }
    }
    if (accidentService_) {
        accidentService_->process();
    }

    // 3. Indicador visual (máquina de estados de 100 ms no bloqueante)
    indicator_.update();

    // 4. Gestión OTA
    if (ota_.isInProgress()) {
        indicator_.show(domain::IndicatorStatus::OtaProgress);
        ota_.handle();
        clock_.sleepMs(10);
        return;
    }
    ota_.handle();

    // 5. Máquina de estados de conectividad red / MQTTv5 (single owner + exponential backoff)
    if (state_ == State::Connecting) {
        updateIndicatorForConnectivity();
        if (gpsProvider_ && now - lastGpsPublishMs_ >= 10000UL) {
            lastGpsPublishMs_ = now;
            domain::GpsLocation loc;
            gpsProvider_->readData(loc);
        }

        if (!hasAttemptedReconnect_ || now - lastReconnectAttemptMs_ >= reconnectBackoffMs_) {
            hasAttemptedReconnect_ = true;
            lastReconnectAttemptMs_ = now;
            if (connectivity_.ensureConnected()) {
                reconnectBackoffMs_ = RECONNECT_BASE_MS;
                reconnectAttempts_ = 0;
                state_ = State::Operational;
                indicator_.show(domain::IndicatorStatus::Operational);
                log_.info("[CTRL] Estado -> OPERATIONAL");
            } else {
                reconnectAttempts_++;
                unsigned long nextMs = (reconnectBackoffMs_ < RECONNECT_MAX_MS / 2)
                                           ? (reconnectBackoffMs_ * 2UL)
                                           : RECONNECT_MAX_MS;
                nextMs += ((now * 37UL) % 1000UL);
                if (nextMs > RECONNECT_MAX_MS) nextMs = RECONNECT_MAX_MS;
                reconnectBackoffMs_ = nextMs;
                updateIndicatorForConnectivity();
            }
        }
    } else if (state_ == State::Operational) {
        if (!connectivity_.isOnline()) {
            updateIndicatorForConnectivity();
            lastReconnectAttemptMs_ = now;
            hasAttemptedReconnect_ = true;
            reconnectBackoffMs_ = RECONNECT_BASE_MS + ((now * 37UL) % 1000UL);
            state_ = State::Connecting;
            return;
        }

        indicator_.show(domain::IndicatorStatus::Operational);
        connectivity_.transport().loop();

        if (now - lastStatusPublishMs_ >= statusIntervalMs_) {
            lastStatusPublishMs_ = now;
            telemetry_.publishStatus();
        }

        if (gpsProvider_ && (now - lastGpsPublishMs_ >= gpsIntervalMs_)) {
            lastGpsPublishMs_ = now;
            telemetry_.publishGpsTelemetry();
        }

        if (now - lastTimeSyncMs_ >= timeSyncIntervalMs_) {
            lastTimeSyncMs_ = now;
            timeProvider_.sync();
        }
    }
}

void RelayFirmwareController::handleButtonEvents() {
    const unsigned long now = clock_.nowMs();
    for (auto& btn : buttons_) {
        if (!btn.handler) continue;
        auto ev = btn.handler->update();

        if (ev == domain::ButtonEvent::ShortPress) {
            log_.info("[BUTTON] Pulsación corta detectada para " + btn.targetDeviceId);
            relays_.toggle(btn.targetDeviceId, now);

            if (onLocalStateChangeCb_) {
                onLocalStateChangeCb_();
            }

            const auto* state = relays_.getState(btn.targetDeviceId);
            std::string stateStr = (state && state->currentState) ? "on" : "off";
            std::string desc = "Cambio por botón físico - " + btn.targetDeviceId + ": " +
                               (state && state->currentState ? "ENCENDIDO" : "APAGADO");

            telemetry_.publishEvent("BUTTON_PRESS", desc, stateStr);
            telemetry_.publishRelayState(btn.targetDeviceId);
        } else if (ev == domain::ButtonEvent::LongPress) {
            log_.info("[BUTTON] Pulsación larga (>= 5 s) detectada -> Iniciando emparejamiento");
            if (connectivity_.isOnline()) {
                telemetry_.publishEvent("PAIRING_MODE_ACTIVATED", "Modo emparejamiento activado por botón físico");
                telemetry_.publishStatus();
            }

            if (apCallback_) {
                apCallback_();
                updateIndicatorForConnectivity();
            } else {
                system_.reboot();
            }
        }
    }
}

void RelayFirmwareController::handleIncomingMessage(const std::string& topic, const std::string& payload) {
    log_.info("[CTRL] Mensaje recibido en [" + topic + "]: " +
              (containsSensitiveToken(payload) ? std::string("<redacted>") : payload));

    std::string normalizedPayload = payload;
    const size_t firstNonWs = payload.find_first_not_of(" \t\r\n");
    if (firstNonWs != std::string::npos && payload[firstNonWs] == '{') {
        uint64_t seq = 0;
        if (extractJsonSequence(payload, seq) && seq > 0) {
            if (seq <= lastCommandSequence_) {
                log_.warn("[CTRL] Comando JSON duplicado/obsoleto descartado (sequence <= last)");
                return;
            }
            lastCommandSequence_ = seq;
        }
        std::string cmdField = extractJsonStringField(payload, "command");
        if (cmdField.empty()) cmdField = extractJsonStringField(payload, "action");
        std::string desiredField = extractJsonStringField(payload, "desiredState");
        if (desiredField.empty()) desiredField = extractJsonStringField(payload, "switch");
        if (desiredField.empty()) desiredField = extractJsonStringField(payload, "state");

        if (cmdField == "set_timers" || cmdField == "set_wifi" || cmdField == "unlink_account") {
            log_.warn("[CTRL] Comando administrativo rechazado en canal general de relé: " + cmdField);
            return;
        }
        if (!desiredField.empty()) {
            if (topic == topics_.commands) {
                normalizedPayload = "switch1:" + desiredField;
            } else {
                normalizedPayload = desiredField;
            }
        } else if (!cmdField.empty()) {
            normalizedPayload = cmdField;
        }
    }

    if (topic == topics_.commands) {
        processCommand(normalizedPayload);
        return;
    }

    const unsigned long now = clock_.nowMs();

    for (const auto& r : relays_.getAllStates()) {
        std::string setTopic   = topics_.relay(r.topic, "/state");
        std::string cmdTopic   = topics_.relay(r.topic, "/command");
        std::string stateTopic = topics_.relay(r.topic, "_state");

        if (topic == setTopic || topic == cmdTopic) {
            bool turnOn = (normalizedPayload == "on" || normalizedPayload == "1" || normalizedPayload == "true");
            bool turnOff = (normalizedPayload == "off" || normalizedPayload == "0" || normalizedPayload == "false");
            bool doToggle = (normalizedPayload == "toggle");
            const float effSpeedKmh = effectiveCutoffSpeedKmph();

            if (turnOn) {
                relays_.setDesiredState(r.deviceId, true);
                relays_.applyDesiredState(r.deviceId, now);
            } else if (turnOff || (doToggle && r.currentState)) {
                bool deferred = false;
                relays_.requestSpeedSafeCutoff(r.deviceId, effSpeedKmh, now, deferred);
                if (deferred) {
                    telemetry_.publishEvent("SPEED_SAFE_CUTOFF_DEFERRED",
                                            "Corte diferido hasta fijacion GNSS y velocidad <= limite seguro (GTDOS)", "on");
                    return;
                }
            } else if (doToggle) {
                relays_.toggle(r.deviceId, now);
            }

            if (onLocalStateChangeCb_) {
                onLocalStateChangeCb_();
            }

            const auto* st = relays_.getState(r.deviceId);
            std::string stateStr = (st && st->currentState) ? "on" : "off";
            telemetry_.publishEvent("DEVICE_SET_COMMAND", "Comando recibido: " + normalizedPayload, stateStr);
            telemetry_.publishRelayState(r.deviceId);
            return;
        } else if (topic == stateTopic) {
            bool serverState = (normalizedPayload == "on" || normalizedPayload == "1" || normalizedPayload == "true");
            const float effSpeedKmh = effectiveCutoffSpeedKmph();

            if (!relays_.isInitialSyncCompleted()) {
                relays_.setInitialSyncCompleted(true);
                if (relays_.getStartupMode() != domain::StartupMode::Stay) {
                    if (!serverState && relays_.isSpeedSafeCutoffEnabled()) {
                        bool deferred = false;
                        relays_.requestSpeedSafeCutoff(r.deviceId, effSpeedKmh, now, deferred);
                    } else {
                        relays_.setDesiredState(r.deviceId, serverState);
                        relays_.applyDesiredState(r.deviceId, now);
                    }
                }
                const auto* st = relays_.getState(r.deviceId);
                telemetry_.publishEvent("INITIAL_STATE", "Sincronización inicial completada",
                                        (st && st->currentState) ? "on" : "off");
            } else {
                if (!serverState && relays_.isSpeedSafeCutoffEnabled()) {
                    bool deferred = false;
                    relays_.requestSpeedSafeCutoff(r.deviceId, effSpeedKmh, now, deferred);
                    if (deferred) {
                        telemetry_.publishEvent("SPEED_SAFE_CUTOFF_DEFERRED",
                                                "Corte desde estado servidor diferido por GTDOS", "on");
                        return;
                    }
                } else {
                    relays_.setDesiredState(r.deviceId, serverState);
                    relays_.applyDesiredState(r.deviceId, now);
                }
                const auto* st = relays_.getState(r.deviceId);
                telemetry_.publishEvent("STATE_UPDATE", "Actualización de estado desde servidor",
                                        (st && st->currentState) ? "on" : "off");
            }

            if (onLocalStateChangeCb_) {
                onLocalStateChangeCb_();
            }
            return;
        }
    }
}

void RelayFirmwareController::processCommand(const std::string& cmd) {
    const unsigned long now = clock_.nowMs();
    if (cmd == "reset") {
        relays_.flushDeferredSave(now + 10000UL);
        telemetry_.publishEvent("SYSTEM_RESET", "Reinicio del sistema solicitado");
        clock_.sleepMs(500);
        system_.reboot();
    } else if (cmd == "status") {
        telemetry_.publishStatus();
    } else if (cmd == "toggle_all") {
        const float effSpeedKmh = effectiveCutoffSpeedKmph();
        for (const auto& r : relays_.getAllStates()) {
            if (r.currentState && relays_.isSpeedSafeCutoffEnabled()) {
                bool deferred = false;
                relays_.requestSpeedSafeCutoff(r.deviceId, effSpeedKmh, now, deferred);
            } else {
                relays_.toggle(r.deviceId, now);
            }
        }
        telemetry_.publishEvent("RELAY_TOGGLE_ALL", "Todos los relays cambiados de estado (respetando GTDOS)");
        if (onLocalStateChangeCb_) onLocalStateChangeCb_();
        telemetry_.publishStatus();
        telemetry_.publishAllRelayStates();
    } else if (cmd == "sync_states") {
        telemetry_.publishEvent("STATE_SYNC", "Sincronización de estados solicitada");
        relays_.setInitialSyncCompleted(false);
        telemetry_.requestCurrentStates();
    } else if (cmd == "gps") {
        telemetry_.publishGpsTelemetry();
    } else if (cmd == "diagnose_gps") {
        if (gpsProvider_) gpsProvider_->diagnose();
    } else if (cmd.rfind("safe_cutoff:", 0) == 0) {
        std::string sub = cmd.substr(12);
        bool en = (sub == "on" || sub == "1" || sub == "true");
        relays_.setSpeedSafeCutoffConfig(en, relays_.getSafeCutoffSpeedKmh());
        telemetry_.publishEvent("SAFE_CUTOFF_CONFIG",
                                "Corte seguro por velocidad (GTDOS) actualizado",
                                en ? "on" : "off");
    } else if (cmd.rfind("safe_speed:", 0) == 0) {
        float spd = std::strtof(cmd.substr(11).c_str(), nullptr);
        if (spd >= 0.0f && spd <= 150.0f) {
            relays_.setSpeedSafeCutoffConfig(relays_.isSpeedSafeCutoffEnabled(), spd);
            telemetry_.publishEvent("SAFE_SPEED_CONFIG",
                                    "Velocidad máxima de corte seguro actualizada a " + std::to_string(static_cast<int>(spd)) + " km/h");
        }
    } else if (cmd.rfind("startup:", 0) == 0) {
        std::string modeStr = cmd.substr(8);
        auto mode = domain::startupModeFromString(modeStr);
        relays_.setStartupMode(mode);
        telemetry_.publishEvent("STARTUP_CONFIG", "Modo de arranque actualizado a " +
                                std::string(domain::startupModeToString(mode)));
    } else if (cmd.rfind("pulse:", 0) == 0) {
        std::string rest = cmd.substr(6);
        auto sep = rest.find_first_of(":,");
        bool en = false;
        uint32_t widthMs = relays_.getPulseWidthMs();
        if (sep == std::string::npos) {
            en = (rest == "on" || rest == "1" || rest == "true");
        } else {
            std::string statePart = rest.substr(0, sep);
            std::string widthPart = rest.substr(sep + 1);
            en = (statePart == "on" || statePart == "1" || statePart == "true");
            uint32_t parsed = static_cast<uint32_t>(std::strtoul(widthPart.c_str(), nullptr, 10));
            if (parsed >= 500) widthMs = parsed;
        }
        relays_.configurePulse(en, widthMs, now);
        telemetry_.publishEvent("PULSE_CONFIG", "Configuración de pulso actualizada", en ? "on" : "off");
    } else if (cmd.rfind("sled:", 0) == 0) {
        std::string sub = cmd.substr(5);
        bool en = (sub == "on" || sub == "1" || sub == "true");
        indicator_.setSledOnline(en);
        if (configRepo_) {
            configRepo_->saveSledOnline(en);
        }
        telemetry_.publishEvent("SLED_CONFIG", "LED de estado en línea actualizado", en ? "on" : "off");
    } else if (cmd.rfind("switch1:", 0) == 0) {
        std::string subcmd = cmd.substr(8);
        telemetry_.publishEvent("DEVICE_COMMAND", "Comando switch1: " + subcmd);
        if (subcmd == "on" || subcmd == "1" || subcmd == "true") {
            for (const auto& r : relays_.getAllStates()) {
                relays_.setDesiredState(r.deviceId, true);
                relays_.applyDesiredState(r.deviceId, now);
                if (onLocalStateChangeCb_) onLocalStateChangeCb_();
                telemetry_.publishRelayState(r.deviceId);
                break;
            }
        } else if (subcmd == "off" || subcmd == "0" || subcmd == "false") {
            const float effSpeedKmh = effectiveCutoffSpeedKmph();
            for (const auto& r : relays_.getAllStates()) {
                bool deferred = false;
                relays_.requestSpeedSafeCutoff(r.deviceId, effSpeedKmh, now, deferred);
                if (deferred) {
                    telemetry_.publishEvent("SPEED_SAFE_CUTOFF_DEFERRED",
                                            "Corte diferido hasta fijacion GNSS y velocidad <= limite seguro (GTDOS)", "on");
                } else {
                    if (onLocalStateChangeCb_) onLocalStateChangeCb_();
                    telemetry_.publishRelayState(r.deviceId);
                }
                break;
            }
        } else if (subcmd == "toggle") {
            const float effSpeedKmh = effectiveCutoffSpeedKmph();
            for (const auto& r : relays_.getAllStates()) {
                if (r.currentState && relays_.isSpeedSafeCutoffEnabled()) {
                    bool deferred = false;
                    relays_.requestSpeedSafeCutoff(r.deviceId, effSpeedKmh, now, deferred);
                    if (deferred) {
                        telemetry_.publishEvent("SPEED_SAFE_CUTOFF_DEFERRED",
                                                "Corte por toggle diferido por GTDOS", "on");
                        break;
                    }
                } else {
                    relays_.toggle(r.deviceId, now);
                }
                if (onLocalStateChangeCb_) onLocalStateChangeCb_();
                telemetry_.publishRelayState(r.deviceId);
                break;
            }
        }
    }
}

} // namespace relay::app
