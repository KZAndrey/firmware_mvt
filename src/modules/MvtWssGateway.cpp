#include "configuration.h"
#if HAS_MVT_WSS_GATEWAY
#include "MvtWssGateway.h"
#include "MvtRelayEndpoint.h"
#include "MvtGpioSetup.h"
#include "SafeFile.h"
#include "MvtWssMessageCodec.h"
#include "MvtWssMetadata.h"
#include "mesh/wifi/WiFiAPClient.h"
#include "platform/esp32/MvtWssDiagnosticJson.h"
#include "MvtRadioTiming.h"
#include "modules/MvtOtaUpdater.h"
#include "modules/MvtOtaHealth.h"
#include "graphics/Screen.h"
#include <cmath>
#include "MvtPayload.h"
#include "MvtRootCA.h"
#include "MvtWssStressMemory.h"
#include "MeshService.h"
#include "NodeDB.h"
#include "TypeConversions.h"
#include <mbedtls/base64.h>
#include <mbedtls/sha256.h>
#include "mesh/generated/meshtastic/remote_hardware.pb.h"
#include "PowerStatus.h"
#include "Router.h"
#include "RadioLibInterface.h"
#include "RTC.h"
#include "mesh/generated/meshtastic/telemetry.pb.h"
#include <pb_decode.h>
#include <pb_encode.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <new>
#include <utility>
#if MVT_WSS_STRESS_TEST
#include "MvtWssStressControl.h"
#include "MvtWssStressLog.h"
#include "MvtWssStressNetwork.h"
#include "esp_heap_caps.h"
#endif

MvtWssGateway *mvtWssGateway = nullptr;
#if MVT_WSS_NETWORK_OBSERVER
#include "MvtWssObserver.inc"
#endif
#if MVT_WSS_STRESS_TEST
void MvtWssGateway::stressSample(const char *phase) {
    static bool formatChecked=false;
    if(!formatChecked&&!strcmp(phase,"sample")){
        formatChecked=true;
        char legacy[32];std::snprintf(legacy,sizeof(legacy),"%lld",4294967295LL);
        MVT_STRESS_LOG("MVT_STRESS legacy_integer value=%s expected=4294967295",legacy);
        if(auto *boot=mvtWssBootJson(true)){
            MVT_STRESS_LOG("MVT_STRESS boot_wire=%s",boot->valuestring);
            cJSON_Delete(boot);
        }
    }
    multi_heap_info_t info{};
    heap_caps_get_info(&info,MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT);
    const bool valid=heap_caps_check_integrity_all(false);
    // Use ESP logging directly: the ordinary logger allocates on every call.
    MVT_STRESS_LOG("MVT_HEAP phase=%s cycle=%u free=%u largest=%u minimum=%u integrity=%u wifi=%u active=%u auth=%u",
        phase,unsigned(stressCycle),unsigned(info.total_free_bytes),unsigned(info.largest_free_block),
        unsigned(info.minimum_free_bytes),unsigned(valid),unsigned(WiFi.status()),
        unsigned(transport.active()),unsigned(authenticated));
    MVT_STRESS_LOG("MVT_STRESS memory cycle=%u freeBlocks=%u allocatedBlocks=%u frameCapacity=%d nodes=%u waypoints=%u",
        unsigned(stressCycle),unsigned(info.free_blocks),unsigned(info.allocated_blocks),
        transport.active()?-1:int(frame.capacity()),unsigned(nodes.size()),unsigned(waypoints.size()));
    MVT_STRESS_LOG("MVT_STRESS queues cycle=%u incoming=%u outgoing=%u txMessages=%u txBytes=%u mainStack=%u workerStack=%u uptime=%u",
        unsigned(stressCycle),unsigned(incoming?uxQueueMessagesWaiting(incoming):0),unsigned(outgoing.size()),
        transport.queuedMessages(),transport.queuedBytes(),unsigned(uxTaskGetStackHighWaterMark(nullptr)),
        transport.workerStackMinimum(),unsigned(millis()));
    MvtWssDiagnostic diagnostic{};
    if(mvt_wss_latest_diagnostic(&diagnostic))
        MVT_STRESS_LOG("MVT_STRESS diagnostic sequence=%u stage=%s ret=%d error=%d socket=%d tls=%d code=%d flags=%d duringSession=%d uptime=%u",
            unsigned(diagnostic.sequence),diagnostic.stage,diagnostic.ret,diagnostic.error,
            diagnostic.socketError,diagnostic.tlsError,diagnostic.tlsCode,diagnostic.tlsFlags,
            diagnostic.duringSession,unsigned(diagnostic.uptimeMs));
    if (!valid) { stressHalted=true; MVT_STRESS_LOG("MVT_STRESS HALTED heap_integrity"); }
}
void MvtWssGateway::stressTick() {
    const uint32_t now=millis();
    mvtStressPressureTick();
    if(stressHalted||mvtOtaUpdater.workerRunning()||mvtOtaUpdater.active())mvtStressPressureCancel();
    if(!stressHalted&&!mvtOtaUpdater.workerRunning()&&!mvtOtaUpdater.active())mvtStressNetTick();
    else mvtStressNetCancel();
    if(stressRejoinPending&&!transport.active()&&!mvtOtaUpdater.workerRunning()&&!mvtOtaUpdater.active()){
        if(requestWifiReconnect()){
            mvtStressNetCancel();stressRejoinPending=false;
            MVT_STRESS_LOG("MVT_STRESS rejoin_requested uptime=%u",unsigned(now));
        }
    }
    if(stressRadioPending&&!transport.active()&&!mvtOtaUpdater.workerRunning()&&!mvtOtaUpdater.active()){
        if(requestWifiReconnect()){
            mvtStressNetCancel();mvtStressRadioReset=true;stressRadioPending=false;
            MVT_STRESS_LOG("MVT_STRESS radio_reset_requested uptime=%u",unsigned(now));
        }
    }
    if (stressWifiHeld && !mvtStressBefore(now,mvtStressWifiUntil.load())) {
        mvtStressWifiUntil=0; stressWifiHeld=false; WiFi.setAutoReconnect(true);
        requestWifiReconnect(); MVT_STRESS_LOG("MVT_STRESS wifi_restore cycle=%u",unsigned(stressCycle));
    }
    if (stressBadTargetUntil && !mvtStressBefore(now,stressBadTargetUntil)) {
        stressBadTargetUntil=0; disconnectWs(); MVT_STRESS_LOG("MVT_STRESS target_restore cycle=%u",unsigned(stressCycle));
    }
    if (stressIdlePending && !transport.active() && uint32_t(now-stressIdleAt)>=1000) {
        stressIdlePending=false; stressSample("idle");
    }
    const unsigned command=mvtStressMailbox.exchange(0);
    if (!command) return;
    if (command==1) { stressSample("sample"); return; }
    if (command==10) {
        if(!stressHalted&&!mvtOtaUpdater.workerRunning()&&!mvtOtaUpdater.active())mvtStressNetStart();
        return;
    }
    if(command==15||command==16){
        if(stressHalted||mvtOtaUpdater.workerRunning()||mvtOtaUpdater.active()||stressWifiHeld||stressBadTargetUntil||stressRadioPending||stressRejoinPending){
            MVT_STRESS_LOG("MVT_STRESS recovery_rejected command=%u busy",command);return;
        }
        mvtStressNetCancel();
        stressRejoinPending=command==16;
        MVT_STRESS_LOG("MVT_STRESS recovery_begin command=%u uptime=%u",command,unsigned(now));
        disconnectWs();return;
    }
    if (command==11||command==12||command==13||command==14||command==17||command==18) {
        if(stressHalted||mvtOtaUpdater.workerRunning()||mvtOtaUpdater.active()||stressWifiHeld||stressBadTargetUntil){
            MVT_STRESS_LOG("MVT_STRESS radio_reset_rejected busy");return;
        }
        if(command==12)mvtStressTxLimit=4;
        if(command==14)mvtStressTxLimit=8; // bounded RX/TX profile, USB trial only
        if(command==17)mvtStressTxLimit=16; // four static DMA TX buffers, USB trial only
        if(command==18)mvtStressTxLimit=32; // two static TX buffers, original cache count
        if(command==13)mvtStressTxLimit=0;
        stressRadioPending=true;disconnectWs();return;
    }
    if (command==6) {
        mvtStressPressureCancel();
        mvtStressNetCancel();stressRadioPending=false;stressRejoinPending=false;
        mvtStressWifiUntil=0;stressBadTargetUntil=0;
        if(mvtStressTxLimit.exchange(0)!=0){stressRadioPending=true;disconnectWs();}
        if(stressWifiHeld){stressWifiHeld=false;WiFi.setAutoReconnect(true);requestWifiReconnect();}
        MVT_STRESS_LOG("MVT_STRESS cancelled cycle=%u",unsigned(stressCycle));return;
    }
    if(stressHalted||mvtOtaUpdater.workerRunning()||mvtOtaUpdater.active()||stressWifiHeld||stressBadTargetUntil||mvtStressPressureActive()||!isWsConnected()){
        MVT_STRESS_LOG("MVT_STRESS rejected command=%u busy_or_not_ready",command);return;
    }
    ++stressCycle;stressSample("before");
    if(stressHalted)return;
    MVT_STRESS_LOG("MVT_STRESS begin command=%u cycle=%u duration=%u",command,unsigned(stressCycle),unsigned(mvtStressDuration(command)));
    if(command==19){
        mvtStressPressureStart();
    } else if(command>=3&&command<=5){
        mvtStressWifiUntil=now+mvtStressDuration(command);stressWifiHeld=true;
        WiFi.setAutoReconnect(false);WiFi.disconnect(false,false);
    } else if(command==7){
        stressBadTargetUntil=now+mvtStressDuration(command);disconnectWs();
    } else if(command==8){
        inputFault=true;
    } else if(command==9){
        snapshotPending=true;
    } else { disconnectWs(); }
}
#endif
namespace {
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
Json json(cJSON *p) { return Json(p, cJSON_Delete); }
// cJSON does not take ownership when attaching fails (including key OOM).
// Every caller here transfers a newly created/detached child.
bool addOwnedItem(cJSON *parent,const char *key,cJSON *child) {
    if(cJSON_AddItemToObject(parent,key,child))return true;
    cJSON_Delete(child);return false;
}
const cJSON *get(const cJSON *p, const char *key) { return cJSON_GetObjectItemCaseSensitive(p, key); }
const char *str(const cJSON *p, const char *key, const char *fallback = "") {
    const cJSON *v = get(p, key); return cJSON_IsString(v) ? v->valuestring : fallback;
}
bool jsonBool(const cJSON *p, const char *key) { return cJSON_IsTrue(get(p, key)); }
double number(const cJSON *p, const char *key, double fallback = 0) {
    const cJSON *v = get(p, key); return cJSON_IsNumber(v) && std::isfinite(v->valuedouble) ? v->valuedouble : fallback;
}
bool selectedWaypoint(const cJSON *wp, const cJSON *selection) {
    if(str(selection,"id")[0])return !strcmp(str(wp,"id"),str(selection,"id"));
    if (!(fabs(number(wp, "latitude", NAN) - number(selection, "latitude", NAN)) < 0.00005 &&
          fabs(number(wp, "longitude", NAN) - number(selection, "longitude", NAN)) < 0.00005)) return false;
    const std::string title = str(selection, "title");
    if (!title.empty() && title != str(wp, "title")) return false;
    double selectedTime = number(selection, "timestampSec"), storedTime = number(wp, "timestampSec");
    return !selectedTime || !storedTime || selectedTime == storedTime;
}
// Also accept Android's signed representation of uint32 node/packet IDs.
bool identifier(const cJSON *p, const char *key, uint32_t &out, uint32_t fallback = 0) {
    const cJSON *v = get(p, key);
    if (!v) { out = fallback; return true; }
    if (!cJSON_IsNumber(v) || !std::isfinite(v->valuedouble) || floor(v->valuedouble) != v->valuedouble ||
        v->valuedouble < -2147483648.0 || v->valuedouble > 4294967295.0) return false;
    out = uint32_t(int64_t(v->valuedouble)); return true;
}
std::string hex(uint32_t n) { char buf[9]; snprintf(buf, sizeof(buf), "%08x", n); return buf; }
std::string key(uint32_t n, bool mv = false) { return "!" + hex(n) + (mv ? "_mv" : ""); }
std::string serialize(const cJSON *p) {
    char *s = cJSON_PrintUnformatted(p); if (!s) return "";
    std::string result(s); cJSON_free(s); return result;
}
cJSON *event(const char *type) {
    cJSON *p = cJSON_CreateObject(); cJSON_AddStringToObject(p, "type", type); return p;
}
void setNumber(cJSON *p, const char *k, double value) {
    cJSON_DeleteItemFromObjectCaseSensitive(p, k); cJSON_AddNumberToObject(p, k, value);
}
void setString(cJSON *p, const char *k, const char *value) {
    cJSON_DeleteItemFromObjectCaseSensitive(p, k); cJSON_AddStringToObject(p, k, value);
}
void setBool(cJSON *p, const char *k, bool value) {
    cJSON_DeleteItemFromObjectCaseSensitive(p, k); cJSON_AddBoolToObject(p, k, value);
}
// Same identity contract as MQTT and Android WaypointProvenance:
// preserve the original WP1 ID when forwarding; otherwise identify the RF packet.
std::string radioWaypointId(const cJSON *wp,uint32_t from,uint32_t packetId) {
    for(const char *field:{"title","comment"}) {
        const char *text=str(wp,field);
        if(strncmp(text,"~WP1~",5))continue;
        auto values=json(cJSON_Parse(text+5));
        const int count=cJSON_GetArraySize(values.get());
        if(!cJSON_IsArray(values.get())||(count!=4&&count!=5&&count!=6&&count!=8))continue;
        const size_t limits[]={64,32,32,200,4,32,16,13};bool valid=true;
        for(int i=0;i<count;++i){auto *v=cJSON_GetArrayItem(values.get(),i);if(!cJSON_IsString(v)||MvtWssMessageCodec::textUnits(v->valuestring)>limits[i]){valid=false;break;}}
        if(!valid)continue;
        if(count>=5){const char *v=cJSON_GetArrayItem(values.get(),4)->valuestring;if(v[0]&&strcmp(v,"MECC"))continue;}
        if(count==8){
            const char *ev=cJSON_GetArrayItem(values.get(),6)->valuestring,*at=cJSON_GetArrayItem(values.get(),7)->valuestring;
            if(strlen(ev)!=16||strspn(ev,"0123456789abcdef")!=16||strlen(at)!=13||strspn(at,"0123456789")!=13||strtoull(at,nullptr,10)<1577836800000ULL)continue;
        }
        if(count>=6&&cJSON_GetArrayItem(values.get(),5)->valuestring[0])return cJSON_GetArrayItem(values.get(),5)->valuestring;
    }
    if(!packetId)return "";
    char id[32];snprintf(id,sizeof(id),"rx-%x-%x",unsigned(from),unsigned(packetId));return id;
}
bool decodeProto(const meshtastic_MeshPacket &p, const pb_msgdesc_t *fields, void *dest) {
    pb_istream_t stream = pb_istream_from_buffer(p.decoded.payload.bytes, p.decoded.payload.size);
    return pb_decode(&stream, fields, dest);
}
void deviceMetrics(cJSON *n, const meshtastic_DeviceMetrics &m) {
    if (m.has_battery_level) {
        setNumber(n, "radioBattery", std::min(uint32_t(100), m.battery_level));
        setNumber(n, "battery", std::min(uint32_t(100), m.battery_level));
        setBool(n, "radioCharging", m.battery_level > 100);
    }
    if (m.has_voltage) setNumber(n, "voltage", m.voltage);
    if (m.has_channel_utilization) setNumber(n, "channelUtilization", m.channel_utilization);
    if (m.has_air_util_tx) setNumber(n, "airUtilTx", m.air_util_tx);
}
void sampleMetric(cJSON *node, const char *field, const char *timeField, double value, uint64_t stamp, uint64_t received) {
    if (!std::isfinite(value) || (stamp && number(node, timeField) > double(stamp))) return;
    setNumber(node, field, value);
    setNumber(node, timeField, double(stamp));
    if (received) {
        char receiptField[32];
        snprintf(receiptField, sizeof(receiptField), "%sRxMs", field);
        setNumber(node, receiptField, double(received));
    }
}
uint64_t sampleTime(uint32_t seconds, uint64_t now) {
    uint64_t ms = uint64_t(seconds) * 1000;
    return seconds >= 1577836800 && (!now || (ms <= now + 60000 && ms + 3600000 >= now)) ? ms : 0;
}
void environmentMetrics(cJSON *n, const meshtastic_EnvironmentMetrics &m, uint64_t stamp, uint64_t received) {
    if (m.has_temperature) sampleMetric(n, "temp", "tempAtMs", m.temperature, stamp, received);
    if (m.has_relative_humidity) sampleMetric(n, "humidity", "humidityAtMs", m.relative_humidity, stamp, received);
    if (m.has_barometric_pressure) sampleMetric(n, "pressure", "pressureAtMs", m.barometric_pressure, stamp, received);
    if (m.has_iaq) sampleMetric(n, "iaq", "iaqAtMs", m.iaq, stamp, received);
    if (m.has_gas_resistance) sampleMetric(n, "gasResistance", "gasResistanceAtMs", m.gas_resistance, stamp, received);
}
void airMetrics(cJSON *n, const meshtastic_AirQualityMetrics &m, uint64_t stamp, uint64_t received) {
    if (m.has_pm_humidity || m.has_co2_humidity)
        sampleMetric(n, "humidity", "humidityAtMs", m.has_pm_humidity ? m.pm_humidity : m.co2_humidity, stamp, received);
    if (m.has_co2) sampleMetric(n, "co2", "co2AtMs", m.co2, stamp, received);
    if (m.has_pm25_standard || m.has_pm25_environmental)
        sampleMetric(n, "pm25", "pm25AtMs", m.has_pm25_standard ? m.pm25_standard : m.pm25_environmental, stamp, received);
}
const char *regionName(int value) {
    switch (value) {
    case meshtastic_Config_LoRaConfig_RegionCode_UNSET: return "UNSET";
    case meshtastic_Config_LoRaConfig_RegionCode_US: return "US";
    case meshtastic_Config_LoRaConfig_RegionCode_EU_433: return "EU_433";
    case meshtastic_Config_LoRaConfig_RegionCode_EU_868: return "EU_868";
    case meshtastic_Config_LoRaConfig_RegionCode_CN: return "CN";
    case meshtastic_Config_LoRaConfig_RegionCode_JP: return "JP";
    case meshtastic_Config_LoRaConfig_RegionCode_ANZ: return "ANZ";
    case meshtastic_Config_LoRaConfig_RegionCode_KR: return "KR";
    case meshtastic_Config_LoRaConfig_RegionCode_TW: return "TW";
    case meshtastic_Config_LoRaConfig_RegionCode_RU: return "RU";
    case meshtastic_Config_LoRaConfig_RegionCode_IN: return "IN";
    case meshtastic_Config_LoRaConfig_RegionCode_NZ_865: return "NZ_865";
    case meshtastic_Config_LoRaConfig_RegionCode_TH: return "TH";
    case meshtastic_Config_LoRaConfig_RegionCode_LORA_24: return "LORA_24";
    case meshtastic_Config_LoRaConfig_RegionCode_UA_433: return "UA_433";
    case meshtastic_Config_LoRaConfig_RegionCode_UA_868: return "UA_868";
    case meshtastic_Config_LoRaConfig_RegionCode_MY_433: return "MY_433";
    case meshtastic_Config_LoRaConfig_RegionCode_MY_919: return "MY_919";
    case meshtastic_Config_LoRaConfig_RegionCode_SG_923: return "SG_923";
    case meshtastic_Config_LoRaConfig_RegionCode_PH_433: return "PH_433";
    case meshtastic_Config_LoRaConfig_RegionCode_PH_868: return "PH_868";
    case meshtastic_Config_LoRaConfig_RegionCode_PH_915: return "PH_915";
    case meshtastic_Config_LoRaConfig_RegionCode_ANZ_433: return "ANZ_433";
    case meshtastic_Config_LoRaConfig_RegionCode_KZ_433: return "KZ_433";
    case meshtastic_Config_LoRaConfig_RegionCode_KZ_863: return "KZ_863";
    case meshtastic_Config_LoRaConfig_RegionCode_NP_865: return "NP_865";
    case meshtastic_Config_LoRaConfig_RegionCode_BR_902: return "BR_902";
    default: return "UNKNOWN";
    }
}
const char *presetName(int value) {
    switch (value) {
    case meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST: return "LONG_FAST";
    case meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW: return "LONG_SLOW";
    case meshtastic_Config_LoRaConfig_ModemPreset_VERY_LONG_SLOW: return "VERY_LONG_SLOW";
    case meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW: return "MEDIUM_SLOW";
    case meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST: return "MEDIUM_FAST";
    case meshtastic_Config_LoRaConfig_ModemPreset_SHORT_SLOW: return "SHORT_SLOW";
    case meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST: return "SHORT_FAST";
    case meshtastic_Config_LoRaConfig_ModemPreset_LONG_MODERATE: return "LONG_MODERATE";
    case meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO: return "SHORT_TURBO";
    default: return "UNKNOWN";
    }
}
const size_t MAX_FRAME = 4096, MAX_NODES = 96, MAX_EVENTS = 32, MAX_PENDING = 16;
const size_t NODE_CACHE_BUDGET = 8192;
const uint32_t ACK_TIMEOUT = 120000;
}

MvtWssGateway::MvtWssGateway() : MeshModule("mvt_wss"), concurrency::OSThread("mvt_wss", 100) {
    mvtWssGateway = this;
    isPromiscuous = true; encryptedOk = false; loopbackOk = true;
    incoming = xQueueCreate(8, sizeof(MvtWssRxBuffer *));
    mvtOtaUpdater.begin();
}
MvtWssGateway::~MvtWssGateway() {
    disconnectWs();
    transport.shutdown();
    finishDisconnect();
    if (incoming) vQueueDelete(incoming);
    mvtWssGateway = nullptr;
}
bool MvtWssGateway::wantPacket(const meshtastic_MeshPacket *p) {
    return p && p->which_payload_variant == meshtastic_MeshPacket_decoded_tag;
}
const char *MvtWssGateway::displayStatus() const {
    if (!moduleConfig.mqtt.enabled) return "OFF";
    if (!moduleConfig.mqtt.username[0]) return "SETUP";
    if (!moduleConfig.mqtt.password[0]) return "SETKEY";
    if (displayError) return displayError;
    if (inputFault) return "FRAME";
    if (WiFi.status() != WL_CONNECTED) return "WAIT";
    if (authenticated && socketConnected) return "OK";
    return socketConnected ? "AUTH" : "RETRY";
}
uint64_t MvtWssGateway::nowMs() const {
    uint32_t t = getValidTime(RTCQualityFromNet);
    if (t >= 1577836800) return uint64_t(t) * 1000;
    return serverTimeMs ? serverTimeMs + uint32_t(millis() - serverTimeTick) : 0;
}
void MvtWssGateway::handleWsEvent(void *args, esp_event_base_t, int32_t id, void *data) {
    auto *self = static_cast<MvtWssGateway *>(args);
    if (!self) return;
    if (id == WEBSOCKET_EVENT_CONNECTED) self->socketConnected = true;
    else if (id == WEBSOCKET_EVENT_DISCONNECTED || id == WEBSOCKET_EVENT_CLOSED) {
        LOG_WARN("MVT WSS disconnected event=%d uptime=%u wifi=%d ackAge=%u heartbeatAge=%u", int(id), unsigned(millis()), int(WiFi.status()), unsigned(millis()-self->lastServerAckMs), unsigned(millis()-self->lastHeartbeatMs));
        self->socketConnected = false;
        self->connectionEnded = true;
    }
    else if (id == WEBSOCKET_EVENT_DATA && data) self->receiveFrame(*static_cast<esp_websocket_event_data_t *>(data));
}
void MvtWssGateway::receiveFrame(const esp_websocket_event_data_t &d) {
    if(inputFault)return;
    mvtStressMemoryMark(0,d.data_len>0?unsigned(d.data_len):0);
    // IDF splits large frames into buffer-sized events. Control frames must
    // never be interpreted as JSON or appended to an unfinished text frame.
    if (d.op_code == 8 && d.data_ptr && d.data_len >= 2) {
        uint16_t code = (uint16_t(uint8_t(d.data_ptr[0])) << 8) | uint8_t(d.data_ptr[1]);
        if (code == 4001 || code == 4401 || code == 4403 || code == 4404) peerRejected = true;
    }
    if (d.op_code == 1) { inputFault = true; return; }
    if (d.op_code != 2 && d.op_code != 0) return;
    if (d.payload_len <= 0 || size_t(d.payload_len) > MAX_FRAME || d.payload_offset < 0 || d.data_len < 0) {
        inputFault = true; return;
    }
    if (d.payload_offset == 0) {
        if (!frame.empty()) { inputFault = true; return; }
        // Single producer; consumer can only reduce the queued byte count.
        // Preserve the maximum individual frame, bound its accumulated backlog.
        if(size_t(d.payload_len)>MAX_FRAME-incomingBytes.load()){inputFault=true;return;}
        frameExpected = d.payload_len;
        if (!frame.reserve(frameExpected)) { inputFault = true; return; }
        mvtStressMemoryMark(17,frameExpected);
    }
    if (frameExpected != size_t(d.payload_len) || frame.size() != size_t(d.payload_offset) ||
        size_t(d.data_len) > frameExpected - frame.size() || (!d.data_ptr && d.data_len)) {
        inputFault = true; return;
    }
    if (d.data_len && !frame.append(d.data_ptr, d.data_len)) { inputFault = true; return; }
    if (frame.size() == frameExpected) {
        // Transfer the completed buffer instead of allocating a second full
        // frame. During OTA that spare ~2.9 KiB competes with cJSON's base64
        // string allocation on the ESP32's fragmented internal heap.
        auto *message = new (std::nothrow) MvtWssRxBuffer(std::move(frame));
        if (message) {
#if MVT_WSS_NETWORK_OBSERVER
            const size_t rxSize = message->size();
            const size_t rxQueued = incomingBytes.fetch_add(rxSize) + rxSize;
            const unsigned rxCount = incoming ? unsigned(uxQueueMessagesWaiting(incoming)) + 1u : 0u;
#else
            incomingBytes.fetch_add(message->size());
#endif
            if (!incoming || xQueueSend(incoming, &message, 0) != pdTRUE) {
                incomingBytes.fetch_sub(message->size());delete message; inputFault = true;
            }
#if MVT_WSS_NETWORK_OBSERVER
            else rxPeak.observe(rxCount, unsigned(rxQueued));
#endif
        } else inputFault = true;
        frame.clear(); frameExpected = 0;
    }
}
void MvtWssGateway::disconnectWs() {
#if MVT_WSS_NETWORK_OBSERVER
    if (!retiring && (transport.active() || connecting || authenticated || connectionEnded || inputFault)) {
        sampleClock.stopped();
        observeMemory("disconnect");
    }
#endif
    mvtOtaUpdater.onDisconnect();
    retirementNeedsDelay = retirementNeedsDelay || transport.active() || connecting || connectionEnded.load() || inputFault.load();
    transport.stop();
    retiring = true;
    socketConnected = false; authenticated = false; authSent = false;
    connecting = false; lastServerAckMs = 0;
    awaitingChatId = 0;
    snapshot.clear();
    std::vector<uint32_t>().swap(snapshotNodes);
    if (!transport.active()) finishDisconnect();
}
void MvtWssGateway::finishDisconnect() {
    equipmentEvents.clear();
    // Receiver has joined: releasing its frame is now safe without waiting.
    MvtWssRxBuffer().swap(frame); frameExpected = 0; inputFault = false;
    socketConnected = false; authenticated = false; authSent = false;
    connectionEnded = false; peerRejected = false;
    MvtWssRxBuffer *p;
    while (incoming && xQueueReceive(incoming, &p, 0) == pdTRUE) delete p;
    incomingBytes.store(0); // producer has joined before this drain
    retiring = false;
#if MVT_WSS_NETWORK_OBSERVER
    if (retirementNeedsDelay) observeMemory("retired");
#endif
    if (retirementNeedsDelay) lastConnectAttemptMs = millis();
    retirementNeedsDelay = false;
#if MVT_WSS_STRESS_TEST
    stressSample("retired");stressIdleAt=millis();stressIdlePending=true;
#endif
}
void MvtWssGateway::connectWs() {
    if (transport.active()) { disconnectWs(); return; }
    if (mvtOtaUpdater.workerRunning()) return;
#if MVT_WSS_NETWORK_OBSERVER
    ++observerSession;
    observeMemory("preconnect");
#endif
    LOG_INFO("MVT WSS connect heap=%u largest=%u",ESP.getFreeHeap(),ESP.getMaxAllocHeap());
#if MVT_WSS_STRESS_TEST
    stressSample("preconnect");
#endif
    std::string url = mvtRelayEndpoint(configuredAddress);
    // Relay keys must never be sent in cleartext.
    if (url.compare(0, 6, "wss://") != 0) { authBlocked = true; displayError = "BADURL"; LOG_WARN("MVT requires wss://"); return; }
#if MVT_WSS_STRESS_TEST
    if(mvtStressBefore(millis(),stressBadTargetUntil))url="wss://127.0.0.1:1/ws";
#endif
    if (!transport.start(url, MVT_ROOT_CA, configurationEpoch)) return;
    connecting = true; connectStartedMs = millis(); connectionEnded = false;
}
bool MvtWssGateway::sendDocument(cJSON *p) {
    mvtStressMemoryMark(7);
    if (!p || !socketConnected || retiring || inputFault) return false;
    const char *type = str(p, "type");
    const bool priority = !strcmp(type,"AUTH_GATEWAY") || !strcmp(type,"GATEWAY_HEARTBEAT");
    if(!transport.canSend(priority))return false;
    const uint8_t kind=MvtWssMessageCodec::kind(type);
    const size_t capacity=MvtWssMessageCodec::encode(nullptr,MAX_FRAME,kind,p);
    if(!capacity)return false;
    std::unique_ptr<uint8_t,decltype(&free)> bytes(static_cast<uint8_t *>(malloc(capacity)),free);
    if(!bytes)return false;
    const size_t size=MvtWssMessageCodec::encode(bytes.get(),capacity,kind,p);
    if(!size)return false;
    // Chat remains in outgoing until Relay acknowledges it. Do not also replay
    // the transport copy, which would create an unbounded duplicate chain.
    const bool replay = !priority && strcmp(type,"PRIMARY_KEY_RESULT") && strcmp(type,"GPIO_SETUP_RESULT") && strcmp(type,"EQUIPMENT_RADIO") && strcmp(type,"CHAT_MESSAGE") && strcmp(type,"NODE_UPDATE") && strcmp(type,"NODE_RADIO_ACTIVITY") && !cJSON_IsTrue(get(p, "snapshot"));
    if(!transport.sendOwned(reinterpret_cast<char *>(bytes.get()),size,free,priority,replay))return false;
    bytes.release();
    return true;
}
void MvtWssGateway::publish(cJSON *p) {
    auto owned = json(p);
    bufferEvent(serialize(p));
}
void MvtWssGateway::bufferEvent(std::string text) {
    if (text.empty()) return;
    const size_t budget=16384,cost=text.capacity()+1;
    if(cost>budget){LOG_WARN("MVT offline event exceeds buffer budget; dropped");return;}
    size_t used=0;for(const auto &item:outgoing)used+=item.capacity()+1;
    while (!outgoing.empty()&&(outgoing.size()>=MAX_EVENTS||used+cost>budget)) {
        used-=outgoing.front().capacity()+1;
        outgoing.pop_front(); LOG_WARN("MVT offline event buffer full; oldest event dropped");
    }
    outgoing.push_back(std::move(text));
#if MVT_WSS_NETWORK_OBSERVER
    offlinePeak.observe(unsigned(outgoing.size()), mvtStringBytes(outgoing));
#endif
}
uint8_t MvtWssGateway::effectiveHopLimit() const {
    return config.lora.hop_limit;
}
const char *MvtWssGateway::radioPresetName() const {
    return config.lora.use_preset ? presetName(config.lora.modem_preset) : "CUSTOM";
}
cJSON *MvtWssGateway::gatewayInfo() {
    uint32_t id = nodeDB->getNodeNum();
    cJSON *p = nodeDocument(id);
    if(!p)return nullptr;
    setNumber(p, "deviceRole", config.device.role);
    setString(p, "nodeName", owner.long_name[0] ? owner.long_name : owner.short_name);
    setString(p, "longName", owner.long_name);
    setString(p, "shortName", owner.short_name);
    setString(p, "gatewayType", "WSS");
    cJSON_AddBoolToObject(p, "pkiPrivateChat", true);
    cJSON_AddBoolToObject(p, "recipientKeyRecovery", true);
    cJSON_AddBoolToObject(p, "pkiPrivateWaypoints", true);
    if (auto *diag = mvtWssDiagnosticJson(false,true)) addOwnedItem(p, "lastDisconnectDiag", diag);
    if (auto *diag = mvtWssDiagnosticJson(true,true)) addOwnedItem(p, "lastAttemptDiag", diag);
    if (auto *boot = mvtWssBootJson(true)) addOwnedItem(p, "bootDiagnostic", boot);
    auto *radio = RadioLibInterface::instance;
    if (radio && radio->getFreq() > 0) {
        char frequency[24]; snprintf(frequency, sizeof(frequency), "%.3f MHz", double(radio->getFreq()));
        setString(p, "frequency", frequency);
    }
    char channel[48]; snprintf(channel, sizeof(channel), "%s (Ch %u)", channels.getName(channels.getPrimaryIndex()),
                               unsigned(channels.getPrimaryIndex()));
    setString(p, "channelName", channel);
    setString(p, "region", regionName(config.lora.region));
    setString(p, "modemPreset", config.lora.use_preset ? presetName(config.lora.modem_preset) : "CUSTOM");
    setString(p, "transport", "Direct WSS (WiFi)");
    setString(p, "firmwareVersion", xstr(APP_VERSION));
    setBool(p, "radioConnected", radio && radio->getFreq() > 0);
    setBool(p, "txEnabled", config.lora.tx_enabled);
    setNumber(p, "radioBattery", powerStatus ? powerStatus->getBatteryChargePercent() : 0);
    setNumber(p, "voltage", powerStatus ? powerStatus->getBatteryVoltageMv() / 1000.0 : 0);
    setNumber(p, "hopLimit", effectiveHopLimit());
    setNumber(p, "radioHopLimit", config.lora.hop_limit);
    setBool(p, "hopLimitControl", true);
    setBool(p, "unifiedHopLimit", true);
    setBool(p, "diagnosticStatus", true);
    setBool(p,"otaSupported",mvtOtaUpdater.supported());
    setString(p,"otaModel","heltec-v3");
    setNumber(p,"otaGeneration",MVT_OTA_GENERATION);
    setString(p,"otaTransfer","wss-binary-v1");
    return p;
}
void MvtWssGateway::sendAuthGateway() {
    if(!socketConnected||retiring||inputFault||!transport.canSend(true))return;
    uint8_t frame[768];
    const size_t size=MvtWssMetadata::auth(frame,sizeof(frame),configuredRoom.c_str(),configuredKey.c_str(),
        nodeDB->getNodeNum(),owner.long_name[0]?owner.long_name:owner.short_name,xstr(APP_VERSION));
    authSent=size&&transport.send(reinterpret_cast<const char *>(frame),size,true,false);
    if(authSent)authStartedMs=millis();
}
void MvtWssGateway::sendHeartbeat() {
    if(!socketConnected||retiring||inputFault||!transport.canSend(true))return;
    uint8_t frame[16];const size_t size=MvtWssWire::heartbeat(frame,sizeof(frame),nowMs());
    if(size&&transport.send(reinterpret_cast<const char *>(frame),size,true,false))lastHeartbeatMs=millis();
}
void MvtWssGateway::sendGatewayInfo() {
    if(!authenticated||!socketConnected||retiring||inputFault||!transport.canSend(false))return;
    // Keep optional metadata out of the WiFi emergency reserve. Its diagnostics
    // are native structures, not JSON trees; only existing node domain data is read.
    if(ESP.getFreeHeap()<8192||ESP.getMaxAllocHeap()<2048)return;
    auto node=json(nodeDocument(nodeDB->getNodeNum()));if(!node)return;
    setNumber(node.get(), "deviceRole", config.device.role);
    setString(node.get(),"longName",owner.long_name);setString(node.get(),"shortName",owner.short_name);
    setNumber(node.get(),"radioBattery",powerStatus?powerStatus->getBatteryChargePercent():0);
    setNumber(node.get(),"voltage",powerStatus?powerStatus->getBatteryVoltageMv()/1000.0:0);
    MvtWssMetadata::Info info;info.node=node.get();
    info.nodeName=owner.long_name[0]?owner.long_name:owner.short_name;info.version=xstr(APP_VERSION);
    auto *radio=RadioLibInterface::instance;info.radio=radio&&radio->getFreq()>0;
    char frequency[24]={},channel[48];
    if(info.radio)snprintf(frequency,sizeof(frequency),"%.3f MHz",double(radio->getFreq()));
    snprintf(channel,sizeof(channel),"%s (Ch %u)",channels.getName(channels.getPrimaryIndex()),unsigned(channels.getPrimaryIndex()));
    info.frequency=frequency;info.channel=channel;info.region=regionName(config.lora.region);info.preset=radioPresetName();
    info.tx=config.lora.tx_enabled;info.hopLimit=effectiveHopLimit();info.ota=mvtOtaUpdater.supported();
    info.generation=MVT_OTA_GENERATION;info.sampledAt=nowMs();
    info.hasDisconnect=mvt_wss_last_diagnostic(&info.disconnect);
    info.hasAttempt=mvt_wss_latest_diagnostic(&info.attempt);
    info.hasBoot=mvt_wss_boot_diagnostic(&info.startup);
    const size_t capacity=MvtWssMetadata::encode(nullptr,MAX_FRAME,info);if(!capacity)return;
    std::unique_ptr<uint8_t,decltype(&free)> frame(static_cast<uint8_t *>(malloc(capacity)),free);if(!frame)return;
    const size_t size=MvtWssMetadata::encode(frame.get(),capacity,info);
    if(size&&transport.sendOwned(reinterpret_cast<char *>(frame.get()),size,free,false,false)){
        frame.release();gatewayInfoPending=false;lastGatewayInfoMs=millis();
    }
}
cJSON *MvtWssGateway::nodeDocument(uint32_t id, bool mv) {
    std::string k = key(id, mv);
    auto found = nodes.find(k);
    cJSON *p = found == nodes.end() ? cJSON_CreateObject() : cJSON_Parse(found->second.document.c_str());
    if (!p) p = cJSON_CreateObject();
    setString(p, "nodeKey", k.c_str()); setNumber(p, "nodeId", id); setString(p, "nodeHex", hex(id).c_str());
    auto *n = nodeDB->getMeshNode(id);
    if (n && n->has_user) setNumber(p, "deviceRole", n->user.role);
    if (n && n->has_user && n->user.hw_model) setNumber(p, "boardModelId", n->user.hw_model);
    if (n && !mv) {
        if (n->has_user && n->user.short_name[0]) setString(p, "callsign", n->user.short_name);
        setString(p, "pkiSource", "WSS");
        setNumber(p, "pkiGatewayId", nodeDB->getNodeNum());
        setString(p, "pkiState", pkiConflicts.count(id) ? "CHANGED" : n->has_user && n->user.public_key.size == 32 ? "KNOWN" : "UNKNOWN");
        if (n->has_user && n->user.long_name[0]) setString(p, "longName", n->user.long_name);
        if (n->has_user && n->user.short_name[0]) setString(p, "shortName", n->user.short_name);
        if (n->has_position && (n->position.latitude_i || n->position.longitude_i)) {
            // PositionLite omits precision. Only reuse the cached radius for the same coordinates.
            if (number(p, "lat", NAN) != n->position.latitude_i / 1e7 || number(p, "lon", NAN) != n->position.longitude_i / 1e7)
                cJSON_DeleteItemFromObjectCaseSensitive(p, "precisionBits");
            setNumber(p, "lat", n->position.latitude_i / 1e7); setNumber(p, "lon", n->position.longitude_i / 1e7);
            setNumber(p, "alt", n->position.altitude);
        }
        if (n->has_device_metrics) deviceMetrics(p, n->device_metrics);
        if (n->has_hops_away) setNumber(p, "hops", n->hops_away);
        setNumber(p, "snr", n->snr);
        if (n->last_heard >= 1577836800) setNumber(p, "lastUpdateMs", double(uint64_t(n->last_heard) * 1000));
    }
    if (!get(p, "callsign")) setString(p, "callsign", hex(id).c_str());
    return p;
}
size_t MvtWssGateway::nodeCacheBytes() const {
    // Conservative RAM accounting, including tree links, string capacities,
    // alignment and allocation bookkeeping; SSO strings are counted as well.
    size_t bytes=0;
    for(const auto &n:nodes)
        bytes+=sizeof(decltype(nodes)::value_type)+4*sizeof(void*)+48+n.first.capacity()+1+n.second.document.capacity()+1;
    return bytes;
}
void MvtWssGateway::cacheNode(const std::string &k,const cJSON *p) {
    if(!p)return;
    std::string text=serialize(p);
    if(text.empty())return;
    const size_t cost=sizeof(decltype(nodes)::value_type)+4*sizeof(void*)+48+k.capacity()+1+text.capacity()+1;
    nodes.erase(k);
    if(cost>NODE_CACHE_BUDGET)return; // live update can still be sent below
    const std::string own=key(nodeDB->getNodeNum());
    while(!nodes.empty()&&(nodes.size()>=MAX_NODES||nodeCacheBytes()+cost>NODE_CACHE_BUDGET)){
        auto victim=nodes.end();
        for(auto it=nodes.begin();it!=nodes.end();++it){
            if(it->first==own)continue; // retain local environmental telemetry
            if(victim==nodes.end()||it->second.updated<victim->second.updated)victim=it;
        }
        if(victim==nodes.end())return;
        nodes.erase(victim); // no JSON parsing/allocation during eviction
    }
    CachedNode item;item.document=std::move(text);item.updated=number(p,"lastUpdateMs");
    nodes.emplace(k,std::move(item));
}
void MvtWssGateway::publishNode(cJSON *p) {
    mvtStressMemoryMark(15);
    auto owned = json(p);
    std::string k = str(p, "nodeKey");
    cacheNode(k,p);
    mvtStressMemoryMark(16,nodeCacheBytes());
    if (!authenticated || !nowMs()) return; // Reconnect snapshot contains latest state.
    auto e = json(event("NODE_UPDATE"));
    cJSON_AddStringToObject(e.get(), "nodeKey", k.c_str());
    addOwnedItem(e.get(), "node", owned.release());
    if (!sendDocument(e.get())) snapshotPending = true;
}
void MvtWssGateway::publishWaypoint(cJSON *p) {
    auto owned = json(p);
    std::string id = str(p,"id");
    if(id.empty())id=std::to_string(number(p, "latitude")) + ":" + std::to_string(number(p, "longitude")) + ":" + str(p, "title") + ":" + std::to_string(number(p, "timestampSec"));
    std::string document=serialize(p);
    const size_t overhead=sizeof(decltype(waypoints)::value_type)+64;
    const size_t cost=id.capacity()+document.capacity()+2+overhead;
    waypoints.erase(id);
    if(!document.empty()&&cost<=8192){
        size_t used=0;for(const auto &w:waypoints)used+=w.first.capacity()+w.second.capacity()+2+overhead;
        while(!waypoints.empty()&&(waypoints.size()>=64||used+cost>8192)){
            const auto &w=*waypoints.begin();used-=w.first.capacity()+w.second.capacity()+2+overhead;
            waypoints.erase(waypoints.begin());
        }
        waypoints.emplace(std::move(id),std::move(document));
    }
    auto e = event("WAYPOINT"); addOwnedItem(e, "waypoint", owned.release()); publish(e);
}
void MvtWssGateway::sendSnapshot() {
    mvtStressMemoryMark(5);
    if(!transport.canSend(false))return;
    // Send updates individually to avoid a large heap allocation and avoid
    // deleting portal nodes when the gateway's bounded cache is incomplete.
    if (snapshot.empty()&&snapshotNodes.empty()) {
    LOG_INFO("MVT snapshot NodeDB entries=%u", unsigned(nodeDB->getNumMeshNodes()));
    for (size_t i = 0; i < nodeDB->getNumMeshNodes(); ++i) {
        auto *n = nodeDB->getMeshNodeByIndex(i);
        if (n->num == nodeDB->getNodeNum() || n->is_ignored) continue;
        snapshotNodes.push_back(n->num);
    }
    for (const auto &n : nodes) {
        if (n.first == key(nodeDB->getNodeNum())) continue;
        if (n.first.find("_mv") == std::string::npos && nodeDB->getMeshNode(strtoul(n.first.c_str()+1, nullptr, 16))) continue;
        snapshot.push_back("C" + n.first);
    }
    for (const auto &w : waypoints) {
        snapshot.push_back("W" + w.first);
    }
    }
#if MVT_WSS_NETWORK_OBSERVER
    snapshotPeak.observe(unsigned(snapshot.size()+snapshotNodes.size()),
        unsigned(mvtStringBytes(snapshot)+snapshotNodes.size()*sizeof(uint32_t)));
#endif
    // At most one snapshot item per turn so LoRa processing stays responsive.
    if (!snapshot.empty()||!snapshotNodes.empty()) {
        const bool fromDatabase=!snapshotNodes.empty();
        const std::string item=fromDatabase?std::string():snapshot.front();
        auto e = json(event(!fromDatabase&&item[0] == 'W' ? "WAYPOINT" : "NODE_UPDATE"));
        cJSON_AddBoolToObject(e.get(), "snapshot", true);
        if(fromDatabase)addOwnedItem(e.get(),"node",nodeDocument(snapshotNodes.front()));
        else if (item[0] == 'N')
            addOwnedItem(e.get(), "node", nodeDocument(strtoul(item.c_str() + 2, nullptr, 16)));
        else {
            const std::string *cached=nullptr;
            if(item[0]=='W'){auto found=waypoints.find(item.substr(1));if(found!=waypoints.end())cached=&found->second;}
            else {auto found=nodes.find(item.substr(1));if(found!=nodes.end())cached=&found->second.document;}
            if (!cached) { snapshot.pop_front(); return; }
            addOwnedItem(e.get(), item[0] == 'W' ? "waypoint" : "node", cJSON_Parse(cached->c_str()));
        }
        cJSON *n = cJSON_GetObjectItemCaseSensitive(e.get(), "node");
        // A NodeDB snapshot is historical, not evidence of a fresh RF reply.
        if (n && !get(n, "lastUpdateMs")) setNumber(n, "lastUpdateMs", 0);
        mvtStressMemoryMark(6);
        if (sendDocument(e.get())) {
            if(fromDatabase)snapshotNodes.erase(snapshotNodes.begin());else snapshot.pop_front();
        }
    }
    snapshotPending = !snapshot.empty()||!snapshotNodes.empty();
    if(!snapshotPending)std::vector<uint32_t>().swap(snapshotNodes);
}
void MvtWssGateway::status(uint32_t id, const char *value, const char *encryption, const char *errorCode) {
    if (!id) return;
    auto p = event("CHAT_STATUS_UPDATE"); cJSON_AddNumberToObject(p, "id", id);
    cJSON_AddStringToObject(p, "status", value);
    if (encryption) setString(p, "encryption", encryption);
    if (errorCode) setString(p, "errorCode", errorCode);
    publish(p);
}
meshtastic_MeshPacket *MvtWssGateway::packet(uint32_t target, uint32_t id) {
    if (!router || !target || target == 1 || !config.lora.tx_enabled) return nullptr;
    auto *p = router->allocForSending(); if (!p) return nullptr;
    p->to = target; p->from = nodeDB->getNodeNum(); if (id) p->id = id;
    p->channel = target == NODENUM_BROADCAST ? channels.getPrimaryIndex() : nodeDB->getMeshNodeChannel(target);
    p->hop_limit = effectiveHopLimit(); p->hop_start = p->hop_limit;
    p->want_ack = target != NODENUM_BROADCAST;
    return p;
}
bool MvtWssGateway::transmit(meshtastic_MeshPacket *p) {
    if (!p) return false;
    // Router owns/frees p even on failure. Do not report radio ACK at dispatch.
    return router->sendLocal(p, RX_SRC_LOCAL) == ERRNO_OK;
}
void MvtWssGateway::finishDiagnostic(const Pending &p, bool success, const meshtastic_MeshPacket *mp,
                                   const meshtastic_Telemetry *telemetry) {
    auto e = event(p.kind == "trace" ? (success ? "TRACEROUTE_RESULT" : "TRACEROUTE_TIMEOUT") :
                   p.kind == "env" ? "POLL_ENV_RESULT" : "PING_RESULT");
    cJSON_AddNumberToObject(e, "targetNodeId", p.target); cJSON_AddStringToObject(e, "targetNodeHex", hex(p.target).c_str());
    cJSON_AddStringToObject(e, "nodeKey", p.nodeKey.c_str()); cJSON_AddBoolToObject(e, "isVirtual", p.isVirtual);
    cJSON_AddBoolToObject(e, "success", success);
    if (p.kind == "ping") {
        cJSON_AddBoolToObject(e, "positionReceived", p.positionReceived);
        cJSON_AddBoolToObject(e, "telemetryReceived", p.telemetryReceived);
        cJSON_AddBoolToObject(e, "nodeInfoReceived", p.nodeInfoReceived);
    }
    if (success) {
        const uint32_t elapsed = uint32_t(millis() - p.started);
        cJSON_AddNumberToObject(e, p.kind == "trace" ? "durationMs" : "rttMs", elapsed);
    }
    if (mp) {
        cJSON_AddNumberToObject(e, "snr", mp->rx_snr);
        cJSON_AddNumberToObject(e, "hops", mp->hop_start >= mp->hop_limit ? mp->hop_start - mp->hop_limit : 0);
    }
    if (telemetry && telemetry->which_variant == meshtastic_Telemetry_device_metrics_tag &&
        telemetry->variant.device_metrics.has_battery_level)
        cJSON_AddNumberToObject(e, "batteryPct", std::min(uint32_t(100), telemetry->variant.device_metrics.battery_level));
    if (telemetry && telemetry->which_variant == meshtastic_Telemetry_environment_metrics_tag) {
        const auto &m = telemetry->variant.environment_metrics;
        if (m.has_temperature) setNumber(e, "temperature", m.temperature);
        if (m.has_relative_humidity) setNumber(e, "humidity", m.relative_humidity);
        if (m.has_barometric_pressure) setNumber(e, "pressure", m.barometric_pressure);
        if (m.has_iaq) setNumber(e, "iaq", m.iaq);
        if (m.has_gas_resistance) setNumber(e, "gasResistance", m.gas_resistance);
    }
    if (telemetry && telemetry->which_variant == meshtastic_Telemetry_air_quality_metrics_tag) {
        const auto &m = telemetry->variant.air_quality_metrics;
        if (m.has_pm25_standard || m.has_pm25_environmental) setNumber(e, "pm25", m.has_pm25_standard ? m.pm25_standard : m.pm25_environmental);
        if (m.has_co2) setNumber(e, "co2", m.co2);
        if (m.has_pm_humidity || m.has_co2_humidity) setNumber(e, "humidity", m.has_pm_humidity ? m.pm_humidity : m.co2_humidity);
    }
    if (p.kind == "trace" && mp && success) {
        meshtastic_RouteDiscovery r = meshtastic_RouteDiscovery_init_default;
        if (decodeProto(*mp, &meshtastic_RouteDiscovery_msg, &r)) {
            auto addRoute = [&](const char *name, const uint32_t *ids, size_t count, const int8_t *snr, size_t snrCount) {
                cJSON *a = cJSON_AddArrayToObject(e, name);
                for (size_t i = 0; i < count; ++i) {
                    cJSON *h = cJSON_CreateObject(); cJSON_AddNumberToObject(h, "nodeId", ids[i]);
                    cJSON_AddStringToObject(h, "nodeHex", hex(ids[i]).c_str());
                    auto *n = nodeDB->getMeshNode(ids[i]);
                    cJSON_AddStringToObject(h, "callsign", n && n->has_user ? (n->user.long_name[0] ? n->user.long_name : n->user.short_name) : hex(ids[i]).c_str());
                    if (i < snrCount && snr[i] != INT8_MIN) cJSON_AddNumberToObject(h, "snr", snr[i] / 4.0);
                    cJSON_AddItemToArray(a, h);
                }
            };
            cJSON_AddBoolToObject(e, "outboundKnown", r.route_count > 0 || r.snr_towards_count > 0);
            cJSON_AddBoolToObject(e, "returnRouteKnown", r.route_back_count > 0 || r.snr_back_count > 0);
            addRoute("outbound", r.route, r.route_count, r.snr_towards, r.snr_towards_count);
            addRoute("returnRoute", r.route_back, r.route_back_count, r.snr_back, r.snr_back_count);
            if (r.snr_towards_count > r.route_count && r.snr_towards[r.route_count] != INT8_MIN)
                cJSON_AddNumberToObject(e, "outboundLastSnr", r.snr_towards[r.route_count] / 4.0);
            if (r.snr_back_count > r.route_back_count && r.snr_back[r.route_back_count] != INT8_MIN)
                cJSON_AddNumberToObject(e, "returnLastSnr", r.snr_back[r.route_back_count] / 4.0);
        }
    }
    publish(e);
}
void MvtWssGateway::acceptVerifiedContact(const meshtastic_SharedContact &contact) {
    // Only an explicit, successfully stored manual verification resolves a conflict.
    // Matching NodeInfo from the air must never clear the sticky warning.
    auto *saved = nodeDB->getMeshNode(contact.node_num);
    if (!contact.manually_verified || !contact.has_user || contact.should_ignore ||
        contact.user.public_key.size != 32 || !saved || !saved->has_user ||
        !(saved->bitfield & NODEINFO_BITFIELD_IS_KEY_MANUALLY_VERIFIED_MASK) ||
        saved->user.public_key.size != 32 ||
        memcmp(saved->user.public_key.bytes, contact.user.public_key.bytes, 32) != 0) return;
    if (pkiConflicts.erase(contact.node_num)) publishNode(nodeDocument(contact.node_num, false));
}

bool MvtWssGateway::equipmentKeyTag(uint8_t channel, char (&tag)[65]) {
    if (channel >= channels.getNumChannels() || strcmp(channels.getName(channel), "gpio")) return false;
    auto key = channels.getKey(channel);
    uint8_t digest[32];
    if ((key.length != 16 && key.length != 32) || mbedtls_sha256_ret(key.bytes, key.length, digest, 0)) return false;
    for (unsigned i = 0; i < sizeof(digest); ++i) snprintf(tag + i * 2, 3, "%02x", digest[i]);
    return true;
}

void MvtWssGateway::sendEquipmentEvent(cJSON *message) {
    if (!message || !authenticated || retiring || inputFault) return;
    if (equipmentEvents.empty() && sendDocument(message)) return;
    // A radio burst may race the current TLS write. Never carry radio replies
    // across sessions; reliable sensors retry until their durable receipt.
    if (equipmentEvents.size() < 8) {
        auto text = serialize(message);
        if (!text.empty() && text.size() < 512) equipmentEvents.push_back(std::move(text));
    }
}

static bool saveWssChannel(meshtastic_ChannelFile &staged, unsigned slot) {
    std::unique_ptr<uint8_t[]> data(new(std::nothrow) uint8_t[meshtastic_ChannelFile_size]);
    if (!data) return false;
    auto stream = pb_ostream_from_buffer(data.get(),meshtastic_ChannelFile_size);
    if (!pb_encode(&stream,&meshtastic_ChannelFile_msg,&staged)) return false;
    SafeFile file(channelFileName,true);
    if (file.write(data.get(),stream.bytes_written)!=stream.bytes_written || !file.close()) return false;
    channels.setChannel(staged.channels[slot]);
    channels.onConfigChanged();
    return true;
}

void MvtWssGateway::primaryChannelKey(const cJSON *cmd) {
    const char *request = str(cmd,"requestId");
    uint32_t target = 0;
    if (strlen(request)!=36 || !identifier(cmd,"nodeId",target) || target!=nodeDB->getNodeNum()) return;
    auto result = json(event("PRIMARY_KEY_RESULT"));
    if (!result) return;
    setString(result.get(),"requestId",request);
    const unsigned slot = channels.getPrimaryIndex();
    auto execute = [&]() -> const char * {
        if (config.security.is_managed || owner.is_licensed || mvtOtaUpdater.active()) return "LOCKED";
        if (slot>=channelFile.channels_count || channelFile.channels[slot].index!=int(slot) ||
            channelFile.channels[slot].role!=meshtastic_Channel_Role_PRIMARY ||
            !channelFile.channels[slot].has_settings) return "UNAVAILABLE";
        const auto &current = channelFile.channels[slot].settings.psk;
        const char *action = str(cmd,"action");
        if (!strcmp(action,"write")) {
            uint32_t expectedSlot = 0;
            uint8_t expected[32], replacement[32];
            size_t n = 0, size = 0;
            auto decode = [&](const char *field,uint8_t *data,size_t &length) {
                const auto *item = get(cmd,field);
                if (!cJSON_IsString(item)) return false;
                auto *encoded = reinterpret_cast<const uint8_t *>(item->valuestring);
                return !mbedtls_base64_decode(data,32,&length,encoded,strlen(item->valuestring));
            };
            if (!identifier(cmd,"slot",expectedSlot) || slot!=expectedSlot ||
                !decode("expected",expected,n) || n!=current.size || memcmp(expected,current.bytes,n)) return "CHANGED";
            if (!decode("replacement",replacement,size) ||
                !(size==16 || size==32 || (size==1 && replacement[0]==1))) return "INVALID_KEY";
            if (size!=current.size || memcmp(current.bytes,replacement,size)) {
                std::unique_ptr<meshtastic_ChannelFile> staged(new(std::nothrow) meshtastic_ChannelFile(channelFile));
                if (!staged) return "SAVE_FAILED";
                auto &key = staged->channels[slot].settings.psk;
                memset(key.bytes,0,sizeof(key.bytes));
                memcpy(key.bytes,replacement,size);
                key.size=size;
                if (!saveWssChannel(*staged,slot)) return "SAVE_FAILED";
            }
        } else if (strcmp(action,"read")) return "INVALID_KEY";
        const auto &saved=channelFile.channels[slot].settings.psk;
        auto *encoded=MvtWssMessageCodec::byteString(saved.bytes,saved.size,false);
        if (!encoded) return "UNAVAILABLE";
        cJSON_AddItemToObject(result.get(),"saved",encoded);
        setNumber(result.get(),"slot",slot);
        return "OK";
    };
    setString(result.get(),"status",execute());
    sendDocument(result.get());
}

void MvtWssGateway::configureEquipmentChannel(const cJSON *cmd) {
    uint32_t target = 0;
    const char *request = str(cmd, "requestId");
    if (strlen(request) != 36 || !identifier(cmd,"nodeId",target) || target != nodeDB->getNodeNum()) return;
    char revision[65] = {};
    auto apply = [&]() -> const char * {
        if (config.security.is_managed || owner.is_licensed || mvtOtaUpdater.active()) return "LOCKED";
        const char *encoded = str(cmd,"psk");
        uint8_t raw[32]; size_t size = 0;
        if (mbedtls_base64_decode(raw,sizeof(raw),&size,reinterpret_cast<const uint8_t *>(encoded),strlen(encoded))) return "INVALID_KEY";
        std::unique_ptr<meshtastic_ChannelFile> staged(new(std::nothrow) meshtastic_ChannelFile(channelFile));
        if (!staged) return "FAILED";
        int slot = -1;
        auto matches = [&](int i) {
            auto current = channels.getKey(i);
            return current.length == int(size) && !memcmp(raw,current.bytes,size);
        };
        auto fingerprint = [&](int i, char (&tag)[65]) {
            // Include slot and effective key (a secondary can inherit its primary key).
            const auto effective = channels.getKey(i);
            uint8_t digest[32], data[34] = {uint8_t(i),uint8_t(effective.length)};
            memcpy(data+2,effective.bytes,32);
            if (mbedtls_sha256_ret(data,sizeof(data),digest,0)) return false;
            for(unsigned j=0;j<32;++j) snprintf(tag+2*j,3,"%02x",digest[j]);
            return true;
        };
        const char *status = mvtPrepareGpio(*staged,channels.getPrimaryIndex(),raw,size,str(cmd,"expected"),revision,slot,matches,fingerprint);
        if (strcmp(status,"CREATED") && strcmp(status,"UPDATED")) return status;
        if (!saveWssChannel(*staged,slot)) return "SAVE_FAILED";
        return status;
    };
    const char *status = apply();
    auto result = json(event("GPIO_SETUP_RESULT"));
    setString(result.get(),"requestId",request);
    setString(result.get(),"status",status);
    if (!strcmp(status,"CONFLICT")) setString(result.get(),"revision",revision);
    sendEquipmentEvent(result.get());
}

void MvtWssGateway::equipmentTransmit(const cJSON *cmd) {
    uint32_t id = 0, target = 0, source = 0;
    if (!identifier(cmd, "id", id) || !id || !identifier(cmd, "from", source) ||
        source != nodeDB->getNodeNum() || !identifier(cmd, "to", target) ||
        target <= 1 || target == UINT32_MAX || target == source) return;
    auto fail = [&](const char *reason) {
        auto e = json(event("EQUIPMENT_RADIO"));
        setNumber(e.get(), "id", id); setString(e.get(), "error", reason); sendEquipmentEvent(e.get());
    };
    char tag[65]; unsigned channel = 0;
    for (; channel < channels.getNumChannels(); ++channel)
        if (equipmentKeyTag(channel, tag) && !strcmp(tag, str(cmd, "keyTag"))) break;
    if (channel == channels.getNumChannels()) { fail("EQUIPMENT_GPIO_KEY_MISMATCH"); return; }
    const int port = int(number(cmd, "port"));
    uint8_t data[128]; size_t size = 0;
    const char *b64 = str(cmd, "payload");
    if ((port != 2 && port != 10) || mbedtls_base64_decode(data, sizeof(data), &size,
        reinterpret_cast<const uint8_t *>(b64), strlen(b64)) || !size) return;
    auto *p = packet(target, id);
    if (!p) { fail("EQUIPMENT_RADIO_TX_FAILED"); return; }
    p->channel = channel;
    p->want_ack = jsonBool(cmd, "wantAck");
    p->decoded.want_response = jsonBool(cmd, "wantResponse");
    p->decoded.portnum = static_cast<meshtastic_PortNum>(port);
    p->decoded.payload.size = size;
    memcpy(p->decoded.payload.bytes, data, size);
    // sendLocal interprets channel index zero as "choose from NodeDB".
    // This validated unicast must keep the explicitly matched gpio channel.
    if (!router->getQueueStatus().maxlen) {
        packetPool.release(p); fail("EQUIPMENT_RADIO_TX_FAILED"); return;
    }
    if (router->send(p) != ERRNO_OK) fail("EQUIPMENT_RADIO_TX_FAILED");
}

ProcessMessage MvtWssGateway::handleReceived(const meshtastic_MeshPacket &mp) {
    if (!wantPacket(&mp) || mp.decoded.payload.size > sizeof(mp.decoded.payload.bytes)) return ProcessMessage::CONTINUE;
    uint32_t from = mp.from ? mp.from : nodeDB->getNodeNum();
    bool local = from == nodeDB->getNodeNum();
    const auto port = mp.decoded.portnum;
    if (!local && authenticated && !mp.pki_encrypted && mp.id && (mp.to == nodeDB->getNodeNum() || mp.to == UINT32_MAX) &&
        (port == 2 || port == 5 || port == 10) && mp.decoded.payload.size <= 128) {
        char tag[65];
        bool equipmentChannel = equipmentKeyTag(mp.channel, tag);
        // RemoteHardware broadcasts GPIOS_CHANGED on the primary channel.
        // It is only a wake-up hint. Relay obtains levels with a keyed GPIO read.
        if (!equipmentChannel && mp.to == UINT32_MAX && port == 2 && mp.channel == channels.getPrimaryIndex()) {
            meshtastic_HardwareMessage hw = meshtastic_HardwareMessage_init_default;
            if (decodeProto(mp, &meshtastic_HardwareMessage_msg, &hw) && hw.type == meshtastic_HardwareMessage_Type_GPIOS_CHANGED)
                for (unsigned i = 0; i < channels.getNumChannels() && !equipmentChannel; ++i)
                    equipmentChannel = equipmentKeyTag(i, tag);
        }
        if (equipmentChannel) {
            auto e = json(event("EQUIPMENT_RADIO"));
            setNumber(e.get(), "from", from); setNumber(e.get(), "to", mp.to); setNumber(e.get(), "id", mp.id);
            setNumber(e.get(), "requestId", mp.decoded.request_id); setNumber(e.get(), "port", port);
            setString(e.get(), "keyTag", tag);
            cJSON_AddItemToObject(e.get(), "payload", MvtWssMessageCodec::byteString(mp.decoded.payload.bytes, mp.decoded.payload.size, false));
            sendEquipmentEvent(e.get());
            return ProcessMessage::CONTINUE;
        }
    }
    // Only live received packets prove activity; NodeDB snapshots never do.
    // Drop offline activity reports instead of replaying them after reconnection.
    if (!local && authenticated && mp.id && mp.rx_time >= 1577836800) {
        auto heard = json(event("NODE_RADIO_ACTIVITY"));
        setNumber(heard.get(), "from", from);
        setNumber(heard.get(), "id", mp.id);
        setNumber(heard.get(), "rxAt", double(uint64_t(mp.rx_time) * 1000));
        sendDocument(heard.get());
    }

    if (!local && mp.decoded.portnum == meshtastic_PortNum_NODEINFO_APP) {
        meshtastic_User user = meshtastic_User_init_default;
        auto *known = nodeDB->getMeshNode(from);
        if (decodeProto(mp, &meshtastic_User_msg, &user) && user.public_key.size == 32 && known && known->user.public_key.size == 32 &&
            memcmp(user.public_key.bytes, known->user.public_key.bytes, 32) != 0) {
            if (pkiConflicts.size() < MAX_NODES) pkiConflicts.insert(from);
        }
    }
    uint32_t request = mp.decoded.request_id;
    meshtastic_Telemetry telemetry = meshtastic_Telemetry_init_default;
    bool hasTelemetry = mp.decoded.portnum == meshtastic_PortNum_TELEMETRY_APP &&
        decodeProto(mp, &meshtastic_Telemetry_msg, &telemetry);
    if (hasTelemetry && !mp.decoded.want_response && telemetry.which_variant == meshtastic_Telemetry_environment_metrics_tag) {
        const auto &env = telemetry.variant.environment_metrics;
        if ((env.has_iaq && env.iaq <= 500) || (env.has_gas_resistance && env.gas_resistance >= 0 && env.gas_resistance <= 1000000)) {
            const uint32_t now = millis();
            expireAirEnvironment(now);
            const auto entry = std::find_if(recentAirEnvironment.begin(), recentAirEnvironment.end(),
                [from](const std::pair<uint32_t, uint32_t> &item) { return item.first == from; });
            if (entry != recentAirEnvironment.end()) recentAirEnvironment.erase(entry);
            if (recentAirEnvironment.size() >= MAX_NODES) recentAirEnvironment.pop_front();
            recentAirEnvironment.emplace_back(from, now);
        }
    }
    if(mp.decoded.portnum==meshtastic_PortNum_ROUTING_APP && mp.to==nodeDB->getNodeNum() && !mp.decoded.want_response) {
        meshtastic_Routing routing=meshtastic_Routing_init_default;
        if(decodeProto(mp,&meshtastic_Routing_msg,&routing) && routing.which_variant==meshtastic_Routing_error_reason_tag && routing.error_reason!=meshtastic_Routing_Error_NONE) {
            for(auto it=airPolls.begin();it!=airPolls.end();) {
                if(from==it->target)for(unsigned i=it->first;i<it->sent;++i)if(request==it->ids[i])it->completed|=1U<<i;
                if(it->completed==3){airResult(*it,true,it->values.empty()?"AIR_SENSOR_NO_DATA":"AIR_SENSOR_PARTIAL");it=airPolls.erase(it);}else ++it;
            }
        }
    }
    if (hasTelemetry && !mp.decoded.want_response && mp.to == nodeDB->getNodeNum()) {
        for (auto it=airPolls.begin();it!=airPolls.end();) {
            const bool env=telemetry.which_variant==meshtastic_Telemetry_environment_metrics_tag;
            const bool air=telemetry.which_variant==meshtastic_Telemetry_air_quality_metrics_tag;
            const unsigned index=air?1:0;
            if (from!=it->target || (!env&&!air) || index<it->first || it->sent<=index || (!request&&std::count_if(airPolls.begin(),airPolls.end(),[from,index](const AirPoll &p){return p.target==from&&index>=p.first&&p.sent>index;})>1) || (request&&request!=it->ids[index])) { ++it;continue; }
            if(env){
                it->environmentReceived=true;
                const auto &m=telemetry.variant.environment_metrics;
                if(m.has_iaq&&m.iaq<=500)it->values["iaq"]=m.iaq;
                if(m.has_gas_resistance&&std::isfinite(m.gas_resistance)&&m.gas_resistance>=0&&m.gas_resistance<=1000000)it->values["gasResistance"]=m.gas_resistance;
            } else {
                it->airReceived=true;
                const auto &m=telemetry.variant.air_quality_metrics;
                if(m.has_pm25_standard&&m.pm25_standard<=1000000)it->values["pm25"]=m.pm25_standard;
                else if(!m.has_pm25_standard&&m.has_pm25_environmental&&m.pm25_environmental<=1000000)it->values["pm25"]=m.pm25_environmental;
                if(m.has_co2&&m.co2<=1000000)it->values["co2"]=m.co2;
            }
            it->completed|=1U<<index;
            bool final=it->completed==3;
            if(!it->values.empty()||final)airResult(*it,final,final&&it->values.empty()?"AIR_SENSOR_NO_DATA":nullptr);
            if(final)it=airPolls.erase(it);else ++it;
        }
    }
    mvt::Payload mv;
    bool hasMv = mp.decoded.portnum == meshtastic_PortNum_PRIVATE_APP &&
        mvt::decode(mp.decoded.payload.bytes, mp.decoded.payload.size, mv);
    for (auto &poll : polls) {
        if (from != poll.command.target) continue;
        for (unsigned i = 0; i < poll.sent; ++i) {
            const unsigned kind = poll.needsInfo ? i : i + 1;
            bool correlated = request == poll.ids[i] && mp.to == nodeDB->getNodeNum();
            if (poll.command.isVirtual && hasMv && !(mv.flags & (1 | 2 | 8))) correlated = true;
            if (!correlated || (poll.replies & (1 << i))) continue;
            bool valid = false;
            if (kind == 0 && mp.decoded.portnum == meshtastic_PortNum_NODEINFO_APP) {
                meshtastic_User user = meshtastic_User_init_default;
                valid = decodeProto(mp, &meshtastic_User_msg, &user);
                if (valid) poll.command.nodeInfoReceived = true;
            } else if (kind == 1 && (mp.decoded.portnum == meshtastic_PortNum_POSITION_APP || hasMv)) {
                meshtastic_Position pos = meshtastic_Position_init_default;
                valid = hasMv || decodeProto(mp, &meshtastic_Position_msg, &pos);
                if (valid) poll.command.positionReceived = true;
            } else if (kind == 2 && hasTelemetry && telemetry.which_variant == meshtastic_Telemetry_device_metrics_tag) {
                valid = true; poll.command.telemetryReceived = true;
            }
            if (valid) {
                poll.replies |= 1 << i;
                {
                    // Report a genuine correlated response promptly; remaining requests still run.
                    finishDiagnostic(poll.command, true, &mp, hasTelemetry ? &telemetry : nullptr);
                }
            }
        }
    }
    // Delivery proof must match request ID AND the intended peer, never a
    // relay's implicit ACK or our own local router acknowledgement.
    for (auto it = pending.begin(); it != pending.end();) {
        bool matches = it->id && request == it->id && from == it->target && mp.to == nodeDB->getNodeNum();
        bool unsolicitedMv = it->isVirtual && it->kind == "ping" && hasMv && from == it->target &&
            !(mv.flags & (1 | 2 | 8));
        const bool chatAck = it->kind == "chat" || it->kind == "latechat";
        if (chatAck && request == it->id && mp.decoded.portnum == meshtastic_PortNum_ROUTING_APP) {
            meshtastic_Routing routing = meshtastic_Routing_init_default;
            if (decodeProto(mp, &meshtastic_Routing_msg, &routing) && routing.which_variant == meshtastic_Routing_error_reason_tag) {
                bool delivered = matches && routing.error_reason == meshtastic_Routing_Error_NONE;
                bool failed = (matches || local) && routing.error_reason != meshtastic_Routing_Error_NONE;
                if (delivered || failed) { status(it->id, delivered ? "DELIVERED" : "FAILED"); it = pending.erase(it); continue; }
            }
        } else if (!chatAck && (matches || unsolicitedMv)) {
            if(mp.decoded.portnum==meshtastic_PortNum_ROUTING_APP) {
                meshtastic_Routing routing=meshtastic_Routing_init_default;
                if(decodeProto(mp,&meshtastic_Routing_msg,&routing)&&routing.which_variant==meshtastic_Routing_error_reason_tag&&routing.error_reason!=meshtastic_Routing_Error_NONE) {
                    finishDiagnostic(*it,false);it=pending.erase(it);continue;
                }
            }
            bool valid = it->kind == "trace" ? mp.decoded.portnum == meshtastic_PortNum_TRACEROUTE_APP :
                it->kind == "env" ? hasTelemetry && (telemetry.which_variant == meshtastic_Telemetry_environment_metrics_tag ||
                                                      telemetry.which_variant == meshtastic_Telemetry_air_quality_metrics_tag) :
                hasMv || (hasTelemetry && telemetry.which_variant == meshtastic_Telemetry_device_metrics_tag);
            if (valid) {
                if (it->kind == "trace") {
                    meshtastic_RouteDiscovery route = meshtastic_RouteDiscovery_init_default;
                    valid = decodeProto(mp, &meshtastic_RouteDiscovery_msg, &route);
                }
                if (valid) {
                    finishDiagnostic(*it, true, &mp, hasTelemetry ? &telemetry : nullptr);
                    it = pending.erase(it); continue;
                }
            }
        }
        ++it;
    }
    if (local && hasTelemetry && !mp.decoded.want_response) {
        auto n = json(nodeDocument(from));
        if (telemetry.which_variant == meshtastic_Telemetry_environment_metrics_tag)
            environmentMetrics(n.get(), telemetry.variant.environment_metrics, sampleTime(telemetry.time, nowMs()), nowMs());
        if (telemetry.which_variant == meshtastic_Telemetry_air_quality_metrics_tag)
            airMetrics(n.get(), telemetry.variant.air_quality_metrics, sampleTime(telemetry.time, nowMs()), nowMs());
        cacheNode(key(from),n.get());
        if (authenticated) sendHeartbeat();
    }
    if (local || mp.decoded.want_response) return ProcessMessage::CONTINUE;
    uint64_t identity = (uint64_t(from) << 32) | mp.id;
    if (std::find(seenPackets.begin(), seenPackets.end(), identity) != seenPackets.end()) return ProcessMessage::CONTINUE;
    if (seenPackets.size() >= 128) seenPackets.pop_front();
    seenPackets.push_back(identity);
    uint32_t hops = mp.hop_start >= mp.hop_limit ? mp.hop_start - mp.hop_limit : 0;
    auto n = json(nodeDocument(from, hasMv));
    setNumber(n.get(), "lastUpdateMs", double(nowMs())); setNumber(n.get(), "snr", mp.rx_snr);
    setNumber(n.get(), "rssi", mp.rx_rssi); setNumber(n.get(), "hops", hops);
    if (hasMv) {
        auto hardware=json(nodeDocument(from,false));
        const std::string known=str(hardware.get(),"callsign");
        const bool coordinator=mv.name.compare(0,4,"MVT_")==0;
        const std::string sender=coordinator||mv.name=="METEO_BOT"||known.empty()||known[0]=='!'?mv.name:known;
        std::string classification=mv.name+" "+mv.comment;
        std::transform(classification.begin(),classification.end(),classification.begin(),[](unsigned char c){return char(std::tolower(c));});
        const bool target=mv.icon==5||classification.find("target")!=std::string::npos;
        const bool fast=classification.find("fast location")!=std::string::npos;
        if (mv.flags & 8) {
            std::string k = key(from, true); nodes.erase(k);
            auto e = event("NODE_REMOVE"); cJSON_AddStringToObject(e, "nodeKey", k.c_str()); publish(e);
            return ProcessMessage::CONTINUE;
        }
        setBool(n.get(), "isMovetain", true); setBool(n.get(), "isBeaconActive", !(mv.flags & (1 | 2)));
        setString(n.get(), "callsign", mv.name.empty() ? hex(from).c_str() : mv.name.c_str());
        setString(n.get(), "mvColor", mvt::colors[mv.color < 9 ? mv.color : 0]);
        setString(n.get(), "mvIcon", mvt::icons[mv.icon < 6 ? mv.icon : 0]);
        setNumber(n.get(), "phoneBattery", mv.battery); setNumber(n.get(), "battery", mv.battery);
        setBool(n.get(), "phoneCharging", mv.charging);
        if (!(mv.flags & 2)) { setNumber(n.get(), "lat", mv.lat); setNumber(n.get(), "lon", mv.lon); }
        if (mv.flags & 16) setNumber(n.get(), "alt", mv.altitude);
        if (mv.flags & 32) setNumber(n.get(), "heartRate", mv.heartRate);
        else if (!(mv.flags & (1 | 2))) cJSON_DeleteItemFromObjectCaseSensitive(n.get(), "heartRate");
        if (!(mv.flags & (1 | 2))) publishNode(n.release());
        if (mv.flags & (1 | 2 | 4)) {
            auto msg = cJSON_CreateObject();
            cJSON_AddNumberToObject(msg, "id", mp.id); cJSON_AddNumberToObject(msg, "senderId", from);
            cJSON_AddNumberToObject(msg, "recipientId", mp.to);
            if (mp.to != NODENUM_BROADCAST) cJSON_AddStringToObject(msg, "encryption", mp.pki_encrypted ? "PKI" : "CHANNEL");
            cJSON_AddStringToObject(msg, "senderCallsign", sender.c_str());
            cJSON_AddStringToObject(msg, "text", mv.comment.c_str());
            cJSON_AddBoolToObject(msg, "viaMecc", (mv.flags & 2) && (mv.flags & 0x40));
            cJSON_AddNumberToObject(msg, "timestampMs", double(nowMs()));
            cJSON_AddBoolToObject(msg, "isSos", mv.flags & 4); cJSON_AddNumberToObject(msg, "hops", hops);
            cJSON_AddStringToObject(msg, "status", "RECEIVED");
            if ((mv.flags & (1 | 4)) && (mv.lat != 0 || mv.lon != 0)) {
                auto wp = cJSON_CreateObject();
                const bool sos = mv.flags & 4;
                std::string title = !mv.comment.empty() && !(sos && (mv.comment == "SOS" || mv.comment == u8"СОС"))
                    ? mv.comment : sos ? "SOS Emergency" : target ? "Target Point" : fast ? "Fast Location" : "Waypoint";
                if(title=="Target Point - Target Point")title="Target Point";
                cJSON_AddStringToObject(wp, "title", title.c_str());
                cJSON_AddStringToObject(wp, "comment", ("From " + sender).c_str());
                cJSON_AddNumberToObject(wp, "latitude", mv.lat); cJSON_AddNumberToObject(wp, "longitude", mv.lon);
                cJSON_AddNumberToObject(wp, "altitude", mv.altitude); cJSON_AddNumberToObject(wp, "timestampSec", double(nowMs() / 1000));
                cJSON_AddBoolToObject(wp, "isRadio", true); cJSON_AddBoolToObject(wp, "isTarget", target);
                cJSON_AddBoolToObject(wp, "isSos", sos);
                const auto id=radioWaypointId(wp,from,mp.id);if(!id.empty())setString(wp,"id",id.c_str());
                publishWaypoint(cJSON_Duplicate(wp, true)); addOwnedItem(msg, "waypoint", wp);
            }
            auto e = event("CHAT_MESSAGE"); addOwnedItem(e, "message", msg); publish(e);
        }
    } else if (mp.decoded.portnum == meshtastic_PortNum_TEXT_MESSAGE_APP) {
        auto msg = cJSON_CreateObject();
        std::string text(reinterpret_cast<const char *>(mp.decoded.payload.bytes), mp.decoded.payload.size);
        cJSON_AddNumberToObject(msg, "id", mp.id); cJSON_AddNumberToObject(msg, "senderId", from);
        cJSON_AddNumberToObject(msg, "recipientId", mp.to);
            if (mp.to != NODENUM_BROADCAST) cJSON_AddStringToObject(msg, "encryption", mp.pki_encrypted ? "PKI" : "CHANNEL"); cJSON_AddStringToObject(msg, "senderCallsign", str(n.get(), "callsign"));
        cJSON_AddStringToObject(msg, "text", text.c_str()); cJSON_AddNumberToObject(msg, "timestampMs", double(nowMs()));
        cJSON_AddBoolToObject(msg, "isSos", false); cJSON_AddStringToObject(msg, "status", "RECEIVED");
        cJSON_AddNumberToObject(msg, "hops", hops);
        auto e = event("CHAT_MESSAGE"); addOwnedItem(e, "message", msg); publish(e);
    } else if (mp.decoded.portnum == meshtastic_PortNum_POSITION_APP) {
        meshtastic_Position p = meshtastic_Position_init_default;
        if (decodeProto(mp, &meshtastic_Position_msg, &p)) {
            const bool fix = p.has_latitude_i && p.has_longitude_i && (p.latitude_i || p.longitude_i) &&
                             p.latitude_i >= -900000000 && p.latitude_i <= 900000000 &&
                             p.longitude_i >= -1800000000 && p.longitude_i <= 1800000000;
            setBool(n.get(), "gpsFix", fix);
            if (fix) {
                setNumber(n.get(), "precisionBits", p.precision_bits <= 32 ? p.precision_bits : 0);
                setNumber(n.get(), "lat", p.latitude_i / 1e7); setNumber(n.get(), "lon", p.longitude_i / 1e7);
                setNumber(n.get(), "alt", p.altitude); setNumber(n.get(), "lastPositionMs", double(nowMs()));
            }
            publishNode(n.release());
        }
    } else if (hasTelemetry) {
        if (telemetry.which_variant == meshtastic_Telemetry_device_metrics_tag) deviceMetrics(n.get(), telemetry.variant.device_metrics);
        if (telemetry.which_variant == meshtastic_Telemetry_environment_metrics_tag) environmentMetrics(n.get(), telemetry.variant.environment_metrics, sampleTime(telemetry.time, nowMs()), nowMs());
        if (telemetry.which_variant == meshtastic_Telemetry_air_quality_metrics_tag) airMetrics(n.get(), telemetry.variant.air_quality_metrics, sampleTime(telemetry.time, nowMs()), nowMs());
        if (telemetry.which_variant == meshtastic_Telemetry_health_metrics_tag && telemetry.variant.health_metrics.has_heart_bpm)
            setNumber(n.get(), "heartRate", telemetry.variant.health_metrics.heart_bpm);
        publishNode(n.release());
    } else if (mp.decoded.portnum == meshtastic_PortNum_NODEINFO_APP) {
        meshtastic_User u = meshtastic_User_init_default;
        if (decodeProto(mp, &meshtastic_User_msg, &u)) {
            setString(n.get(), "callsign", u.short_name[0] ? u.short_name : hex(from).c_str());
            setNumber(n.get(), "deviceRole", u.role);
            if (u.hw_model) setNumber(n.get(), "boardModelId", u.hw_model);
            setString(n.get(), "longName", u.long_name); setString(n.get(), "shortName", u.short_name); publishNode(n.release());
        }
    } else if (mp.decoded.portnum == meshtastic_PortNum_WAYPOINT_APP) {
        meshtastic_Waypoint w = meshtastic_Waypoint_init_default;
        if (decodeProto(mp, &meshtastic_Waypoint_msg, &w)) {
            auto wp = cJSON_CreateObject(); cJSON_AddStringToObject(wp, "title", w.name);
            cJSON_AddStringToObject(wp, "comment", w.description); cJSON_AddNumberToObject(wp, "latitude", w.latitude_i / 1e7);
            cJSON_AddNumberToObject(wp, "longitude", w.longitude_i / 1e7);
            cJSON_AddNumberToObject(wp, "timestampSec", double(nowMs() / 1000));
            cJSON_AddBoolToObject(wp, "isRadio", true); cJSON_AddBoolToObject(wp, "isTarget", strstr(w.name, "Target") != nullptr);
            const auto id=radioWaypointId(wp,from,mp.id);if(!id.empty())setString(wp,"id",id.c_str());
            publishWaypoint(wp);
        }
    }
    return ProcessMessage::CONTINUE;
}

void MvtWssGateway::handleIncomingCommand(const uint8_t *data,size_t size) {
    MvtWssWire::View view;
    if(!MvtWssWire::decode(data,size,view)){inputFault=true;return;}
    const bool allowed=view.kind==2||view.kind==3||view.kind==5||view.kind==11||(view.kind>=22&&view.kind<=34)||view.kind==36||view.kind==38||view.kind==40;
    if(!allowed){inputFault=true;return;}
    if(view.kind==24){
        if(!authenticated||authBlocked)return;
        MvtWssWire::FirmwareChunk chunk;
        if(!MvtWssWire::firmwareChunk(data,size,chunk)){inputFault=true;return;}
        mvtOtaUpdater.chunkBinary(chunk);return;
    }
    auto *document=MvtWssMessageCodec::decode(data,size);
    if(!document){inputFault=true;return;}
    if(view.kind==23)setString(document,"transfer","wss-binary-v1");
    handleIncomingDocument(document);
}
void MvtWssGateway::handleIncomingDocument(cJSON *document) {
    auto j=json(document);
    if(!j||!cJSON_IsObject(j.get()))return;
    const std::string type = str(j.get(), "type");
    if (type == "ERROR") {
        const std::string code = str(j.get(), "code");
        const bool permanent = code == "INVALID_RELAY_KEY" || code == "INVALID_AUTH" ||
            code == "INVALID_ROOM_ID" || code == "ROOM_NOT_FOUND" || code == "GATEWAY_REPLACED" ||
            code == "ADMIN_RESTRICTED" || code == "ROOM_ACCESS_CHANGED" || code == "ACCOUNT_DELETING";
        if (permanent) {
            authBlocked = true;
            displayError = code == "INVALID_RELAY_KEY" ? "BADKEY" : code == "ROOM_NOT_FOUND" ? "NOROOM" :
                code == "GATEWAY_REPLACED" ? "TAKEN" : "BLOCK";
        } else if (!authenticated || code == "NOT_AUTHENTICATED") {
            // Temporary errors never latch authBlocked. Failed-auth throttling
            // on the Relay expires after fifteen minutes.
            retryDelayMs = code == "RATE_LIMITED" ? 900000 : 30000;
            displayError = nullptr;
            disconnectWs();
        }
        return;
    }
    if (type == "AUTH_GATEWAY_SUCCESS") {
        // The persisted device setting is authoritative on reconnect.
        if (!authSent) return;
        authenticated = true; displayError = nullptr; retryDelayMs = 15000; snapshotPending = true; lastServerAckMs = millis();
#if MVT_WSS_NETWORK_OBSERVER
        sampleClock.authenticated(uint32_t(esp_timer_get_time()/1000));
        observeMemory("authenticated");
#endif
        LOG_INFO("MVT WSS authenticated"); lastHeartbeatMs = 0; gatewayInfoPending=true;
#if MVT_WSS_STRESS_TEST
        stressSample("authenticated");
        mvtStressNetSnapshot(true);
#endif
        // The ACK provides server time even on devices without GPS/NTP.
        sendHeartbeat();if(mvtOtaUpdater.hasStatus())publish(mvtOtaUpdater.status(nodeDB->getNodeNum()));return;
    }
    if (type == "GATEWAY_HEARTBEAT_ACK") {
        double t = number(j.get(), "timestamp");
        if (authenticated && t >= 1577836800000.0 && t < 4102444800000.0) {
            lastServerAckMs = millis();
            serverTimeMs = uint64_t(t); serverTimeTick = millis();
        }
        return;
    }
    if (!authenticated || authBlocked) return;
    if(type=="CMD_GPIO_SETUP") { configureEquipmentChannel(j.get()); return; }
    if(type=="CMD_PRIMARY_KEY") { primaryChannelKey(j.get()); return; }
    if(type=="CMD_EQUIPMENT_RADIO") { equipmentTransmit(j.get()); return; }
    if(type=="CHAT_STATUS_UPDATE") {
        uint32_t id=0;
        if(strcmp(str(j.get(),"status"),"RECEIVED") || !identifier(j.get(),"id",id) || !id || id!=awaitingChatId)return;
        for(auto it=outgoing.begin();it!=outgoing.end();++it) {
            auto e=json(cJSON_Parse(it->c_str()));
            if(!strcmp(str(e.get(),"type"),"CHAT_MESSAGE") && number(get(e.get(),"message"),"id")==id) {
                outgoing.erase(it);break;
            }
        }
        awaitingChatId=0;return;
    }
    if (type == "CMD_RADIO_KEY") {
        auto reply = json(event("RADIO_KEY_RESULT"));
        setString(reply.get(), "requestId", str(j.get(), "requestId"));
        uint32_t recipient = 0, gateway = 0;
        identifier(j.get(), "nodeId", recipient);
        identifier(j.get(), "gatewayId", gateway);
        setNumber(reply.get(), "nodeId", recipient);
        setNumber(reply.get(), "gatewayId", nodeDB->getNodeNum());
        auto fail = [&](const char *message) {
            setBool(reply.get(), "ok", false); setString(reply.get(), "message", message); publish(reply.release());
        };
        if (gateway != nodeDB->getNodeNum() || !recipient || recipient == UINT32_MAX ||
            (recipient == gateway && std::string(str(j.get(), "action")) != "read")) {
            fail("Connected radio or recipient changed. Reopen verification."); return;
        }
        auto *saved = nodeDB->getMeshNode(recipient);
        if (!saved || !saved->has_user || saved->user.public_key.size != 32) {
            fail("Recipient key is missing. Refresh nearby nodes and retry."); return;
        }
        auto encodeKey = [](const uint8_t *bytes) {
            unsigned char out[45] = {}; size_t length = 0;
            if (mbedtls_base64_encode(out, sizeof(out), &length, bytes, 32) != 0) return std::string();
            return std::string(reinterpret_cast<char *>(out), length);
        };
        const std::string action = str(j.get(), "action");
        if (action == "verify") {
            const std::string incoming = str(j.get(), "publicKey");
            uint8_t bytes[32] = {}; size_t length = 0;
            if (!jsonBool(j.get(), "verified") || encodeKey(saved->user.public_key.bytes) != str(j.get(), "expectedKey") ||
                incoming.size() != 44 || mbedtls_base64_decode(bytes, sizeof(bytes), &length,
                    reinterpret_cast<const unsigned char *>(incoming.data()), incoming.size()) != 0 ||
                length != 32 || encodeKey(bytes) != incoming || std::all_of(bytes, bytes + 32, [](uint8_t b){ return b == 0; })) {
                fail("Saved key changed or verification is invalid. Read the key again."); return;
            }
            meshtastic_SharedContact contact = meshtastic_SharedContact_init_default;
            contact.node_num = recipient; contact.has_user = true; contact.manually_verified = true;
            contact.user = TypeConversions::ConvertToUser(recipient, saved->user);
            contact.user.public_key.size = 32; memcpy(contact.user.public_key.bytes, bytes, 32);
            nodeDB->addFromContact(contact);
            saved = nodeDB->getMeshNode(recipient);
            if (!saved || saved->user.public_key.size != 32 || memcmp(saved->user.public_key.bytes, bytes, 32) != 0 ||
                !(saved->bitfield & NODEINFO_BITFIELD_IS_KEY_MANUALLY_VERIFIED_MASK)) {
                fail("Radio did not confirm the new key. Sending remains blocked."); return;
            }
            acceptVerifiedContact(contact);
            publishNode(nodeDocument(recipient, false));
        } else if (action != "read") { fail("Invalid key action."); return; }
        setBool(reply.get(), "ok", true);
        setString(reply.get(), "publicKey", encodeKey(saved->user.public_key.bytes).c_str());
        publish(reply.release()); return;
    }
    if(type=="CMD_FIRMWARE_UPDATE"){
        bool powered=powerStatus&&(powerStatus->getHasUSB()||powerStatus->getIsCharging()||
            !powerStatus->getHasBattery()||powerStatus->getBatteryChargePercent()>=50);
        if(!powered||!mvtOtaUpdater.start(j.get(),configuredRoom,nodeDB->getNodeNum())){
            auto *e=event("FIRMWARE_UPDATE_STATE");setString(e,"jobId",str(j.get(),"jobId"));
            setNumber(e,"nodeId",nodeDB->getNodeNum());setString(e,"state","failed");setNumber(e,"percent",0);
            setString(e,"error",powered?mvtOtaUpdater.startError():"LOW_POWER");publish(e);
        }else if(screen){screen->setOn(true);screen->forceDisplay();}
        return;
    }
    if(mvtOtaUpdater.active())return;
    if (type == "CMD_SET_WSS_HOP_LIMIT") {
        double hops = number(j.get(), "hopLimit");
        if (hops < 1 || hops > 7 || floor(hops) != hops) return;
        const auto previous = config.lora.hop_limit;
        if (previous != uint8_t(hops)) {
            config.lora.hop_limit = uint8_t(hops);
            if (!nodeDB->saveToDisk(SEGMENT_CONFIG)) {
                config.lora.hop_limit = previous;
                LOG_ERROR("MVT hop limit could not be saved");
            }
        }
        gatewayInfoPending=true; sendHeartbeat(); return;
    }
    if (type == "CMD_REFRESH_GATEWAY") { gatewayInfoPending=true; sendHeartbeat(); snapshotPending = true; return; }
    if (type == "WAYPOINT_DELETED" || type == "CMD_DELETE_WAYPOINT") {
        // A timestamp-only command is the room owner's bulk-clear watermark.
        // Keep points received after it; clear cached and unsent old attachments.
        const bool bulk=!get(j.get(),"latitude")&&!get(j.get(),"longitude")&&!str(j.get(),"id")[0]&&!str(j.get(),"title")[0]&&number(j.get(),"timestampSec")>0;
        const auto removed=[&](const cJSON *wp){return bulk ? number(wp,"timestampSec")<number(j.get(),"timestampSec") : selectedWaypoint(wp,j.get());};
        for (auto it = waypoints.begin(); it != waypoints.end();) {
            auto wp = json(cJSON_Parse(it->second.c_str()));
            if (removed(wp.get())) {
                it=waypoints.erase(it); if(!bulk)break;
            }
            else ++it;
        }
        // Remove unsent/replay attachments as well, otherwise an offline
        // waypoint would be resurrected immediately after its deletion.
        for (auto it = outgoing.begin(); it != outgoing.end();) {
            auto e = json(cJSON_Parse(it->c_str()));
            cJSON *chat = cJSON_GetObjectItemCaseSensitive(e.get(), "message");
            cJSON *wp = cJSON_GetObjectItemCaseSensitive(chat ? chat : e.get(), "waypoint");
            if (wp && removed(wp)) {
                if (!chat) { it = outgoing.erase(it); continue; }
                cJSON_DeleteItemFromObjectCaseSensitive(chat, "waypoint"); *it = serialize(e.get());
            }
            ++it;
        }
        return; // Same as Android: remove local cache, no invented radio delete protocol.
    }
    uint32_t target = 0, id = 0;
    bool chat = type == "CMD_TX_LORA_CHAT", waypoint = type == "CMD_TX_LORA_WAYPOINT";
    if (chat || waypoint) {
        if (!identifier(j.get(), "recipientId", target, NODENUM_BROADCAST) || !target || target == 1 ||
            !identifier(j.get(), "id", id)) return;
        if (id && (std::find(completedCommands.begin(), completedCommands.end(), id) != completedCommands.end() ||
            std::any_of(pending.begin(), pending.end(), [id](const Pending &p) { return p.id == id; }))) return;
        const size_t active = std::count_if(pending.begin(), pending.end(), [](const Pending &p) { return p.kind != "latechat"; });
        if (active >= MAX_PENDING && target != NODENUM_BROADCAST) { status(id, "FAILED"); return; }
        auto *p = packet(target, id);
        if (!p) { status(id, "FAILED"); return; }
        if (target != NODENUM_BROADCAST) {
            if (pkiConflicts.count(target)) { packetPool.release(p); status(id, "FAILED", "PKI_FAILED", "PKI_KEY_CHANGED"); return; }
            auto *peer = nodeDB->getMeshNode(target);
            if (!peer || peer->user.public_key.size != 32 || config.security.private_key.size != 32) {
                packetPool.release(p);
                status(id, "FAILED", "PKI_FAILED", "PKI_KEY_UNAVAILABLE");
                // Discovery carries our public identity; never send an empty User.
                auto *query = packet(target, 0);
                if (query) {
                    query->decoded.portnum = meshtastic_PortNum_NODEINFO_APP;
                    query->decoded.want_response = true;
                    query->decoded.payload.size = pb_encode_to_bytes(query->decoded.payload.bytes, sizeof(query->decoded.payload.bytes), &meshtastic_User_msg, &owner);
                    transmit(query);
                }
                return;
            }
            p->pki_encrypted = true;
            p->public_key.size = 32;
            memcpy(p->public_key.bytes, peer->user.public_key.bytes, 32);
        }
        const cJSON *wp = get(j.get(), "waypoint");
        mvt::Payload payload;
        // MV name identifies the sender. Point text belongs in comment, just as
        // in the MQTT/phone encoders; receivers do not use name as point title.
        payload.name = str(j.get(), "senderCallsign", "HQ");
        payload.comment = chat ? str(j.get(), "text") : str(wp, "comment");
        if (waypoint && payload.comment.empty()) payload.comment = str(wp, "title", "Waypoint");
        payload.flags = chat ? 2 : 1;
        // Optional chat-origin hint. Older receivers ignore this reserved bit.
        if (chat && jsonBool(j.get(), "viaMecc")) payload.flags |= 0x40;
        if (jsonBool(j.get(), "isSos") || (waypoint && jsonBool(wp, "isSos"))) payload.flags |= 4;
        if (waypoint) {
            payload.lat = number(wp, "latitude", NAN); payload.lon = number(wp, "longitude", NAN);
            payload.icon = jsonBool(wp, "isTarget") ? 5 : 3;
            double altitude = number(wp, "altitude");
            if (altitude >= -32768 && altitude <= 32767) { payload.altitude = int16_t(altitude); payload.flags |= 16; }
        }
        p->decoded.portnum = meshtastic_PortNum_PRIVATE_APP;
        p->decoded.payload.size = mvt::encode(payload, p->decoded.payload.bytes, sizeof(p->decoded.payload.bytes));
        if (!p->decoded.payload.size || (chat && payload.comment.empty())) {
            packetPool.release(p); status(id, "FAILED"); return;
        }
        uint32_t packetId = p->id;
        if (target != NODENUM_BROADCAST)
            pending.push_back({packetId, target, millis(), "chat", key(target), false});
        if (!transmit(p)) {
            pending.erase(std::remove_if(pending.begin(), pending.end(), [packetId](const Pending &x) { return x.id == packetId; }), pending.end());
            status(id, "FAILED");
            return;
        }
        status(packetId, target == NODENUM_BROADCAST ? "SENT" : "AWAITING_ACK", target == NODENUM_BROADCAST ? nullptr : "PKI_REQUIRED");
        if (id) { if (completedCommands.size() >= 64) completedCommands.pop_front(); completedCommands.push_back(id); }
        return;
    }
    if (type == "CMD_POLL_AIR") {
        if (!identifier(j.get(),"targetNodeId",target)||target<=1||target==NODENUM_BROADCAST||jsonBool(j.get(),"isVirtual"))return;
        retireReportedPolls(target);
        if(airPolls.size()+polls.size()+std::count_if(pending.begin(),pending.end(),[](const Pending &p){return p.kind!="latechat";})>=MAX_PENDING||std::any_of(airPolls.begin(),airPolls.end(),[this,target](const AirPoll &p){return p.target==target&&uint32_t(millis()-p.started)<std::min(45000U,p.requestCount()*diagnosticStep(p.target));})||std::any_of(polls.begin(),polls.end(),[this,target](const Poll &p){return p.command.target==target&&uint32_t(millis()-p.command.started)<std::min(45000U,p.count*diagnosticStep(p.command.target));})||std::any_of(pending.begin(),pending.end(),[this,target](const Pending &p){return p.target==target&&p.kind!="chat"&&p.kind!="latechat"&&uint32_t(millis()-p.started)<diagnosticStep(p.target);})){
            commandThrottled(target,str(j.get(),"nodeKey",key(target).c_str()),type);return;
        }
        AirPoll poll;poll.target=target;poll.nodeKey=str(j.get(),"nodeKey",key(target).c_str());poll.started=millis();poll.nextAt=millis();
        expireAirEnvironment(poll.started);
        if (std::any_of(recentAirEnvironment.begin(), recentAirEnvironment.end(),
                [target](const std::pair<uint32_t, uint32_t> &item) { return item.first == target; })) {
            poll.first = poll.sent = 1;
            poll.completed = 1;
        }
        poll.spacing=diagnosticStep(target);poll.timeout=diagnosticTimeout(target,poll.requestCount());
        airPolls.push_back(poll);advanceAirPolls();sendDiagnosticStates();return;
    }
    if (type == "CMD_PING_NODE" || type == "CMD_POLL_ENV" || type == "CMD_TRACEROUTE") {
        if (!identifier(j.get(), "targetNodeId", target) || !target || target == 1 || target == NODENUM_BROADCAST) return;
        bool mv = jsonBool(j.get(), "isVirtual");
        std::string nodeKey = str(j.get(), "nodeKey", key(target, mv).c_str());
        std::string kind = type == "CMD_TRACEROUTE" ? "trace" : type == "CMD_POLL_ENV" ? "env" : "ping";
        retireReportedPolls(target);
        const size_t active = std::count_if(pending.begin(), pending.end(), [](const Pending &p) { return p.kind != "latechat"; });
        if (active + polls.size() + airPolls.size() >= MAX_PENDING || std::any_of(airPolls.begin(),airPolls.end(),[this,target](const AirPoll &p){return p.target==target&&uint32_t(millis()-p.started)<std::min(45000U,p.requestCount()*diagnosticStep(p.target));}) || std::any_of(polls.begin(), polls.end(), [this,target](const Poll &p) { return p.command.target == target&&uint32_t(millis()-p.command.started)<std::min(45000U,p.count*diagnosticStep(p.command.target)); }) || std::any_of(pending.begin(), pending.end(), [this,target](const Pending &p) {
            return p.target == target && p.kind != "chat" && p.kind != "latechat"&&uint32_t(millis()-p.started)<diagnosticStep(p.target);
        })) {
            commandThrottled(target,nodeKey,type);return;
        }
        if (target == nodeDB->getNodeNum() && kind == "ping") {
            auto e = event("PING_RESULT"); cJSON_AddNumberToObject(e, "targetNodeId", target);
            cJSON_AddStringToObject(e, "targetNodeHex", hex(target).c_str()); cJSON_AddStringToObject(e, "nodeKey", nodeKey.c_str());
            cJSON_AddBoolToObject(e, "success", true); cJSON_AddNumberToObject(e, "rttMs", 0);
            cJSON_AddNumberToObject(e, "hops", 0); cJSON_AddNumberToObject(e, "batteryPct", powerStatus ? powerStatus->getBatteryChargePercent() : 0);
            publish(e); sendHeartbeat(); return;
        }
        if (kind == "ping") {
            auto *known = nodeDB->getMeshNode(target);
            Poll poll;
            poll.command = {0, target, millis(), "ping", nodeKey, mv};
            poll.needsInfo = !mv && (!known || !known->has_user ||
                (!known->user.long_name[0] && !known->user.short_name[0]));
            poll.count = mv ? 1 : poll.needsInfo ? 3 : 2;
            poll.spacing=diagnosticStep(target);poll.command.timeout=diagnosticTimeout(target,poll.count);
            poll.nextAt = millis(); polls.push_back(poll); advancePolls();sendDiagnosticStates();
            return;
        }
        Pending q={0,target,millis(),kind,nodeKey,mv};q.timeout=diagnosticTimeout(target,1,kind=="trace");
        pending.push_back(q);advanceSingles();sendDiagnosticStates();
    }
}
bool MvtWssGateway::diagnosticSlot() const { return !diagnosticGap || uint32_t(millis()-lastDiagnosticDispatch)>=diagnosticGap; }
void MvtWssGateway::advanceSingles() {
    if(!moduleConfig.mqtt.enabled||authBlocked||inputFault||!authenticated||!socketConnected||!diagnosticSlot())return;
    for(auto it=pending.begin();it!=pending.end();++it) {
        if(it->id||it->kind=="chat"||it->kind=="latechat")continue;
        auto *p=packet(it->target);
        if(!p){finishDiagnostic(*it,false);pending.erase(it);return;}
        p->decoded.want_response = true;
        if (it->kind == "trace") {
            p->decoded.portnum = meshtastic_PortNum_TRACEROUTE_APP;
        } else {
            meshtastic_Telemetry t = meshtastic_Telemetry_init_default;
            t.time = uint32_t(nowMs() / 1000);
            t.which_variant = meshtastic_Telemetry_environment_metrics_tag;
            p->decoded.portnum = meshtastic_PortNum_TELEMETRY_APP;
            p->decoded.payload.size = pb_encode_to_bytes(p->decoded.payload.bytes, sizeof(p->decoded.payload.bytes), &meshtastic_Telemetry_msg, &t);
        }
        it->id=p->id;it->started=millis();lastDiagnosticDispatch=millis();diagnosticGap=diagnosticStep(it->target);nextDiagnosticAt=millis()+diagnosticGap;
        if(!transmit(p)){finishDiagnostic(*it,false);pending.erase(it);}return;
    }
}
static uint32_t mvtDiagnosticBase() {
    if(!config.lora.use_preset)return 5500;
    switch(config.lora.modem_preset){
    case meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST:return 600;
    case meshtastic_Config_LoRaConfig_ModemPreset_LONG_SLOW:return 3000;
    case meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_SLOW:return 500;
    case meshtastic_Config_LoRaConfig_ModemPreset_SHORT_FAST:
    case meshtastic_Config_LoRaConfig_ModemPreset_SHORT_SLOW:
    case meshtastic_Config_LoRaConfig_ModemPreset_MEDIUM_FAST:
    case meshtastic_Config_LoRaConfig_ModemPreset_SHORT_TURBO:return 350;
    default:return 5500;
    }
}
uint32_t MvtWssGateway::diagnosticStep(uint32_t target) const {
    auto *known=nodeDB->getMeshNode(target);
    unsigned hops=known&&known->has_hops_away?std::max(1U,unsigned(known->hops_away)):std::max(1U,unsigned(effectiveHopLimit()));
    return mvtRadioSpacingMs(mvtDiagnosticBase(),hops);
}
uint32_t MvtWssGateway::diagnosticReply(uint32_t) const {
    return mvtRadioReplyMs(mvtDiagnosticBase(),7);
}
uint32_t MvtWssGateway::diagnosticTimeout(uint32_t target,unsigned count,bool trace) const {
    return trace?diagnosticReply(target):(count-1)*diagnosticStep(target)+diagnosticReply(target);
}
void MvtWssGateway::diagnosticState(uint32_t target,const std::string &nodeKey,const char *state,uint32_t remaining,bool blocking,uint32_t cooldown,const char *command) {
    auto e=event("RADIO_COMMAND_STATE");cJSON_AddNumberToObject(e,"targetNodeId",target);
    cJSON_AddStringToObject(e,"nodeKey",nodeKey.c_str());cJSON_AddStringToObject(e,"state",state);
    cJSON_AddStringToObject(e,"command",command);cJSON_AddNumberToObject(e,"remainingMs",remaining);cJSON_AddNumberToObject(e,"cooldownRemainingMs",std::min(45000U,cooldown));cJSON_AddBoolToObject(e,"blocking",blocking);publish(e);
}
void MvtWssGateway::sendDiagnosticStates() {
    auto remaining=[](uint32_t start,uint32_t timeout){uint32_t age=millis()-start;return age>=timeout?0:timeout-age;};
    uint32_t queued=diagnosticSlot()?2000:nextDiagnosticAt-millis()+2000;
    for(const auto &p:pending)if(p.kind!="chat"&&p.kind!="latechat")
        diagnosticState(p.target,p.nodeKey,p.id?"waiting":"queued",p.id?remaining(p.started,p.timeout):queued,true,remaining(p.started,diagnosticStep(p.target)),p.kind=="trace"?"CMD_TRACEROUTE":"CMD_POLL_ENV");
    for(const auto &p:polls)diagnosticState(p.command.target,p.command.nodeKey,p.replies?"partial":p.sent?"waiting":"queued",
        p.sent?remaining(p.command.started,p.command.timeout):queued,!p.replies,remaining(p.command.started,std::min(45000U,p.count*diagnosticStep(p.command.target))),"CMD_PING_NODE");
    for(const auto &p:airPolls)diagnosticState(p.target,p.nodeKey,p.values.empty()?(p.sent>p.first?"waiting":"queued"):"partial",
        p.sent>p.first?remaining(p.started,p.timeout):queued,p.values.empty(),remaining(p.started,std::min(45000U,p.requestCount()*diagnosticStep(p.target))),"CMD_POLL_AIR");
}
void MvtWssGateway::retireReportedPolls(uint32_t target) {
    for(auto it=polls.begin();it!=polls.end();) {
        if(it->command.target==target && it->sent==it->count && it->replies)it=polls.erase(it);else ++it;
    }
    for(auto it=airPolls.begin();it!=airPolls.end();) {
        if(it->target==target && it->sent==2 && !it->values.empty()) {
            airResult(*it,true,"AIR_SENSOR_PARTIAL");it=airPolls.erase(it);
        } else ++it;
    }
}
void MvtWssGateway::commandThrottled(uint32_t target,const std::string &nodeKey,const std::string &command) {
    uint32_t same=0,first=UINT32_MAX;
    auto wait=[&](uint32_t node,uint32_t started,uint32_t timeout){
        timeout=std::min(timeout,45000U);
        const uint32_t age=millis()-started,remaining=age>=timeout?0:timeout-age;
        first=std::min(first,remaining);if(node==target)same=std::max(same,remaining);
    };
    for(const auto &p:pending)if(p.kind!="latechat")wait(p.target,p.id?p.started:millis(),p.kind=="chat"?ACK_TIMEOUT:p.id?p.timeout:diagnosticStep(p.target));
    for(const auto &p:polls) {
        if(p.replies && p.sent<p.count) {
            const uint32_t next=int32_t(p.nextAt-millis())>0?p.nextAt-millis():1;
            wait(p.command.target,millis(),next+p.spacing*(p.count-p.sent-1));
        } else wait(p.command.target,p.sent?p.command.started:millis(),p.sent?p.command.timeout:diagnosticStep(p.command.target));
    }
    for(const auto &p:airPolls) {
        if(!p.values.empty()&&p.sent<2)wait(p.target,millis(),int32_t(p.nextAt-millis())>0?p.nextAt-millis():1);
        else wait(p.target,p.sent>p.first?p.started:millis(),p.sent>p.first?p.timeout:diagnosticStep(p.target));
    }
    auto e=event("COMMAND_THROTTLED");cJSON_AddNumberToObject(e,"targetNodeId",target);
    cJSON_AddStringToObject(e,"nodeKey",nodeKey.c_str());cJSON_AddStringToObject(e,"command",command.c_str());
    cJSON_AddStringToObject(e,"reason",same?"REQUEST_PENDING":"RADIO_BUSY");
    const uint32_t remaining=same?same:first==UINT32_MAX?1000:first;
    cJSON_AddNumberToObject(e,"remainingSec",std::max(1U,(remaining+999)/1000));publish(e);
}
void MvtWssGateway::airResult(const AirPoll &p,bool final,const char *code){
    auto e=event("AIR_SENSOR_RESULT");cJSON_AddNumberToObject(e,"targetNodeId",p.target);cJSON_AddStringToObject(e,"targetNodeHex",hex(p.target).c_str());cJSON_AddStringToObject(e,"nodeKey",p.nodeKey.c_str());
    cJSON_AddBoolToObject(e,"success",!p.values.empty());cJSON_AddBoolToObject(e,"final",final);cJSON_AddBoolToObject(e,"partial",!((p.first || p.environmentReceived) && p.airReceived));
    cJSON_AddBoolToObject(e,"environmentReceived",p.environmentReceived);cJSON_AddBoolToObject(e,"airReceived",p.airReceived);cJSON_AddNumberToObject(e,"rttMs",uint32_t(millis()-p.started));
    for(const auto &v:p.values)cJSON_AddNumberToObject(e,v.first.c_str(),v.second);
    if(code)cJSON_AddStringToObject(e,"code",code);publish(e);
}
void MvtWssGateway::expireAirEnvironment(uint32_t now) {
    while (!recentAirEnvironment.empty() && uint32_t(now - recentAirEnvironment.front().second) >= 60000U)
        recentAirEnvironment.pop_front();
}
void MvtWssGateway::advanceAirPolls(){
    expireAirEnvironment(millis());
    for(auto it=airPolls.begin();it!=airPolls.end();){
        if(it->sent==2&&uint32_t(millis()-it->started)>=it->timeout){airResult(*it,true,it->values.empty()?"AIR_SENSOR_NO_RESPONSE":"AIR_SENSOR_PARTIAL");it=airPolls.erase(it);continue;}
        if(moduleConfig.mqtt.enabled&&!authBlocked&&!inputFault&&authenticated&&socketConnected&&nowMs()&&it->sent<2&&int32_t(millis()-it->nextAt)>=0&&diagnosticSlot()){
            auto *p=packet(it->target);
            if(!p){airResult(*it,true,"AIR_SENSOR_SEND_FAILED");it=airPolls.erase(it);continue;}
            meshtastic_Telemetry t=meshtastic_Telemetry_init_default;t.time=uint32_t(nowMs()/1000);
            t.which_variant=it->sent==0?meshtastic_Telemetry_environment_metrics_tag:meshtastic_Telemetry_air_quality_metrics_tag;
            p->decoded.want_response=true;p->decoded.portnum=meshtastic_PortNum_TELEMETRY_APP;
            p->decoded.payload.size=pb_encode_to_bytes(p->decoded.payload.bytes,sizeof(p->decoded.payload.bytes),&meshtastic_Telemetry_msg,&t);
            if(it->sent==it->first)it->started=millis();
            it->ids[it->sent++]=p->id;it->nextAt=millis()+it->spacing;lastDiagnosticDispatch=millis();diagnosticGap=it->spacing;nextDiagnosticAt=it->nextAt;
            it->timeout=uint32_t(millis()-it->started)+(2-it->sent)*it->spacing+diagnosticReply(it->target);
            if(!transmit(p)){airResult(*it,true,"AIR_SENSOR_SEND_FAILED");it=airPolls.erase(it);continue;}
        }
        ++it;
    }
}
void MvtWssGateway::advancePolls() {
    for (auto it = polls.begin(); it != polls.end();) {
        if (it->sent==it->count && uint32_t(millis() - it->command.started) >= it->command.timeout) {
            if (!it->command.positionReceived && !it->command.telemetryReceived && !it->command.nodeInfoReceived)
                finishDiagnostic(it->command, false);
            it = polls.erase(it); continue;
        }
        if (it->sent == it->count && it->replies == (1U << it->count) - 1) {
            it = polls.erase(it); continue;
        }
        if (moduleConfig.mqtt.enabled && !authBlocked && !inputFault && authenticated && socketConnected && nowMs() && it->sent < it->count && int32_t(millis() - it->nextAt) >= 0 && diagnosticSlot()) {
            const unsigned step = it->needsInfo ? it->sent : it->sent + 1;
            auto *p = packet(it->command.target);
            if (!p) { finishDiagnostic(it->command, it->replies != 0); it = polls.erase(it); continue; }
            p->decoded.want_response = true;
            if (step == 0) {
                p->decoded.portnum = meshtastic_PortNum_NODEINFO_APP;
                p->decoded.payload.size = pb_encode_to_bytes(p->decoded.payload.bytes, sizeof(p->decoded.payload.bytes), &meshtastic_User_msg, &owner);
            }
            else if (step == 1) p->decoded.portnum = meshtastic_PortNum_POSITION_APP;
            else {
                meshtastic_Telemetry t = meshtastic_Telemetry_init_default;
                t.which_variant = meshtastic_Telemetry_device_metrics_tag;
                t.time = uint32_t(nowMs()/1000);
                p->decoded.portnum = meshtastic_PortNum_TELEMETRY_APP;
                p->decoded.payload.size = pb_encode_to_bytes(p->decoded.payload.bytes, sizeof(p->decoded.payload.bytes), &meshtastic_Telemetry_msg, &t);
            }
            uint32_t id = p->id;
            if (!transmit(p)) { finishDiagnostic(it->command, it->replies != 0); it = polls.erase(it); continue; }
            LOG_INFO("MVT poll target=%08x port=%u id=%u", it->command.target, unsigned(step == 0 ? 4 : step == 1 ? 3 : 67), id);
            if(!it->sent)it->command.started=millis();
            it->ids[it->sent++] = id;
            it->nextAt = millis() + it->spacing;lastDiagnosticDispatch=millis();diagnosticGap=it->spacing;nextDiagnosticAt=it->nextAt;
            it->command.timeout=uint32_t(millis()-it->command.started)+(it->count-it->sent)*it->spacing+diagnosticReply(it->command.target);
        }
        ++it;
    }
}
int32_t MvtWssGateway::runOnce() {
#if MVT_WSS_STRESS_TEST
    stressTick();
#endif
    const int wifiStatus = int(WiFi.status());
#if MVT_WSS_NETWORK_OBSERVER
    observeTick(wifiStatus);
#endif
    if (wifiStatus != lastWifiStatus) {
        LOG_WARN("MVT WSS wifi old=%d new=%d uptime=%u", lastWifiStatus, wifiStatus, unsigned(millis()));
        lastWifiStatus = wifiStatus;
    }
    auto *radio=RadioLibInterface::instance;
    mvtOtaUpdater.tick(mvtOtaHealth::ready(authenticated, socketConnected,
        radio && radio->getFreq()>0, uint32_t(millis()-lastServerAckMs),
        ESP.getFreeHeap(), ESP.getMaxAllocHeap()));
    if(mvtOtaUpdater.changed()&&authenticated&&mvtOtaUpdater.hasStatus())publish(mvtOtaUpdater.status(nodeDB->getNodeNum()));
    std::string room = moduleConfig.mqtt.username, secret = moduleConfig.mqtt.password, addr = moduleConfig.mqtt.address;
    if (room != configuredRoom || secret != configuredKey || addr != configuredAddress) {
        networkRecovery.clear();
        ++configurationEpoch;
        disconnectWs(); authBlocked = false; displayError = nullptr; retryDelayMs = 15000;
        outgoing.clear(); pending.clear(); polls.clear(); airPolls.clear(); recentAirEnvironment.clear(); completedCommands.clear();
        configuredRoom = room; configuredKey = secret; configuredAddress = addr;
    }
    std::string failed; uint32_t failedEpoch;
    while (transport.takeFailed(failed, failedEpoch)) {
        if (failedEpoch == configurationEpoch) {
            auto document=json(MvtWssMessageCodec::decode(reinterpret_cast<const uint8_t *>(failed.data()),failed.size()));
            if(document)bufferEvent(serialize(document.get()));
        }
    }
    if (retiring) {
        if (transport.active()) return 100;
        finishDisconnect();
    }
    for (auto it = pending.begin(); it != pending.end();) {
        if (it->id && uint32_t(millis() - it->started) >= (it->kind=="chat"||it->kind=="latechat"?ACK_TIMEOUT:it->timeout)) {
            if (it->kind == "chat") {
                status(it->id, "UNCONFIRMED"); it->kind = "latechat"; ++it;
            } else if (it->kind == "latechat" && uint32_t(millis() - it->started) < 600000) ++it;
            else {
                if (it->kind != "latechat") finishDiagnostic(*it, false);
                it = pending.erase(it);
            }
        } else ++it;
    }
    // Keep a bounded late-ACK window without exhausting active command slots.
    while (pending.size() > MAX_PENDING + 64) {
        auto oldest = std::find_if(pending.begin(), pending.end(), [](const Pending &p) { return p.kind == "latechat"; });
        if (oldest == pending.end()) break;
        pending.erase(oldest);
    }
    // A server ERROR can arrive immediately before a close event. Process it
    // before reconnect logic, so replacement/admin rejection cannot loop.
    advanceAirPolls();advancePolls();advanceSingles();
    MvtWssRxBuffer *text = nullptr;
    for (int i = 0; i < 8 && incoming && xQueueReceive(incoming, &text, 0) == pdTRUE; ++i) {
        incomingBytes.fetch_sub(text->size());
        // The consumer owns this string even if a command retires the socket
        // and drains the rest of the queue.
        std::unique_ptr<MvtWssRxBuffer> message(text);
        handleIncomingCommand(reinterpret_cast<const uint8_t *>(message->c_str()),message->size());
        if (retiring) break;
    }
    if (retiring) return 100;
    advanceAirPolls();
    advancePolls();
    advanceSingles();
    if(uint32_t(millis()-lastDiagnosticState)>=1000){sendDiagnosticStates();lastDiagnosticState=millis();
        if(mvtOtaUpdater.active()&&screen){screen->setOn(true);screen->forceDisplay();}}
    if (peerRejected) { authBlocked = true; if (!displayError) displayError = "BLOCK"; peerRejected = false; }
    // Retire frame faults even if the worker has already become idle. Only
    // finishDisconnect may release receiver-owned buffers and clear the fault.
    if (connectionEnded || inputFault) { disconnectWs(); return 100; }
    if (!moduleConfig.mqtt.enabled || room.empty() || secret.empty() || WiFi.status() != WL_CONNECTED || authBlocked) {
        networkRecovery.clear();
        if (transport.active()) disconnectWs();
        if (!moduleConfig.mqtt.enabled) { authBlocked = false; displayError = nullptr; }
        return 1000;
    }
    if (!socketConnected) {
        mvtOtaUpdater.onDisconnect();
        if(mvtOtaUpdater.workerRunning())return 100;
        authenticated = false; authSent = false;
        if (transport.active()) {
            // Do not repeatedly destroy a TLS handshake just because the retry
            // interval elapsed. A closed client, however, must be retired now.
            if (connectionEnded || !connecting || uint32_t(millis()-connectStartedMs)>=30000) {
                LOG_WARN("MVT WSS retire ended=%d connecting=%d age=%u heap=%u largest=%u",int(connectionEnded),int(connecting),unsigned(millis()-connectStartedMs),ESP.getFreeHeap(),ESP.getMaxAllocHeap());
                disconnectWs();
            }
            return 100;
        }
        MvtWssDiagnostic diagnostic{};
        if (mvt_wss_latest_diagnostic(&diagnostic)) networkRecovery.observe(diagnostic, millis());
        // Transport is joined and the OTA worker has released crypto/flash.
        // At most two rejoins per outage, ten minutes apart within that outage.
        // A new authenticated session permits a fresh recovery after two minutes
        // of sustained pre-session DNS/TCP failure. No board reboot.
        if (!mvtOtaUpdater.active() && networkRecovery.due(millis())) {
            if (requestWifiReconnect()) {
                networkRecovery.recovered(millis());
                lastConnectAttemptMs=millis();
                LOG_WARN("MVT WSS network recovery: scheduled WiFi rejoin after persistent DNS/TCP failures");
            }
            return 1000;
        }
        if (uint32_t(millis() - lastConnectAttemptMs) > retryDelayMs) { lastConnectAttemptMs = millis(); connectWs(); }
        return 100;
    }
    connecting = false;
    if (connectionEnded || !transport.connected() ||
        (authenticated && uint32_t(millis()-lastServerAckMs)>=75000)) {
        LOG_WARN("MVT WSS unhealthy ackAge=%u heap=%u largest=%u",unsigned(millis()-lastServerAckMs),ESP.getFreeHeap(),ESP.getMaxAllocHeap());
        disconnectWs(); return 100;
    }
    if (!authSent) sendAuthGateway();
    if (!authenticated) {
        if (authSent && uint32_t(millis() - authStartedMs) > 30000) disconnectWs();
        return 100;
    }
    networkRecovery.healthy();
    if (uint32_t(millis() - lastHeartbeatMs) >= 15000) sendHeartbeat();
    if (!equipmentEvents.empty() && transport.canSend(false)) {
        auto e = json(cJSON_Parse(equipmentEvents.front().c_str()));
        if (sendDocument(e.get())) equipmentEvents.pop_front();
    }
    // Wait for a clock before replaying events; never send uptime as Unix time.
    if (!nowMs()) return 100;
    advanceAirPolls();
    advancePolls();
    if(gatewayInfoPending||uint32_t(millis()-lastGatewayInfoMs)>=60000)sendGatewayInfo();
    if (snapshotPending) sendSnapshot();
    for (int i = 0; i < 4 && !outgoing.empty(); ++i) {
        if(!transport.canSend(false))break;
        auto p = json(cJSON_Parse(outgoing.front().c_str()));
        // Events captured before time sync get receive time, not 1970.
        cJSON *m = cJSON_GetObjectItemCaseSensitive(p.get(), "message");
        const uint32_t chatId=!strcmp(str(p.get(),"type"),"CHAT_MESSAGE")?uint32_t(number(m,"id")):0;
        if(chatId && awaitingChatId==chatId && uint32_t(millis()-lastChatSendMs)<15000)break;
        if (m && number(m, "timestampMs") < 1577836800000.0) setNumber(m, "timestampMs", double(nowMs()));
        if (!sendDocument(p.get())) break;
        if(chatId){awaitingChatId=chatId;lastChatSendMs=millis();break;}
        outgoing.pop_front();
    }
    return mvtOtaUpdater.active()?10:100;
}
#endif
