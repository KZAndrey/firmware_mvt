#include "modules/MvtWssMessageCodec.h"
#include <pb_decode.h>
#include <mbedtls/base64.h>
// Compile the production gateway with deterministic radio/socket adapters.
#include "configuration.h"
#include <memory>
#include <map>
#include <cassert>
#include <fstream>
#include <sstream>
#include "NodeDB.h"
#include "Router.h"
#include "RadioLibInterface.h"
RadioLibInterface testRadioInfo;
RadioLibInterface *RadioLibInterface::instance = &testRadioInfo;
#include "PowerStatus.h"
#include "WiFi.h"
#include "esp_websocket_client.h"
#include "concurrency/OSThread.h"
#include <cJSON.h>
#include <cstdlib>
#include <new>
static bool rejectCppAllocation=false;
bool testAdmissionFull=false;
bool testAcknowledgeChat=true;
size_t testDmaFree=50000,testDmaLargest=20000;
static unsigned jsonAllocations=0,jsonLive=0;
static bool rejectJsonAllocation=false;
static unsigned failJsonAt=0;
static void *trackedJsonAlloc(size_t n){++jsonAllocations;if(rejectJsonAllocation||(failJsonAt&&jsonAllocations==failJsonAt))return nullptr;void *p=std::malloc(n);if(p)++jsonLive;return p;}
static void trackedJsonFree(void *p){if(p){assert(jsonLive>0);--jsonLive;std::free(p);}}
void *operator new(std::size_t size){
    if(rejectCppAllocation)throw std::bad_alloc();
    if(void *p=std::malloc(size?size:1))return p;
    throw std::bad_alloc();
}
void operator delete(void *p) noexcept {std::free(p);}
void operator delete(void *p,std::size_t) noexcept {std::free(p);}
#include "platform/esp32/MvtWssDiagnostics.h"
MvtWssDiagnostic testDiagnostic = {};
#if MVT_WSS_STRESS_TEST
#include "modules/MvtWssStressControl.h"
bool testHeapIntegrity=true;
#endif
bool mvt_wss_boot_diagnostic(MvtWssBootDiagnostic *out) {
    *out = {17,3,0,2,0,0,0}; return true;
}
bool mvt_wss_last_diagnostic(MvtWssDiagnostic *out) { *out = testDiagnostic; return out->sequence != 0; }
bool mvt_wss_latest_diagnostic(MvtWssDiagnostic *out) { *out = testDiagnostic; return out->sequence != 0; }
#define private public
#define protected public
#include "modules/MvtWssGateway.h"
#include "modules/MvtRelayEndpoint.h"
#undef protected
#undef private
#include "modules/MvtPayload.h"
#include "graphics/MvtCompactScreen.h"
#include "modules/MvtOtaHealth.h"
uint32_t testMillis = 20000;
meshtastic_LocalConfig config = meshtastic_LocalConfig_init_default;
meshtastic_LocalModuleConfig moduleConfig = meshtastic_LocalModuleConfig_init_default;
meshtastic_User owner = meshtastic_User_init_default;
Pool packetPool;
meshtastic_ChannelFile channelFile{};
Channels channels;
NodeDB db;
NodeDB *nodeDB = &db;
Router radio;
Router *router = &radio;
PowerStatus power;
PowerStatus *powerStatus = &power;
TestWiFi WiFi;
std::vector<std::string> testSent;
bool testSendFailure = false;
bool testSendBusy = false;
bool testWsInitFailure = false, testWsStartFailure = false;
bool testOtaWorkerRunning = false;
bool testOtaActive = false;
unsigned testWifiRecoveryRequests = 0;
bool requestWifiReconnect(){++testWifiRecoveryRequests;return true;}
const char *testOtaStartError = "UPDATE_REJECTED";
unsigned testOtaStartCalls = 0;
int testWsCreated = 0, testWsDestroyed = 0;
// Flash NodeDB serialization is outside this host adapter; wire protobufs
// still use the actual generated 2.7.15 descriptors and nanopb implementation.
bool meshtastic_NodeDatabase_callback(pb_istream_t *, pb_ostream_t *, const pb_field_t *) { return false; }
int checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while(0)
using Json = std::unique_ptr<cJSON, decltype(&cJSON_Delete)>;
Json parse(const std::string &s) { return Json(!s.empty()&&uint8_t(s[0])==8?MvtWssMessageCodec::decode(reinterpret_cast<const uint8_t *>(s.data()),s.size()):cJSON_Parse(s.c_str()), cJSON_Delete); }
Json wireObject(cJSON *source) {
    Json owned(source,cJSON_Delete);
    char *text=cJSON_PrintUnformatted(source);
    Json result(text?cJSON_Parse(text):nullptr,cJSON_Delete);cJSON_free(text);return result;
}
const char *sget(cJSON *j, const char *key) { auto *v = cJSON_GetObjectItemCaseSensitive(j, key); return cJSON_IsString(v) ? v->valuestring : ""; }
double nget(cJSON *j, const char *key) { auto *v = cJSON_GetObjectItemCaseSensitive(j, key); return cJSON_IsNumber(v) ? v->valuedouble : 0; }
std::string binaryFixture(const std::string &text) {
    auto object=parse(text);if(!object)return text;
    const auto type=MvtWssMessageCodec::kind(sget(object.get(),"type"));
    if(type==5){auto *stamp=cJSON_DetachItemFromObjectCaseSensitive(object.get(),"timestamp");if(stamp)cJSON_AddItemToObject(object.get(),"timestamp_ms",stamp);}
    uint8_t buffer[4096];const size_t size=MvtWssMessageCodec::encode(buffer,sizeof(buffer),type,object.get());
    CHECK(size);return std::string(reinterpret_cast<char *>(buffer),size);
}
void frame(MvtWssGateway &g, const std::string &text, size_t chunk = 2048, const char **firstBuffer = nullptr) {
    std::string encoded;const std::string &s=!text.empty()&&text[0]=='{'?(encoded=binaryFixture(text)):text;
    for (size_t off = 0; off < s.size(); off += chunk) {
        esp_websocket_event_data_t d = {s.data() + off, int(std::min(chunk, s.size() - off)), 2, nullptr, nullptr, int(s.size()), int(off)};
        g.receiveFrame(d);
        if (!off && firstBuffer) *firstBuffer = g.frame.data();
    }
}
void healthyTick(MvtWssGateway &g);
void flush(MvtWssGateway &g) {
    for (int i = 0; i < 100 && (!g.outgoing.empty() || g.snapshotPending); ++i) healthyTick(g);
}
Json lastEvent(MvtWssGateway &g, const char *type) {
    flush(g);
    for (auto it = testSent.rbegin(); it != testSent.rend(); ++it) {
        auto j = parse(*it); if (strcmp(sget(j.get(), "type"), type) == 0) return j;
    }
    return Json(nullptr, cJSON_Delete);
}
meshtastic_MeshPacket incoming(uint32_t from, uint32_t req, meshtastic_PortNum port) {
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_default;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.from = from; p.to = db.getNodeNum(); p.id = radio.nextId++; p.decoded.request_id = req;
    p.decoded.portnum = port; p.hop_start = 3; p.hop_limit = 1; p.rx_snr = 6.25; return p;
}
void ack(MvtWssGateway &g, uint32_t from, uint32_t id, int reason = 0, uint32_t to = 0x11223344) {
    auto p = incoming(from, id, meshtastic_PortNum_ROUTING_APP); p.to = to;
    meshtastic_Routing r = meshtastic_Routing_init_default;
    r.which_variant = meshtastic_Routing_error_reason_tag; r.error_reason = meshtastic_Routing_Error(reason);
    p.decoded.payload.size = pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_Routing_msg, &r);
    g.handleReceived(p);
}
void command(MvtWssGateway &g, const char *text) {
    g.handleIncomingDocument(cJSON_Parse(text));
    // Existing wire assertions inspect the next actual dispatch, after spacing.
    bool queued=std::any_of(g.pending.begin(),g.pending.end(),[](const MvtWssGateway::Pending &p){return !p.id;}) ||
        std::any_of(g.polls.begin(),g.polls.end(),[](const MvtWssGateway::Poll &p){return !p.sent;}) ||
        std::any_of(g.airPolls.begin(),g.airPolls.end(),[](const MvtWssGateway::AirPoll &p){return !p.sent;});
    if(queued&&!g.diagnosticSlot()){testMillis=g.nextDiagnosticAt;healthyTick(g);}
}
void healthyTick(MvtWssGateway &g) {
    if(g.authenticated)g.handleIncomingDocument(cJSON_Parse("{\"type\":\"GATEWAY_HEARTBEAT_ACK\",\"timestamp\":1700000000000}"));
    g.runOnce();
    if(testAcknowledgeChat && !testSent.empty()) {
        auto sent=parse(testSent.back());
        if(std::string(sget(sent.get(),"type"))=="CHAT_MESSAGE") {
            auto *message=cJSON_GetObjectItem(sent.get(),"message");
            const auto ack=std::string("{\"type\":\"CHAT_STATUS_UPDATE\",\"status\":\"RECEIVED\",\"id\":")+
                std::to_string(uint32_t(nget(message,"id")))+"}";
            g.handleIncomingDocument(cJSON_Parse(ack.c_str()));
        }
    }
}
int main(int argc, char **argv) {
    const std::string directEndpoint = "wss://relay.movetain.app:443/ws";
    for (const auto *url : {"", "movetain.app", "wss://movetain.app/ws", "wss://movetain.app:443/ws", "relay.movetain.app:443"})
        assert(mvtRelayEndpoint(url) == directEndpoint);
    for (const auto *url : {"wss://example.org/ws", "wss://movetain.app/ws?test", "ws://movetain.app/ws", "wss://movetain.app.evil/ws"})
        assert(mvtRelayEndpoint(url) == url);
    CHECK(mvtOtaHealth::ready(true,true,true,1000,27260,16372));
    CHECK(!mvtOtaHealth::ready(false,true,true,1000,27260,16372));
    CHECK(!mvtOtaHealth::ready(true,false,true,1000,27260,16372));
    CHECK(!mvtOtaHealth::ready(true,true,false,1000,27260,16372));
    CHECK(!mvtOtaHealth::ready(true,true,true,30000,27260,16372));
    CHECK(!mvtOtaHealth::ready(true,true,true,1000,16383,16372));
    CHECK(!mvtOtaHealth::ready(true,true,true,1000,27260,4095));
    config.lora.tx_enabled = true; config.lora.hop_limit = 4; config.lora.use_preset=true; config.lora.modem_preset=meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST; moduleConfig.mqtt.enabled = true;
    strcpy(moduleConfig.mqtt.username, "ROOM1"); strcpy(moduleConfig.mqtt.password, "relay-secret");
    strcpy(owner.short_name, "MVT"); strcpy(owner.long_name, "Movetain Host");
    meshtastic_NodeInfoLite peer = {}; peer.num = 0xaabbccdd; peer.channel = 2;
    config.security.private_key.size = 32; memset(config.security.private_key.bytes, 7, 32);
    peer.user.public_key.size = 32; memset(peer.user.public_key.bytes, 8, 32);
    peer.last_heard = 1700000000; peer.has_user = true; strcpy(peer.user.short_name, "A"); db.nodes.push_back(peer);
    MvtWssGateway g;
    testOtaWorkerRunning=true;healthyTick(g);CHECK(g.transport.client==nullptr);
    testOtaWorkerRunning=false;
    healthyTick(g); CHECK(g.transport.client != nullptr); CHECK(!g.authenticated);
    g.socketConnected = true; healthyTick(g); CHECK(g.authSent);
    CHECK(std::string(sget(parse(testSent.back()).get(), "type")) == "AUTH_GATEWAY");
    command(g, "{\"type\":\"CMD_TX_LORA_CHAT\",\"id\":42,\"text\":\"blocked\"}"); CHECK(radio.sent.empty());
    frame(g, "{\"type\":\"AUTH_GATEWAY_SUCCESS\"}", 5); healthyTick(g); CHECK(g.authenticated);
    frame(g, "{\"type\":\"GATEWAY_HEARTBEAT_ACK\",\"timestamp\":1791892800000}"); healthyTick(g);
    CHECK(g.nowMs() == 1791892800000ULL); flush(g);
    {
        auto e=parse("{\"type\":\"NODE_REMOVE\"}");
        testSendBusy=true;CHECK(!g.sendDocument(e.get()));CHECK(!g.inputFault);CHECK(g.socketConnected);
        testSendBusy=false;CHECK(g.sendDocument(e.get()));
        testSendFailure=true;CHECK(!g.sendDocument(e.get()));CHECK(!g.inputFault);
        testSendFailure=false;g.inputFault=false;
        testSent.pop_back();
    }
    {
        auto e=parse("{\"type\":\"GATEWAY_HEARTBEAT\",\"gatewayInfo\":{\"diagnostic\":\"payload larger than the string small-buffer storage\"}}");
        testSendBusy=true;
        bool threw=false,accepted=true;
        rejectCppAllocation=true;
        try{accepted=g.sendDocument(e.get());}catch(const std::bad_alloc&){threw=true;}
        rejectCppAllocation=false;testSendBusy=false;
        CHECK(!threw);CHECK(!accepted);CHECK(g.socketConnected);
        cJSON_Hooks hooks{trackedJsonAlloc,trackedJsonFree};cJSON_InitHooks(&hooks);
        rejectJsonAllocation=true;jsonAllocations=0;
        CHECK(g.sendDocument(e.get()));CHECK(jsonAllocations==0);CHECK(jsonLive==0);testSent.pop_back();
        g.socketConnected=false;jsonAllocations=0;CHECK(!g.sendDocument(e.get()));CHECK(jsonAllocations==0);g.socketConnected=true;
        rejectJsonAllocation=false;testSendBusy=true;
        CHECK(!g.sendDocument(e.get()));CHECK(jsonLive==0);
        testSendBusy=false;CHECK(g.sendDocument(e.get()));CHECK(jsonLive==0);
        cJSON_InitHooks(nullptr);testSent.pop_back();
    }
    {
        const auto sentBefore=testSent.size();
        g.snapshot.push_back("N!aabbccdd");g.snapshotPending=true;
        g.outgoing.push_back("{\"type\":\"NODE_REMOVE\"}");
        testAdmissionFull=true;
        cJSON_Hooks hooks{trackedJsonAlloc,trackedJsonFree};cJSON_InitHooks(&hooks);jsonAllocations=0;
        g.sendHeartbeat();g.sendAuthGateway();g.sendSnapshot();g.runOnce();
        CHECK(jsonAllocations==0&&jsonLive==0);CHECK(g.snapshot.size()==1&&g.outgoing.size()==1);
        CHECK(testSent.size()==sentBefore);
        cJSON_InitHooks(nullptr);testAdmissionFull=false;flush(g);
        CHECK(g.snapshot.empty()&&g.outgoing.empty());
        CHECK(lastEvent(g,"NODE_REMOVE")!=nullptr);
        testSent.erase(testSent.begin()+sentBefore,testSent.end());
    }
    {
        cJSON_Hooks hooks{trackedJsonAlloc,trackedJsonFree};cJSON_InitHooks(&hooks);
        testSendBusy=true;const bool savedAuthSent=g.authSent;
        const auto savedDiagnostic=testDiagnostic;
        for(unsigned operation=0;operation<4;++operation){
            testDiagnostic=savedDiagnostic;
            if(operation>=2){testDiagnostic.sequence=1;std::strcpy(testDiagnostic.stage,"connect");testDiagnostic.tlsError=0x8001;}
            auto sendInfo=[&](){if(operation%2)g.sendAuthGateway();else g.sendHeartbeat();};
            jsonAllocations=0;failJsonAt=0;sendInfo();const unsigned allocations=jsonAllocations;CHECK(jsonLive==0);
            // Bounded wire diagnostics avoid the per-field tree entirely.
            // Original rich auth needed 182 allocations; static keys needed 141.
            const unsigned limits[]={90,94,97,101};
            CHECK(allocations<=limits[operation]);
            for(unsigned fault=1;fault<=allocations;++fault){
                jsonAllocations=0;failJsonAt=fault;sendInfo();
                if(jsonLive)std::fprintf(stderr,"gateway operation=%u allocation fault=%u leaked=%u\n",operation,fault,jsonLive);
                CHECK(jsonLive==0);
            }
            std::printf("PASS gateway JSON OOM operation=%u: %u individual allocation failures, no retained blocks\n",operation,allocations);
        }
        testDiagnostic=savedDiagnostic;
        g.authSent=savedAuthSent;
        failJsonAt=0;testSendBusy=false;cJSON_InitHooks(nullptr);
    }
    {
        const auto first=testSent.size();
        const auto previousHeartbeat=g.lastHeartbeatMs.load();
        // A busy WiFi heap must not pay for the full metadata tree just to
        // prove liveness. Also cover fragmentation with ample total memory.
        for(auto limits : {std::make_pair(size_t(8192),size_t(4096)),
                           std::make_pair(size_t(50000),size_t(2048))}) {
            testDmaFree=limits.first;testDmaLargest=limits.second;
            g.sendHeartbeat();
            auto heartbeat=parse(testSent.back());
            CHECK(std::string(sget(heartbeat.get(),"type"))=="GATEWAY_HEARTBEAT");
            CHECK(cJSON_GetObjectItem(heartbeat.get(),"gatewayInfo")==nullptr);
            CHECK(nget(heartbeat.get(),"timestamp")>0);
            CHECK(testSent.back().size()<=15);
            CHECK(g.lastHeartbeatMs==testMillis);
        }
        testDmaFree=50000;testDmaLargest=20000;
        g.sendHeartbeat();
        auto heartbeat=parse(testSent.back());
        CHECK(cJSON_GetObjectItem(heartbeat.get(),"gatewayInfo")==nullptr);
        CHECK(testSent.size()==first+3);
        g.lastHeartbeatMs=previousHeartbeat;
        testSent.erase(testSent.begin()+first,testSent.end());
    }
    {
        const auto first=testSent.size();
        const char *update="{\"type\":\"CMD_FIRMWARE_UPDATE\",\"jobId\":\"rejection-test\"}";
        for(const char *reason : {"TASK_MEMORY","QUEUE_MEMORY","UPDATE_BUSY","UPDATE_UNSUPPORTED","UPDATE_TRANSFER","UPDATE_TARGET_CHANGED","UPDATE_REJECTED"}) {
            testOtaStartError=reason;
            const auto calls=testOtaStartCalls;
            command(g,update);
            auto rejected=lastEvent(g,"FIRMWARE_UPDATE_STATE");
            CHECK(rejected!=nullptr);CHECK(testOtaStartCalls==calls+1);
            CHECK(std::string(sget(rejected.get(),"error"))==reason);
            CHECK(std::string(sget(rejected.get(),"jobId"))=="rejection-test");
            CHECK(nget(rejected.get(),"nodeId")==db.getNodeNum());
            CHECK(std::string(sget(rejected.get(),"state"))=="failed");
        }
        powerStatus=nullptr;
        const auto calls=testOtaStartCalls;
        command(g,update);
        auto rejected=lastEvent(g,"FIRMWARE_UPDATE_STATE");
        CHECK(std::string(sget(rejected.get(),"error"))=="LOW_POWER");
        CHECK(testOtaStartCalls==calls);
        powerStatus=&power;testOtaStartError="UPDATE_REJECTED";
        // Fault-injection events are separate from the radio protocol transcript.
        testSent.erase(testSent.begin()+first,testSent.end());
    }
    auto initialNode = lastEvent(g, "NODE_UPDATE");
    CHECK(nget(cJSON_GetObjectItem(initialNode.get(), "node"), "lastUpdateMs") == 1700000000000ULL);
    // Activity evidence is live RF only, never generated by a NodeDB snapshot.
    {
        auto rf = incoming(0xaabbccdd, 0, meshtastic_PortNum_TEXT_MESSAGE_APP);
        rf.rx_time = 1700000010;
        g.handleReceived(rf);
        auto heard = lastEvent(g, "NODE_RADIO_ACTIVITY");
        CHECK(nget(heard.get(), "from") == rf.from);
        CHECK(nget(heard.get(), "id") == rf.id);
        CHECK(nget(heard.get(), "rxAt") == 1700000010000ULL);
    }
    auto gateway = wireObject(g.gatewayInfo());
    CHECK(!cJSON_GetObjectItem(gateway.get(), "lastDisconnectDiag"));
    CHECK(!cJSON_GetObjectItem(gateway.get(), "lastAttemptDiag"));
    auto *bootDiagnostic=cJSON_GetObjectItem(gateway.get(), "bootDiagnostic");
    CHECK(nget(bootDiagnostic,"bootId")==17&&nget(bootDiagnostic,"resetReason")==3);
    CHECK(nget(bootDiagnostic,"bootCount")==2&&nget(bootDiagnostic,"sleepIntent")==0);
    testDiagnostic.sequence=1;testDiagnostic.bootId=17;testDiagnostic.tlsError=32776;
    strcpy(testDiagnostic.stage,"read");
    auto diagnosticGateway = wireObject(g.gatewayInfo());
    auto *diagnostic = cJSON_GetObjectItem(diagnosticGateway.get(), "lastDisconnectDiag");
    CHECK(nget(diagnostic,"tlsError")==32776);
    CHECK(nget(diagnostic,"bootId")==17);
    CHECK(std::string(sget(diagnostic,"stage"))=="read");
    CHECK(nget(cJSON_GetObjectItem(diagnosticGateway.get(),"lastAttemptDiag"),"sequence")==1);
    CHECK(nget(diagnostic,"largestBlock")==0);
    testDiagnostic = {};
    CHECK(std::string(sget(gateway.get(), "nodeName")) == "Movetain Host");
    CHECK(std::string(sget(gateway.get(), "shortName")) == "MVT");
    CHECK(std::string(sget(gateway.get(), "frequency")) == "433.175 MHz");
    meshtastic_NodeInfoLite unknown = {}; unknown.num = 0x55555555;
    meshtastic_NodeInfoLite ignored = {}; ignored.num = 0x66666666; ignored.is_ignored = true;
    meshtastic_NodeInfoLite own = {}; own.num = db.getNodeNum();
    db.nodes.push_back(unknown); db.nodes.push_back(ignored); db.nodes.push_back(own);
    const size_t snapshotStart = testSent.size(); g.snapshotPending = true; flush(g);
    unsigned snapshotNodes = 0;
    for (size_t i = snapshotStart; i < testSent.size(); ++i) {
        auto item = parse(testSent[i]);
        if (std::string(sget(item.get(), "type")) != "NODE_UPDATE") continue;
        ++snapshotNodes; auto *data = cJSON_GetObjectItem(item.get(), "node");
        CHECK(nget(data,"nodeId") != ignored.num && nget(data,"nodeId") != own.num);
        if (nget(data,"nodeId") == unknown.num) CHECK(nget(data,"lastUpdateMs") == 0);
    }
    CHECK(snapshotNodes == 2);
    // Dense RF environments: a complete NodeDB snapshot must stream one node
    // at a time, retain its cursor under backpressure and not silently stop at
    // the separate 96-entry enriched-node cache limit. Host logic/capacity test,
    // not a claim that 1000 NodeInfoLite objects fit in ESP32 RAM.
    {
        auto savedDb=std::move(db.nodes);auto savedNodes=std::move(g.nodes);
        auto savedWaypoints=std::move(g.waypoints);
        for(unsigned count: {200u,1000u}){
            db.nodes.clear();g.nodes.clear();g.snapshot.clear();g.snapshotNodes.clear();g.waypoints.clear();
            for(unsigned i=0;i<count;++i){
                meshtastic_NodeInfoLite n={};n.num=0x22000000+i;n.has_user=true;
                std::snprintf(n.user.long_name,sizeof(n.user.long_name),"Dense test node %u",i);
                std::snprintf(n.user.short_name,sizeof(n.user.short_name),"%03u",i%1000);
                n.last_heard=1700000000;db.nodes.push_back(n);
            }
            g.authenticated=false;
            auto localCache=parse("{}");cJSON_AddNumberToObject(localCache.get(),"temperature",25);
            g.cacheNode("!11223344",localCache.get());
            for(const auto &n:db.nodes){g.publishNode(g.nodeDocument(n.num));CHECK(g.nodeCacheBytes()<=8192);}
            CHECK(g.nodes.count("!11223344")==1);
            auto retainedLocal=parse(g.nodes.at("!11223344").document);CHECK(nget(retainedLocal.get(),"temperature")==25);
            CHECK(!g.nodes.empty()&&g.nodes.size()<=96);
            size_t cachedBytes=0;for(const auto &n:g.nodes)cachedBytes+=n.first.size()+n.second.document.size();
            const auto initialCachedEntries=g.nodes.size(),initialCacheAccounted=g.nodeCacheBytes();
            CHECK(cachedBytes<=8192); // dense-network RAM budget regression
            auto large=parse("{}");std::string content(5000,'x');
            cJSON_AddStringToObject(large.get(),"comment",content.c_str());
            g.cacheNode("!22000000",large.get());CHECK(g.nodeCacheBytes()<=8192&&g.nodes.count("!11223344"));
            content.assign(9000,'x');cJSON_ReplaceItemInObject(large.get(),"comment",cJSON_CreateString(content.c_str()));
            g.cacheNode("!22000000",large.get());CHECK(g.nodeCacheBytes()<=8192&&!g.nodes.count("!22000000"));
            g.authenticated=true;g.snapshotPending=true;
            const size_t start=testSent.size();testAdmissionFull=true;g.sendSnapshot();
            CHECK(g.snapshot.empty()&&g.snapshotPending&&testSent.size()==start);
            testAdmissionFull=false;g.sendSnapshot();CHECK(g.snapshotNodes.size()==count-1&&g.snapshot.empty());
            const auto cursor=g.snapshotNodes.front();testAdmissionFull=true;g.sendSnapshot();
            CHECK(g.snapshotNodes.size()==count-1&&g.snapshotNodes.front()==cursor&&testSent.size()==start+1);
            testAdmissionFull=false;
            for(unsigned i=1;i<count;++i)g.sendSnapshot();
            CHECK(g.snapshot.empty()&&g.snapshotNodes.empty()&&!g.snapshotPending&&testSent.size()==start+count);
            std::set<uint32_t> ids;size_t maxFrame=0;
            for(size_t i=start;i<testSent.size();++i){
                auto e=parse(testSent[i]);auto *n=cJSON_GetObjectItem(e.get(),"node");
                CHECK(n&&cJSON_IsTrue(cJSON_GetObjectItem(e.get(),"snapshot")));
                CHECK(ids.insert(uint32_t(nget(n,"nodeId"))).second);
                maxFrame=std::max(maxFrame,testSent[i].size());
            }
            CHECK(ids.size()==count&&maxFrame<=8192);
            std::printf("PASS dense NodeDB: nodes=%u initial_cached=%u initial_serialized_bytes=%u initial_accounted_bytes=%u after_oversize_cached=%u max_frame=%u complete_unique_snapshot_under_backpressure\n",count,unsigned(initialCachedEntries),unsigned(cachedBytes),unsigned(initialCacheAccounted),unsigned(g.nodes.size()),unsigned(maxFrame));
            testSent.erase(testSent.begin()+start,testSent.end());
        }
        db.nodes=std::move(savedDb);g.nodes=std::move(savedNodes);g.waypoints=std::move(savedWaypoints);
    }
    // JSON escaping, signed Android node ID, exact ID and channel, binary MV.
    command(g, u8"{\"type\":\"CMD_TX_LORA_CHAT\",\"id\":42,\"recipientId\":-1430532899,\"senderCallsign\":\"HQ\",\"text\":\"Привет \\\"А\\\"\\nстрока\",\"isSos\":true}");
    CHECK(radio.sent.size() == 1); auto sent = radio.sent.back();
    CHECK(sent.to == 0xaabbccdd && sent.id == 42 && sent.want_ack && sent.channel == 2);
    CHECK(sent.decoded.portnum == meshtastic_PortNum_PRIVATE_APP);
    mvt::Payload payload; CHECK(mvt::decode(sent.decoded.payload.bytes, sent.decoded.payload.size, payload));
    CHECK(payload.comment == u8"Привет \"А\"\nстрока" && payload.flags == 6);
    CHECK(radio.sent.back().pki_encrypted); CHECK(radio.sent.back().public_key.size == 32);
    command(g, "{\"type\":\"CMD_TX_LORA_CHAT\",\"id\":42,\"text\":\"duplicate\"}"); CHECK(radio.sent.size() == 1);
    ack(g, 9, 42); ack(g, db.getNodeNum(), 42); ack(g, 0xaabbccdd, 42, 0, 5); ack(g, 0xaabbccdd, 43);
    CHECK(g.pending.size() == 1);
    ack(g, 0xaabbccdd, 42); CHECK(g.pending.empty());
    auto st = lastEvent(g, "CHAT_STATUS_UPDATE"); CHECK(std::string(sget(st.get(), "status")) == "DELIVERED");
    command(g, "{\"type\":\"CMD_TX_LORA_CHAT\",\"id\":44,\"text\":\"broadcast\"}");
    CHECK(radio.sent.back().to == 0xffffffff && !radio.sent.back().want_ack);
    CHECK(std::string(sget(lastEvent(g, "CHAT_STATUS_UPDATE").get(), "status")) == "SENT");
    size_t count = radio.sent.size();
    auto malformed=binaryFixture("{\"type\":\"CMD_TX_LORA_CHAT\",\"id\":45,\"text\":\"bad\"}")+"garbage";
    g.handleIncomingCommand(reinterpret_cast<const uint8_t *>(malformed.data()),malformed.size());
    CHECK(g.inputFault&&radio.sent.size()==count);g.inputFault=false;
    command(g, "{\"type\":\"CMD_TX_LORA_CHAT\",\"id\":45,\"recipientId\":2.5,\"text\":\"bad\"}"); CHECK(radio.sent.size() == count);
    std::string longText(234, 'x');
    command(g, ("{\"type\":\"CMD_TX_LORA_CHAT\",\"id\":46,\"text\":\"" + longText + "\"}").c_str());
    CHECK(radio.sent.size() == count); CHECK(std::string(sget(lastEvent(g, "CHAT_STATUS_UPDATE").get(), "status")) == "FAILED");
    // Timeout is unconfirmed; a late target ACK can still prove delivery.
    command(g, "{\"type\":\"CMD_TX_LORA_CHAT\",\"id\":47,\"recipientId\":2864434397,\"text\":\"late\"}");
    testMillis += 120001; healthyTick(g);
    CHECK(std::string(sget(lastEvent(g, "CHAT_STATUS_UPDATE").get(), "status")) == "UNCONFIRMED");
    ack(g, 0xaabbccdd, 47); CHECK(std::string(sget(lastEvent(g, "CHAT_STATUS_UPDATE").get(), "status")) == "DELIVERED");
    // Dispatch failure is not delivery.
    radio.fail = true; command(g, "{\"type\":\"CMD_TX_LORA_CHAT\",\"id\":48,\"recipientId\":2,\"text\":\"fail\"}"); radio.fail = false;
    CHECK(std::string(sget(lastEvent(g, "CHAT_STATUS_UPDATE").get(), "status")) == "FAILED");
    command(g, "{\"type\":\"CMD_TX_LORA_WAYPOINT\",\"recipientId\":2864434397,\"waypoint\":{\"title\":\"Target\",\"comment\":\"точка\",\"latitude\":43.2,\"longitude\":76.8,\"altitude\":1234,\"isTarget\":true}}");
    CHECK(radio.sent.back().to == 0xaabbccdd); CHECK(mvt::decode(radio.sent.back().decoded.payload.bytes, radio.sent.back().decoded.payload.size, payload));
    CHECK(payload.icon == 5 && payload.altitude == 1234 && payload.name == "HQ" && payload.comment == u8"точка");
    CHECK(radio.sent.back().pki_encrypted && radio.sent.back().public_key.size == 32);
    command(g, "{\"type\":\"CMD_TX_LORA_WAYPOINT\",\"senderCallsign\":\"MVT_TEST\",\"waypoint\":{\"title\":\"QA050-ANIMATION\",\"comment\":\"\",\"latitude\":43.2,\"longitude\":76.8,\"isTarget\":true}}");
    CHECK(mvt::decode(radio.sent.back().decoded.payload.bytes, radio.sent.back().decoded.payload.size, payload));
    CHECK(payload.name == "MVT_TEST" && payload.comment == "QA050-ANIMATION" && payload.icon == 5);
    command(g, "{\"type\":\"CMD_TX_LORA_WAYPOINT\",\"waypoint\":{\"title\":\"My Location\",\"latitude\":43.2,\"longitude\":76.8}}");
    CHECK(mvt::decode(radio.sent.back().decoded.payload.bytes, radio.sent.back().decoded.payload.size, payload));
    CHECK(payload.name == "HQ" && payload.comment == "My Location");
    g.pending.clear();
    // Known node: position and telemetry, independently correlated and paced.
    command(g, "{\"type\":\"CMD_PING_NODE\",\"targetNodeId\":2864434397}"); sent = radio.sent.back();
    CHECK(sent.decoded.want_response && sent.decoded.portnum == meshtastic_PortNum_POSITION_APP);
    const uint32_t positionId = sent.id;
    const size_t beforeThrottle = radio.sent.size();
    command(g, "{\"type\":\"CMD_PING_NODE\",\"targetNodeId\":2864434397}");
    CHECK(radio.sent.size() == beforeThrottle);
    testMillis += g.polls.front().spacing; healthyTick(g); sent = radio.sent.back();
    CHECK(sent.decoded.portnum == meshtastic_PortNum_TELEMETRY_APP && sent.id != positionId);
    meshtastic_Telemetry t = meshtastic_Telemetry_init_default; t.which_variant = meshtastic_Telemetry_device_metrics_tag;
    t.variant.device_metrics.has_battery_level = true; t.variant.device_metrics.battery_level = 66;
    auto p = incoming(0xaabbccdd, sent.id + 50, meshtastic_PortNum_TELEMETRY_APP);
    p.decoded.payload.size = pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_Telemetry_msg, &t);
    g.handleReceived(p); CHECK(!g.polls.front().command.telemetryReceived);
    p.decoded.request_id = sent.id; p.id = radio.nextId++; g.handleReceived(p);
    CHECK(g.polls.front().command.telemetryReceived && !g.polls.front().command.positionReceived);
    auto result = lastEvent(g, "PING_RESULT"); CHECK(nget(result.get(), "batteryPct") == 66 && nget(result.get(), "hops") == 2);
    // A delayed position reply remains valid after telemetry has already arrived.
    meshtastic_Position position = meshtastic_Position_init_default;
    position.has_latitude_i = true; position.has_longitude_i = true;
    position.latitude_i = 499400000; position.longitude_i = 826100000; position.precision_bits = 10;
    p = incoming(0xaabbccdd, positionId, meshtastic_PortNum_POSITION_APP);
    p.decoded.payload.size = pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_Position_msg, &position);
    g.handleReceived(p); healthyTick(g); CHECK(g.polls.empty());
    result = lastEvent(g, "PING_RESULT");
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(result.get(), "positionReceived")));
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(result.get(), "telemetryReceived")));
    auto node = lastEvent(g, "NODE_UPDATE");
    CHECK(nget(cJSON_GetObjectItem(node.get(), "node"), "lat") == 49.94);
    CHECK(nget(cJSON_GetObjectItem(node.get(), "node"), "precisionBits") == 10);
    // Empty GPS reply does not delete the last known location.
    p = incoming(0xaabbccdd, 0, meshtastic_PortNum_POSITION_APP);
    position = meshtastic_Position_init_default;
    p.decoded.payload.size = pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_Position_msg, &position);
    g.handleReceived(p); node = lastEvent(g, "NODE_UPDATE");
    CHECK(nget(cJSON_GetObjectItem(node.get(), "node"), "lat") == 49.94);
    CHECK(cJSON_IsFalse(cJSON_GetObjectItem(cJSON_GetObjectItem(node.get(), "node"), "gpsFix")));
    CHECK(nget(cJSON_GetObjectItem(node.get(), "node"), "precisionBits") == 10);
    for (unsigned bits : {15u, 19u, 32u, 0u, 33u}) {
        position.has_latitude_i = position.has_longitude_i = true;
        position.latitude_i = 0; position.longitude_i = 826100000; position.precision_bits = bits;
        p.id = radio.nextId++;
        p.decoded.payload.size = pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_Position_msg, &position);
        g.handleReceived(p);
        node = lastEvent(g, "NODE_UPDATE");
        auto *precision = cJSON_GetObjectItem(cJSON_GetObjectItem(node.get(), "node"), "precisionBits");
        CHECK(cJSON_IsNumber(precision) && precision->valueint == int(bits <= 32 ? bits : 0));
    }
    // Unknown node gets three requests with independent IDs.
    command(g, "{\"type\":\"CMD_PING_NODE\",\"targetNodeId\":1234567}");
    CHECK(radio.sent.back().decoded.portnum == meshtastic_PortNum_NODEINFO_APP);
    testMillis += g.polls.front().spacing; healthyTick(g);
    CHECK(radio.sent.back().decoded.portnum == meshtastic_PortNum_POSITION_APP);
    testMillis += g.polls.front().spacing; healthyTick(g);
    CHECK(radio.sent.back().decoded.portnum == meshtastic_PortNum_TELEMETRY_APP);
    testMillis += 120001; healthyTick(g); CHECK(g.polls.empty());
    command(g, "{\"type\":\"CMD_POLL_ENV\",\"targetNodeId\":2864434397}"); sent = radio.sent.back();
    t = meshtastic_Telemetry_init_default; t.which_variant = meshtastic_Telemetry_environment_metrics_tag;
    t.time = 1699999980;
    t.variant.environment_metrics.has_temperature = true; t.variant.environment_metrics.temperature = -12.5;
    t.variant.environment_metrics.has_gas_resistance = true; t.variant.environment_metrics.gas_resistance = 125.5;
    t.variant.environment_metrics.has_relative_humidity = true; t.variant.environment_metrics.relative_humidity = 75;
    p = incoming(0xaabbccdd, sent.id, meshtastic_PortNum_TELEMETRY_APP);
    p.decoded.payload.size = pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_Telemetry_msg, &t);
    g.handleReceived(p); result = lastEvent(g, "POLL_ENV_RESULT"); CHECK(nget(result.get(), "temperature") == -12.5);
    CHECK(nget(result.get(), "gasResistance") == 125.5);
    // Real AirQualityMetrics wire fields: explicit zero wins over environmental fallback.
    t = meshtastic_Telemetry_init_default; t.which_variant = meshtastic_Telemetry_air_quality_metrics_tag;
    t.time = 1700000000;
    t.variant.air_quality_metrics.has_co2_temperature = true; t.variant.air_quality_metrics.co2_temperature = -3;
    t.variant.air_quality_metrics.has_pm25_standard = true; t.variant.air_quality_metrics.pm25_standard = 0;
    t.variant.air_quality_metrics.has_pm25_environmental = true; t.variant.air_quality_metrics.pm25_environmental = 19;
    t.variant.air_quality_metrics.has_co2 = true; t.variant.air_quality_metrics.co2 = 720;
    p = incoming(0xaabbccdd, 0, meshtastic_PortNum_TELEMETRY_APP);
    p.decoded.payload.size = pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_Telemetry_msg, &t);
    g.handleReceived(p); result = lastEvent(g, "NODE_UPDATE");
    auto *airNode = cJSON_GetObjectItem(result.get(), "node");
    CHECK(nget(airNode, "pm25") == 0 && nget(airNode, "co2") == 720);
    CHECK(nget(airNode, "temp") == -12.5 && nget(airNode, "tempAtMs") == 1699999980000ULL);
    CHECK(nget(airNode, "pm25AtMs") == 1700000000000ULL && nget(airNode, "co2AtMs") == 1700000000000ULL);
    CHECK(!cJSON_GetObjectItem(airNode, "iaq"));
    // A sensor without an RTC can report the same value twice. Device telemetry must
    // carry the cached receipt clock without advancing it.
    {
        meshtastic_Telemetry observed = meshtastic_Telemetry_init_default;
        observed.which_variant = meshtastic_Telemetry_environment_metrics_tag;
        observed.variant.environment_metrics.has_temperature = true;
        observed.variant.environment_metrics.temperature = -16.4f;
        auto sendObservation = [&]() {
            auto sample = incoming(0x165adcba, 0, meshtastic_PortNum_TELEMETRY_APP);
            sample.decoded.payload.size = pb_encode_to_bytes(sample.decoded.payload.bytes,
                sizeof(sample.decoded.payload.bytes), &meshtastic_Telemetry_msg, &observed);
            g.handleReceived(sample);
            auto update = lastEvent(g, "NODE_UPDATE");
            auto *node = cJSON_GetObjectItem(update.get(), "node");
            CHECK(nget(node, "tempAtMs") == 0);
            return nget(node, "tempRxMs");
        };
        const auto first = sendObservation();
        observed.time = 1700000000 - 48 * 86400; // RTC regressed, still a live report.
        testMillis += 10;
        const auto second = sendObservation();
        CHECK(first > 0 && second > first);
        observed = meshtastic_Telemetry_init_default;
        observed.which_variant = meshtastic_Telemetry_device_metrics_tag;
        observed.variant.device_metrics.has_battery_level = true;
        observed.variant.device_metrics.battery_level = 79;
        testMillis += 10;
        CHECK(sendObservation() == second);
    }

    command(g, "{\"type\":\"CMD_TRACEROUTE\",\"targetNodeId\":2864434397}"); sent = radio.sent.back();
    meshtastic_RouteDiscovery route = meshtastic_RouteDiscovery_init_default;
    route.route_count = 1; route.route[0] = 7; route.snr_towards_count = 2; route.snr_towards[0] = 20; route.snr_towards[1] = -8;
    route.route_back_count = 1; route.route_back[0] = 8; route.snr_back_count = 2; route.snr_back[0] = 12; route.snr_back[1] = 24;
    p = incoming(0xaabbccdd, sent.id, meshtastic_PortNum_TRACEROUTE_APP);
    p.decoded.payload.size = pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_RouteDiscovery_msg, &route);
    testMillis += 1234;
    g.handleReceived(p); result = lastEvent(g, "TRACEROUTE_RESULT");
    CHECK(nget(result.get(), "durationMs") == 1234);
    CHECK(!cJSON_GetObjectItem(result.get(), "rttMs"));
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(result.get(), "returnRouteKnown")));
    CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(result.get(), "outbound")) == 1); CHECK(nget(result.get(), "outboundLastSnr") == -2);
    // Decode actual protobufs: direct links are known only with recorded route evidence.
    // Also check missing SNR sentinel, multiple relays and millis() wrap-around.
    for (int count = 0; count <= 3; ++count) {
        route = meshtastic_RouteDiscovery_init_default;
        route.route_count = route.route_back_count = count;
        route.snr_towards_count = route.snr_back_count = count + 1;
        for (int i = 0; i < count; ++i) {
            route.route[i] = 7 + i; route.route_back[i] = 7 + count - 1 - i;
            route.snr_towards[i] = INT8_MIN; route.snr_back[i] = -20;
        }
        route.snr_towards[count] = INT8_MIN; route.snr_back[count] = 0;
        p.decoded.payload.size = pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_RouteDiscovery_msg, &route);
        MvtWssGateway::Pending pending(99, 0xaabbccdd, UINT32_MAX - 99, "trace", "!aabbccdd", false);
        const auto savedMillis = testMillis; testMillis = 100;
        g.finishDiagnostic(pending, true, &p);
        testMillis = savedMillis;
        result = lastEvent(g, "TRACEROUTE_RESULT");
        CHECK(nget(result.get(), "durationMs") == 200);
        CHECK(!cJSON_GetObjectItem(result.get(), "rttMs"));
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(result.get(), "outboundKnown")));
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(result.get(), "returnRouteKnown")));
        CHECK(!cJSON_GetObjectItem(result.get(), "outboundLastSnr"));
        CHECK(nget(result.get(), "returnLastSnr") == 0);
        auto *out = cJSON_GetObjectItem(result.get(), "outbound");
        auto *back = cJSON_GetObjectItem(result.get(), "returnRoute");
        CHECK(cJSON_GetArraySize(out) == count && cJSON_GetArraySize(back) == count);
        for (int i = 0; i < count; ++i) {
            CHECK(nget(cJSON_GetArrayItem(out, i), "nodeId") == 7 + i);
            CHECK(nget(cJSON_GetArrayItem(back, i), "nodeId") == 7 + count - 1 - i);
            CHECK(!cJSON_GetObjectItem(cJSON_GetArrayItem(out, i), "snr"));
        }
    }
    route = meshtastic_RouteDiscovery_init_default;
    route.route_count = 1; route.route[0] = 7;
    p.decoded.payload.size = pb_encode_to_bytes(p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes), &meshtastic_RouteDiscovery_msg, &route);
    g.finishDiagnostic(MvtWssGateway::Pending(99, 0xaabbccdd, testMillis, "trace", "!aabbccdd", false), true, &p);
    result = lastEvent(g, "TRACEROUTE_RESULT");
    CHECK(cJSON_IsFalse(cJSON_GetObjectItem(result.get(), "returnRouteKnown")));
    // Virtual beacon, optional signed altitude/heart rate, JSON escaping.
    payload = mvt::Payload(); payload.name = u8"А\"Б"; payload.comment = u8"маяк"; payload.lat = 43.25; payload.lon = 76.9;
    payload.flags = 16 | 32; payload.altitude = -20; payload.heartRate = 101; payload.battery = 80; payload.charging = true;
    p = incoming(0xaabbccdd, 0, meshtastic_PortNum_PRIVATE_APP);
    p.decoded.payload.size = mvt::encode(payload, p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes));
    g.handleReceived(p); result = lastEvent(g, "NODE_UPDATE"); auto *n = cJSON_GetObjectItem(result.get(), "node");
    CHECK(std::string(sget(n, "nodeKey")) == "!aabbccdd_mv"); CHECK(nget(n, "alt") == -20 && nget(n, "heartRate") == 101);
    CHECK(nget(n, "lastUpdateMs") >= 1577836800000.0);
    size_t events = testSent.size(); g.handleReceived(p); flush(g); CHECK(testSent.size() == events);
    // A fresh beacon without HR clears the cached sample; restore on the next valid sample.
    payload.flags = 16; p.id++;
    p.decoded.payload.size = mvt::encode(payload, p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes));
    g.handleReceived(p); result = lastEvent(g, "NODE_UPDATE");
    CHECK(!cJSON_GetObjectItem(cJSON_GetObjectItem(result.get(), "node"), "heartRate"));
    payload.flags = 16 | 32; p.id++;
    p.decoded.payload.size = mvt::encode(payload, p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes));
    g.handleReceived(p); result = lastEvent(g, "NODE_UPDATE");
    CHECK(nget(cJSON_GetObjectItem(result.get(), "node"), "heartRate") == 101);
    // Offline reception is cached and replayed after a successful auth.
    g.authenticated = false; p.id++; payload.name = "Offline";
    p.decoded.payload.size = mvt::encode(payload, p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes)); g.handleReceived(p);
    CHECK(g.nodes.count("!aabbccdd_mv") == 1); command(g, "{\"type\":\"AUTH_GATEWAY_SUCCESS\"}"); flush(g);
    result = lastEvent(g, "NODE_UPDATE"); CHECK(std::string(sget(cJSON_GetObjectItem(result.get(), "node"), "callsign")) == "Offline");
    // A private standard radio text received offline must survive until auth.
    {
        g.authenticated = false;
        auto rx = incoming(0xb7418dc7, 0, meshtastic_PortNum_TEXT_MESSAGE_APP);
        rx.pki_encrypted = true;
        const char *text = "offline private delivery regression";
        rx.decoded.payload.size = strlen(text);
        memcpy(rx.decoded.payload.bytes, text, strlen(text));
        g.handleReceived(rx);
        CHECK(!g.outgoing.empty());
        testAcknowledgeChat=false;
        command(g, "{\"type\":\"AUTH_GATEWAY_SUCCESS\"}");
        auto delivered = lastEvent(g, "CHAT_MESSAGE");
        auto *message = cJSON_GetObjectItem(delivered.get(), "message");
        CHECK(nget(message, "id") == rx.id);
        CHECK(nget(message, "senderId") == rx.from);
        CHECK(std::string(sget(message, "text")) == text);
        CHECK(std::string(sget(message, "encryption")) == "PKI");
        CHECK(!g.outgoing.empty()); // A socket write is not a Relay receipt.
        const auto sentCount=testSent.size();
        testMillis+=15001;healthyTick(g);
        CHECK(testSent.size()>sentCount); // Lost receipts trigger bounded replay.
        command(g,"{\"type\":\"CHAT_STATUS_UPDATE\",\"status\":\"DELIVERED\",\"id\":1}");
        CHECK(!g.outgoing.empty()); // Radio status cannot release a Relay event.
        const auto receipt=std::string("{\"type\":\"CHAT_STATUS_UPDATE\",\"status\":\"RECEIVED\",\"id\":")+std::to_string(rx.id)+"}";
        const auto receiptBytes=binaryFixture(receipt);
        g.handleIncomingCommand(reinterpret_cast<const uint8_t *>(receiptBytes.data()),receiptBytes.size());
        CHECK(g.outgoing.empty());
        testAcknowledgeChat=true;
    }
    // Waypoint deletion removes local replay cache, so it cannot resurrect.
    payload.flags = 1; payload.name = "Target"; p.id++;
    p.decoded.payload.size = mvt::encode(payload, p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes)); g.handleReceived(p); CHECK(g.waypoints.size() == 1);
    command(g, "{\"type\":\"WAYPOINT_DELETED\",\"latitude\":43.25,\"longitude\":76.9}"); CHECK(g.waypoints.empty());
    for (const auto &queued : g.outgoing) {
        auto e = parse(queued);
        CHECK(std::string(sget(e.get(), "type")) != "WAYPOINT");
        auto *msg = cJSON_GetObjectItemCaseSensitive(e.get(), "message");
        if (msg) CHECK(!cJSON_GetObjectItemCaseSensitive(msg, "waypoint"));
    }
    // Actual MV radio packets: sender identity is not the waypoint title.
    p.from = 0xddee1122;
    payload.flags = 1; payload.name = "Field Sender"; payload.comment = "Fast Location"; p.id++;
    p.decoded.payload.size = mvt::encode(payload, p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes)); g.handleReceived(p); flush(g);
    result = lastEvent(g, "WAYPOINT"); auto *wp = cJSON_GetObjectItem(result.get(), "waypoint");
    CHECK(std::string(sget(wp, "title")) == "Fast Location"); CHECK(nget(wp, "latitude") == 43.25);
    // SOS coordinates form a point even when the waypoint flag is absent.
    payload.flags = 4; payload.comment = "SOS"; p.id++;
    p.decoded.payload.size = mvt::encode(payload, p.decoded.payload.bytes, sizeof(p.decoded.payload.bytes)); g.handleReceived(p); flush(g);
    result = lastEvent(g, "WAYPOINT"); wp = cJSON_GetObjectItem(result.get(), "waypoint");
    CHECK(std::string(sget(wp, "title")) == "SOS Emergency"); CHECK(cJSON_IsTrue(cJSON_GetObjectItem(wp, "isSos")));
    result = lastEvent(g, "CHAT_MESSAGE");
    CHECK(cJSON_GetObjectItem(cJSON_GetObjectItem(result.get(), "message"), "waypoint") != nullptr);
    CHECK(g.waypoints.size() == 2);
    command(g, "{\"type\":\"WAYPOINT_DELETED\",\"latitude\":43.25,\"longitude\":76.9,\"title\":\"Fast Location\"}");
    CHECK(g.waypoints.size() == 1); CHECK(g.waypoints.begin()->second.find("SOS Emergency") != std::string::npos);
    // Bulk clear crosses the binary decoder and preserves genuinely newer points.
    {
        MvtWssGateway parity;parity.authenticated=true;
        mvt::Payload point;point.flags=1;point.lat=43;point.lon=76;point.name="Field";
        auto packet=incoming(0xb7418dc7,0,meshtastic_PortNum_PRIVATE_APP);
        for(const char *id:{"point-a","point-b","point-a"}) {
            point.comment=std::string("~WP1~[\"Same place\",\"Field\",\"\",\"\",\"\",\"")+id+"\"]";
            packet.id++;
            packet.decoded.payload.size=mvt::encode(point,packet.decoded.payload.bytes,sizeof(packet.decoded.payload.bytes));
            parity.handleReceived(packet);
        }
        CHECK(parity.waypoints.size()==2); // New ID is new; forwarded ID is unchanged.
        CHECK(parity.waypoints.count("point-a")==1&&parity.waypoints.count("point-b")==1);
        command(parity,"{\"type\":\"WAYPOINT_DELETED\",\"id\":\"point-a\"}");
        CHECK(parity.waypoints.size()==1&&parity.waypoints.count("point-b")==1);
        point.comment=std::string("~WP1~[\"")+std::string(u8"Лагерь Лагерь Лагерь Лагерь Лагерь Лагерь")+"\",\"Field\",\"\",\"\",\"\",\"unicode-point\",\"1234567890abcdef\",\"1794800000000\"]";
        packet.id++;
        packet.decoded.payload.size=mvt::encode(point,packet.decoded.payload.bytes,sizeof(packet.decoded.payload.bytes));
        CHECK(packet.decoded.payload.size>0);
        parity.handleReceived(packet);
        CHECK(parity.waypoints.count("unicode-point")==1);
        point.comment="Plain legacy point";packet.id=0x123;
        packet.decoded.payload.size=mvt::encode(point,packet.decoded.payload.bytes,sizeof(packet.decoded.payload.bytes));
        parity.handleReceived(packet);
        CHECK(parity.waypoints.count("rx-b7418dc7-123")==1);
    }
    // Bulk clear crosses the binary decoder and preserves genuinely newer points.
    {
        MvtWssGateway cleared;cleared.authenticated=true;
        cleared.publishWaypoint(cJSON_Parse("{\"title\":\"old\",\"latitude\":43,\"longitude\":76,\"timestampSec\":1700000000}"));
        cleared.publishWaypoint(cJSON_Parse("{\"title\":\"new\",\"latitude\":44,\"longitude\":77,\"timestampSec\":1700000002}"));
        const auto bytes=binaryFixture("{\"type\":\"CMD_DELETE_WAYPOINT\",\"timestampSec\":1700000001}");
        cleared.handleIncomingCommand(reinterpret_cast<const uint8_t *>(bytes.data()),bytes.size());
        CHECK(!cleared.inputFault);
        CHECK(cleared.waypoints.size()==1);
        CHECK(cleared.waypoints.begin()->second.find("new")!=std::string::npos);
        CHECK(cleared.outgoing.size()==1);
    }
    // Queue count alone must not permit eight maximum-size RX frames or
    // thirty-two large offline events to occupy the entire internal heap.
    {
        MvtWssGateway bounded;
        frame(bounded,std::string(1800,' '));frame(bounded,std::string(1800,' '));
        frame(bounded,std::string(1800,' '));
        CHECK(bounded.inputFault&&bounded.incoming->values.size()==2);
        bounded.disconnectWs();CHECK(bounded.incoming->values.empty());
        for(int n=0;n<32;++n){auto *e=cJSON_CreateObject();cJSON_AddStringToObject(e,"text",std::string(2000,'x').c_str());bounded.publish(e);}
        size_t retained=0;for(const auto &e:bounded.outgoing)retained+=e.capacity()+1;
        CHECK(retained<=16384);
        for(int n=0;n<64;++n){auto *w=cJSON_CreateObject();cJSON_AddNumberToObject(w,"latitude",n);cJSON_AddStringToObject(w,"comment",std::string(300,'w').c_str());bounded.publishWaypoint(w);}
        size_t waypointBytes=0;for(const auto &w:bounded.waypoints)waypointBytes+=w.first.capacity()+w.second.capacity()+2+sizeof(w)+64;
        CHECK(waypointBytes<=8192);
    }
    // Packet fragments assemble before dispatch; control frames do not pollute JSON.
    // One persisted radio setting applies to portal and normal device packets.
    CHECK(g.effectiveHopLimit() == config.lora.hop_limit);
    auto *hopPacket = g.packet(0xaabbccdd); CHECK(hopPacket->hop_limit == 4); packetPool.release(hopPacket);
    command(g, "{\"type\":\"CMD_SET_WSS_HOP_LIMIT\",\"hopLimit\":2}");
    hopPacket = g.packet(0xaabbccdd); CHECK(hopPacket->hop_limit == 2 && hopPacket->hop_start == 2); packetPool.release(hopPacket);
    CHECK(config.lora.hop_limit == 2); CHECK(db.configSaves == 1);
    for (const char *invalid : {"0", "8", "1.5", "\"3\""}) {
        std::string update = "{\"type\":\"CMD_SET_WSS_HOP_LIMIT\",\"hopLimit\":" + std::string(invalid) + "}";
        command(g, update.c_str()); CHECK(config.lora.hop_limit == 2);
    }
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> hopInfo(g.gatewayInfo(), cJSON_Delete); CHECK(nget(hopInfo.get(), "hopLimit") == 2);
    CHECK(nget(hopInfo.get(), "radioHopLimit") == 2); CHECK(cJSON_IsTrue(cJSON_GetObjectItem(hopInfo.get(), "hopLimitControl")));
    command(g, "{\"type\":\"AUTH_GATEWAY_SUCCESS\",\"wssHopLimit\":5}"); CHECK(config.lora.hop_limit == 2);
    command(g, "{\"type\":\"AUTH_GATEWAY_SUCCESS\"}"); CHECK(g.effectiveHopLimit() == config.lora.hop_limit);
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(hopInfo.get(), "unifiedHopLimit")));
    command(g, "{\"type\":\"CMD_SET_WSS_HOP_LIMIT\",\"hopLimit\":2}"); CHECK(db.configSaves == 1);
    db.saveSucceeds = false;
    command(g, "{\"type\":\"CMD_SET_WSS_HOP_LIMIT\",\"hopLimit\":7}"); CHECK(config.lora.hop_limit == 2);
    db.saveSucceeds = true;
    config.lora.hop_limit = 6; // Meshtastic admin-side change, followed by reconnect.
    command(g, "{\"type\":\"AUTH_GATEWAY_SUCCESS\",\"wssHopLimit\":3}"); CHECK(g.effectiveHopLimit() == 6);
    hopPacket = g.packet(0xaabbccdd); CHECK(hopPacket->hop_limit == 6); packetPool.release(hopPacket);
    std::string padded = binaryFixture("{\"type\":\"CMD_TX_LORA_CHAT\",\"id\":99,\"text\":\"chunked\"}");
    const char *receivedBuffer = nullptr;
    count = radio.sent.size(); frame(g, padded, 5, &receivedBuffer); CHECK(radio.sent.size() == count);
    // Completed frames must transfer their buffer to the queue, not retain a
    // second payload-sized allocation while the consumer allocates JSON.
    CHECK(g.frame.capacity() < padded.size());
    CHECK(g.incoming->values.size() == 1);
    auto *queuedFrame = static_cast<MvtWssRxBuffer *>(g.incoming->values.front());
    CHECK(queuedFrame->data() == receivedBuffer);
    CHECK(queuedFrame->size()==padded.size()&&!memcmp(queuedFrame->data(),padded.data(),padded.size()));
    healthyTick(g); CHECK(radio.sent.size() == count + 1);
    esp_websocket_event_data_t d = {"ping", 4, 9, nullptr, nullptr, 4, 0}; g.receiveFrame(d); CHECK(!g.inputFault);
    d = {"bad", 3, 1, nullptr, nullptr, 3, 1}; g.receiveFrame(d); CHECK(g.inputFault);
    g.inputFault = false;
    frame(g, "{\"type\":\"ERROR\",\"code\":\"GATEWAY_REPLACED\"}");
    g.socketConnected = false; healthyTick(g); CHECK(g.authBlocked); CHECK(!g.socketConnected);
    CHECK(std::string(g.displayStatus()) == "TAKEN");
    command(g, "{\"type\":\"ERROR\",\"code\":\"INVALID_RELAY_KEY\"}"); CHECK(std::string(g.displayStatus()) == "BADKEY");
    command(g, "{\"type\":\"ERROR\",\"code\":\"ROOM_NOT_FOUND\"}"); CHECK(std::string(g.displayStatus()) == "NOROOM");
    moduleConfig.mqtt.enabled = false; CHECK(std::string(g.displayStatus()) == "OFF"); moduleConfig.mqtt.enabled = true;
    g.displayError = nullptr; g.authenticated = false; g.socketConnected = true;
    CHECK(std::string(g.displayStatus()) == "AUTH");
    g.authenticated = true; CHECK(std::string(g.displayStatus()) == "OK");
    g.socketConnected = false; CHECK(std::string(g.displayStatus()) == "RETRY");
    g.inputFault = true; CHECK(std::string(g.displayStatus()) == "FRAME"); g.inputFault = false;
    for (const char *status : {"BADKEY","NOROOM","TAKEN","BLOCK","BADURL","FAIL","FRAME","SETUP","SETKEY","WAIT","RETRY","AUTH","OK","OFF"})
        CHECK(mvtScreen::statusLine(status).size() <= 10);
    CHECK(mvtScreen::roomLine("ABC123", 0) == "R:ABC123");
    for (const std::string version : {"2.7.15", "2.7.15.0211", "2.7.15.0211.3", "2.7.15.0211.4", "2.7.15.0211.1234"}) {
        const auto lines = mvtScreen::firmwareLines(version);
        CHECK(lines.first.size() <= 10 && lines.second.size() <= 10);
        CHECK(lines.first + lines.second == version);
    }
    CHECK(mvtScreen::firmwareLines("2.7.15.0211.4").first == "2.7.15.");
    CHECK(mvtScreen::firmwareLines("2.7.15.0211.4").second == "0211.4");
    const std::string longRoom = "ROOM_1234567890";
    std::string visible;
    for (unsigned i=0;i<longRoom.size()+3;++i) {
        auto line = mvtScreen::roomLine(longRoom.c_str(), i*700);
        CHECK(line.size() == 10); visible += line.substr(2,1);
    }
    CHECK(visible == longRoom + "   ");
    for (uint32_t value : {0U,999U,1000U,99999U,100000U,1000000U,UINT32_MAX}) {
        CHECK(mvtScreen::count(value).size() <= 3);
        CHECK(("R:"+mvtScreen::count(value)+"T:"+mvtScreen::count(value)).size() <= 10);
    }
    struct Canvas {
        uint8_t pixels[64*32] = {};
        void setPixel(int x,int y) { if (!(x>=0 && x<64 && y>=0 && y<32)) { CHECK(false); } pixels[y*64+x]=255; }
    };
    Canvas splash;
    mvtScreen::logo(&splash,0,0);
    CHECK(mvtScreen::networkName("ShortSSID",0)=="ShortSSID");
    CHECK(mvtScreen::networkName("Galaxy S21 Ultra 5G",0)=="Galaxy S21");
    CHECK(mvtScreen::networkName("Galaxy S21 Ultra 5G",700)=="alaxy S21 ");
    for (const char *preset : {"LONG_FAST", "LONG_SLOW", "VERY_LONG_SLOW", "MEDIUM_SLOW", "MEDIUM_FAST", "SHORT_SLOW", "SHORT_FAST", "LONG_MODERATE", "SHORT_TURBO", "CUSTOM"})
        CHECK(mvtScreen::presetLine(preset).size() <= 10);
    CHECK(mvtScreen::frequencyLine(439.225) == "439.225MHZ");
    CHECK(mvtScreen::frequencyLine(2400.123) == "2400.12MHZ");
    CHECK(mvtScreen::frequencyLine(0) == "FREQ:--");
    CHECK(g.effectiveHopLimit() == config.lora.hop_limit);
    CHECK(mvtScreen::memoryLine("FREE", 168*1024) == "FREE:168K");
    CHECK(mvtScreen::memoryLine("MIN", 112*1024+1023) == "MIN:112K");
    CHECK(mvtScreen::memoryLine("BLOCK", 0) == "BLOCK:0K");
    CHECK(mvtScreen::memoryLine("BLOCK", 512*1024).size() <= 10);
    CHECK(!mvtScreen::alternatePhase(4));
    CHECK(mvtScreen::alternatePhase(5));
    CHECK(mvtScreen::alternatePhase(9));
    CHECK(!mvtScreen::alternatePhase(10));
    CHECK(mvtScreen::voltageLine(3929) == "VLT:3.92V");
    CHECK(mvtScreen::voltageLine(-1) == "VLT:--");
    CHECK(mvtScreen::voltageLine(0) == "VLT:--");
    CHECK(mvtScreen::uptimeLine(0) == "00:00");
    CHECK(mvtScreen::uptimeLine(86399) == "23:59");
    CHECK(mvtScreen::uptimeLine(184440) == "2D 03:14");
    CHECK(mvtScreen::uptimeLine(4294967) == "49D 17:02");
    if (argc > 3) {
        Canvas memoryCanvas;
        mvtScreen::row(&memoryCanvas,0,1,mvtScreen::memoryLine("FREE",168*1024));
        mvtScreen::row(&memoryCanvas,0,11,mvtScreen::memoryLine("MIN",112*1024));
        mvtScreen::row(&memoryCanvas,0,21,mvtScreen::memoryLine("BLOCK",96*1024));
        std::ofstream memoryImage(std::string(argv[3])+"/screen-memory.pgm",std::ios::binary);
        memoryImage << "P5\n64 32\n255\n"; memoryImage.write(reinterpret_cast<char *>(memoryCanvas.pixels),sizeof(memoryCanvas.pixels));
        Canvas radioCanvas;
        mvtScreen::row(&radioCanvas,0,1,mvtScreen::presetLine("LONG_FAST"));
        mvtScreen::row(&radioCanvas,0,11,mvtScreen::frequencyLine(439.225));
        mvtScreen::row(&radioCanvas,0,21,"HOPS:3");
        std::ofstream radioImage(std::string(argv[3])+"/screen-radio.pgm",std::ios::binary);
        radioImage << "P5\n64 32\n255\n"; radioImage.write(reinterpret_cast<char *>(radioCanvas.pixels),sizeof(radioCanvas.pixels));
        const char *names[] = {"online", "badkey", "stats", "long-room"};
        const char *lines[][3] = {{"R:ABC123","WIFI:OK","WSS:OK"},{"R:ABC123","WIFI:OK","WSS:BADKEY"},
                                  {"BAT:85%","N:12","R:123T:456"},{"R:ROOM_123","WIFI:OFF","WSS:WAIT"}};
        for (unsigned i=0;i<4;++i) {
            Canvas canvas;
            for(int row=0;row<3;++row) mvtScreen::row(&canvas,0,1+row*10,lines[i][row]);
            std::ofstream image(std::string(argv[3])+"/screen-"+names[i]+".pgm",std::ios::binary);
            image << "P5\n64 32\n255\n"; image.write(reinterpret_cast<char *>(canvas.pixels),sizeof(canvas.pixels));
        }
        for (unsigned i=0;i<2;++i) {
            Canvas canvas;
            if (i==0) {
                mvtScreen::row(&canvas,0,1,mvtScreen::networkName("Galaxy S21 Ultra 5G",0));
                mvtScreen::row(&canvas,0,11,"IP:192.168");
                mvtScreen::row(&canvas,0,21,"   .1.100");
            } else {
                mvtScreen::clockLogo(&canvas,2,1);
                mvtScreen::row(&canvas,32,5,"20:35");
                mvtScreen::row(&canvas,0,23,"13.10.2026");
            }
            std::ofstream image(std::string(argv[3])+(i==0?"/screen-network.pgm":"/screen-clock.pgm"),std::ios::binary);
            image << "P5\n64 32\n255\n"; image.write(reinterpret_cast<char *>(canvas.pixels),sizeof(canvas.pixels));
        }
    }
    // Adaptive per-target windows and a shared radio dispatch slot.
    {
        auto previous=config.lora;
        meshtastic_NodeInfoLite near={};near.num=0x99887766;near.has_hops_away=true;near.hops_away=0;
        near.has_user=true;strcpy(near.user.long_name,"Near");db.nodes.push_back(near);
        config.lora.use_preset=true;config.lora.modem_preset=meshtastic_Config_LoRaConfig_ModemPreset_LONG_FAST;
        MvtWssGateway adaptive;adaptive.authenticated=true;adaptive.socketConnected=true;adaptive.authSent=true;
        adaptive.transport.client=esp_websocket_client_init(nullptr);adaptive.serverTimeMs=1700000000000ULL;adaptive.serverTimeTick=testMillis;
        adaptive.configuredRoom=moduleConfig.mqtt.username;adaptive.configuredKey=moduleConfig.mqtt.password;adaptive.configuredAddress=moduleConfig.mqtt.address;
        CHECK(adaptive.diagnosticStep(near.num)==3000);
        CHECK(adaptive.diagnosticTimeout(near.num,2)==123000);
        CHECK(adaptive.diagnosticTimeout(near.num,1)==120000);
        CHECK(adaptive.diagnosticTimeout(near.num,1,true)==120000);
        CHECK(adaptive.diagnosticReply(near.num)==120000);
        db.nodes.back().hops_away=7;CHECK(adaptive.diagnosticReply(near.num)==120000);
        CHECK(adaptive.diagnosticStep(near.num)==5700);
        db.nodes.back().hops_away=0;
        db.nodes.back().hops_away=4;CHECK(adaptive.diagnosticStep(near.num)==3900);
        config.lora.modem_preset=meshtastic_Config_LoRaConfig_ModemPreset_VERY_LONG_SLOW;
        CHECK(adaptive.diagnosticStep(near.num)==23500);CHECK(adaptive.diagnosticTimeout(near.num,3)==647000);
        db.nodes.back().hops_away=7;CHECK(adaptive.diagnosticReply(near.num)==600000);CHECK(adaptive.diagnosticStep(near.num)==25000);
        db.nodes.back().hops_away=4;
        config.lora=previous;db.nodes.back().hops_away=0;
        auto start=testMillis;auto before=radio.sent.size();
        adaptive.handleIncomingDocument(cJSON_Parse("{\"type\":\"CMD_POLL_ENV\",\"targetNodeId\":2575857510}"));
        CHECK(radio.sent.size()==before+1);CHECK(adaptive.pending.front().timeout==120000);
        adaptive.handleIncomingDocument(cJSON_Parse("{\"type\":\"CMD_PING_NODE\",\"targetNodeId\":2864434397}"));
        CHECK(radio.sent.size()==before+1);CHECK(adaptive.polls.front().sent==0);
        auto state=lastEvent(adaptive,"RADIO_COMMAND_STATE");CHECK(std::string(sget(state.get(),"state"))=="queued");
        testMillis=start+2999;healthyTick(adaptive);CHECK(radio.sent.size()==before+1);
        testMillis=start+3000;healthyTick(adaptive);CHECK(radio.sent.size()==before+2);CHECK(adaptive.polls.front().sent==1);
        testMillis=start+120001;healthyTick(adaptive);CHECK(adaptive.pending.empty());CHECK(!adaptive.polls.empty());
        auto timeout=lastEvent(adaptive,"POLL_ENV_RESULT");CHECK(cJSON_IsFalse(cJSON_GetObjectItem(timeout.get(),"success")));
        auto &ping=adaptive.polls.front();ping.replies=1;adaptive.sendDiagnosticStates();
        state=lastEvent(adaptive,"RADIO_COMMAND_STATE");CHECK(std::string(sget(state.get(),"state"))=="partial");CHECK(cJSON_IsFalse(cJSON_GetObjectItem(state.get(),"blocking")));
        config.lora=previous;
    }
    // AIR SENSOR: two typed requests; only fresh, addressed sensor packets count.
    {
        MvtWssGateway airG;airG.authenticated=true;airG.socketConnected=true;airG.authSent=true;
        airG.transport.client=esp_websocket_client_init(nullptr);airG.serverTimeMs=1700000000000ULL;airG.serverTimeTick=testMillis;
        airG.configuredRoom=moduleConfig.mqtt.username;airG.configuredKey=moduleConfig.mqtt.password;airG.configuredAddress=moduleConfig.mqtt.address;
        command(airG,"{\"type\":\"CMD_POLL_AIR\",\"targetNodeId\":2864434397}");
        CHECK(airG.airPolls.size()==1);CHECK(airG.airPolls.front().sent==1);
        auto requestPacket=radio.sent.back();
        testMillis+=1000;
        command(airG,"{\"type\":\"CMD_POLL_AIR\",\"targetNodeId\":2864434397}");
        auto busy=lastEvent(airG,"COMMAND_THROTTLED");CHECK(nget(busy.get(),"remainingSec")>0&&nget(busy.get(),"remainingSec")<45);auto firstWait=nget(busy.get(),"remainingSec");
        testMillis+=1000;
        command(airG,"{\"type\":\"CMD_POLL_ENV\",\"targetNodeId\":2864434397}");
        busy=lastEvent(airG,"COMMAND_THROTTLED");CHECK(nget(busy.get(),"remainingSec")>0&&nget(busy.get(),"remainingSec")<firstWait);
        auto envId=airG.airPolls.front().ids[0];
        meshtastic_Telemetry q=meshtastic_Telemetry_init_default;
        pb_istream_t requestStream=pb_istream_from_buffer(requestPacket.decoded.payload.bytes,requestPacket.decoded.payload.size);
        CHECK(pb_decode(&requestStream,&meshtastic_Telemetry_msg,&q));
        CHECK(q.which_variant==meshtastic_Telemetry_environment_metrics_tag);
        q=meshtastic_Telemetry_init_default;q.which_variant=meshtastic_Telemetry_environment_metrics_tag;
        q.variant.environment_metrics.has_iaq=true;q.variant.environment_metrics.iaq=0;
        q.variant.environment_metrics.has_gas_resistance=true;q.variant.environment_metrics.gas_resistance=125.5;
        auto reply=incoming(0xaabbccdd,envId+1,meshtastic_PortNum_TELEMETRY_APP);
        reply.decoded.payload.size=pb_encode_to_bytes(reply.decoded.payload.bytes,sizeof(reply.decoded.payload.bytes),&meshtastic_Telemetry_msg,&q);
        airG.handleReceived(reply);CHECK(airG.airPolls.front().values.empty());
        reply.decoded.request_id=envId;reply.id=radio.nextId++;airG.handleReceived(reply);
        CHECK(airG.airPolls.front().values.at("iaq")==0);CHECK(airG.airPolls.front().values.at("gasResistance")==125.5);
        testMillis+=airG.airPolls.front().spacing;airG.advanceAirPolls();CHECK(airG.airPolls.front().sent==2);
        requestPacket=radio.sent.back();q=meshtastic_Telemetry_init_default;
        requestStream=pb_istream_from_buffer(requestPacket.decoded.payload.bytes,requestPacket.decoded.payload.size);
        CHECK(pb_decode(&requestStream,&meshtastic_Telemetry_msg,&q));
        CHECK(q.which_variant==meshtastic_Telemetry_air_quality_metrics_tag);
        q.variant.air_quality_metrics.has_pm25_standard=true;q.variant.air_quality_metrics.pm25_standard=0;
        q.variant.air_quality_metrics.has_co2=true;q.variant.air_quality_metrics.co2=720;
        reply=incoming(0xaabbccdd,airG.airPolls.front().ids[1],meshtastic_PortNum_TELEMETRY_APP);
        reply.decoded.payload.size=pb_encode_to_bytes(reply.decoded.payload.bytes,sizeof(reply.decoded.payload.bytes),&meshtastic_Telemetry_msg,&q);
        airG.handleReceived(reply);CHECK(airG.airPolls.empty());
        auto airResult=lastEvent(airG,"AIR_SENSOR_RESULT");CHECK(cJSON_IsTrue(cJSON_GetObjectItem(airResult.get(),"success")));
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(airResult.get(),"final")));CHECK(nget(airResult.get(),"pm25")==0&&nget(airResult.get(),"co2")==720);
        command(airG,"{\"type\":\"CMD_POLL_AIR\",\"targetNodeId\":2864434397}");
        CHECK(airG.airPolls.front().requestCount()==1);
        testMillis+=airG.airPolls.front().spacing;airG.advanceAirPolls();
        CHECK(airG.airPolls.front().ids[0]==0);
        requestPacket=radio.sent.back();
        requestStream=pb_istream_from_buffer(requestPacket.decoded.payload.bytes,requestPacket.decoded.payload.size);
        q=meshtastic_Telemetry_init_default;
        CHECK(pb_decode(&requestStream,&meshtastic_Telemetry_msg,&q));
        CHECK(q.which_variant==meshtastic_Telemetry_air_quality_metrics_tag);
        CHECK(airG.airPolls.front().values.empty());
        testMillis+=airG.airPolls.front().timeout+1;airG.advanceAirPolls();CHECK(airG.airPolls.empty());
        airResult=lastEvent(airG,"AIR_SENSOR_RESULT");CHECK(cJSON_IsFalse(cJSON_GetObjectItem(airResult.get(),"success")));
        command(airG,"{\"type\":\"CMD_POLL_AIR\",\"targetNodeId\":2864434397}");
        auto &bme=airG.airPolls.front();bme.values["gasResistance"]=125.5;bme.environmentReceived=true;bme.completed=1;
        testMillis+=bme.spacing;airG.advanceAirPolls();
        auto nack=incoming(0xaabbccdd,bme.ids[1],meshtastic_PortNum_ROUTING_APP);
        meshtastic_Routing noSensor=meshtastic_Routing_init_default;noSensor.which_variant=meshtastic_Routing_error_reason_tag;noSensor.error_reason=meshtastic_Routing_Error_NO_RESPONSE;
        nack.decoded.payload.size=pb_encode_to_bytes(nack.decoded.payload.bytes,sizeof(nack.decoded.payload.bytes),&meshtastic_Routing_msg,&noSensor);
        airG.handleReceived(nack);CHECK(airG.airPolls.empty());
        auto partial=lastEvent(airG,"AIR_SENSOR_RESULT");CHECK(cJSON_IsTrue(cJSON_GetObjectItem(partial.get(),"success")));CHECK(cJSON_IsTrue(cJSON_GetObjectItem(partial.get(),"final")));CHECK(cJSON_IsFalse(cJSON_GetObjectItem(partial.get(),"airReceived")));
        MvtWssGateway::Poll completed;completed.command={42,0xaabbccdd,testMillis,"ping","!aabbccdd",false};
        completed.count=2;completed.sent=2;completed.replies=1;airG.polls.push_back(completed);
        command(airG,"{\"type\":\"CMD_POLL_ENV\",\"targetNodeId\":2864434397}");
        CHECK(airG.polls.empty());CHECK(!airG.pending.empty()&&airG.pending.back().kind=="env");

    }
    // Repeated server restarts retire each old client, preserve settings and
    // reconnect without reboot. These calls intentionally do not synthesize ACKs.
    {
        MvtWssGateway reconnect;
        reconnect.configuredRoom=moduleConfig.mqtt.username;
        reconnect.configuredKey=moduleConfig.mqtt.password;
        reconnect.configuredAddress=moduleConfig.mqtt.address;
        testMillis+=20000;reconnect.runOnce();CHECK(reconnect.transport.client!=nullptr);
        auto created=testWsCreated;
        testMillis+=16000;reconnect.runOnce();CHECK(testWsCreated==created&&reconnect.transport.client!=nullptr);
        testMillis+=14000;reconnect.runOnce();CHECK(reconnect.transport.client==nullptr);
        for(int cycle=0;cycle<50;++cycle){
            testMillis+=15001;reconnect.runOnce();CHECK(reconnect.transport.client!=nullptr);
            MvtWssGateway::handleWsEvent(&reconnect,nullptr,WEBSOCKET_EVENT_CONNECTED,nullptr);
            reconnect.runOnce();CHECK(reconnect.authSent);
            reconnect.handleIncomingDocument(cJSON_Parse("{\"type\":\"AUTH_GATEWAY_SUCCESS\"}"));CHECK(reconnect.authenticated);
            reconnect.frame.reserve(8192);
            auto destroyed=testWsDestroyed;
            MvtWssGateway::handleWsEvent(&reconnect,nullptr,cycle%2?WEBSOCKET_EVENT_CLOSED:WEBSOCKET_EVENT_DISCONNECTED,nullptr);
            reconnect.runOnce();CHECK(reconnect.transport.client==nullptr);CHECK(testWsDestroyed==destroyed+1);
            CHECK(!reconnect.authenticated&&reconnect.frame.empty());
            CHECK(reconnect.frame.capacity()<8192);
            created=testWsCreated;testMillis+=14999;reconnect.runOnce();CHECK(testWsCreated==created);
        }
        testMillis+=15001;reconnect.runOnce();
        MvtWssGateway::handleWsEvent(&reconnect,nullptr,WEBSOCKET_EVENT_CONNECTED,nullptr);
        reconnect.runOnce();reconnect.handleIncomingDocument(cJSON_Parse("{\"type\":\"AUTH_GATEWAY_SUCCESS\"}"));
        testMillis+=74000;reconnect.handleIncomingDocument(cJSON_Parse("{\"type\":\"GATEWAY_HEARTBEAT_ACK\",\"timestamp\":1700000000000}"));
        reconnect.runOnce();CHECK(reconnect.transport.client!=nullptr);
        testMillis+=75000;reconnect.runOnce();CHECK(reconnect.transport.client==nullptr);CHECK(!reconnect.authenticated);
        testMillis+=15001;reconnect.runOnce();CHECK(reconnect.transport.client!=nullptr);
    }
    // Receiving a valid bounded frame must not throw on allocation failure.
    {
        MvtWssGateway failedRx;
        const std::string payload(4096, ' ');
        bool escaped=false;
        rejectCppAllocation=true;
        try { frame(failedRx,payload,111); } catch(const std::bad_alloc &) { escaped=true; }
        rejectCppAllocation=false;
        CHECK(!escaped);
        CHECK(failedRx.inputFault&&failedRx.incoming->values.empty());
        CHECK(failedRx.incomingBytes.load()==0);
        failedRx.disconnectWs();
    }
    // A latched frame fault with an already idle receiver must be retired.
    {
        MvtWssGateway fault;
        fault.configuredRoom=moduleConfig.mqtt.username;
        fault.configuredKey=moduleConfig.mqtt.password;
        fault.configuredAddress=moduleConfig.mqtt.address;
        fault.inputFault=true;
        fault.runOnce();
        CHECK(!fault.inputFault);
        auto created=testWsCreated;
        testMillis+=14999;fault.runOnce();CHECK(testWsCreated==created);
        testMillis+=15001;
        fault.runOnce();
        CHECK(fault.transport.active());
    }
    // Malformed input and queue overflow must recover with or without a close
    // callback, preserving the reconnect delay and releasing queued frames.
    for (int mode=0;mode<4;++mode) {
        MvtWssGateway fault;
        fault.configuredRoom=moduleConfig.mqtt.username;
        fault.configuredKey=moduleConfig.mqtt.password;
        fault.configuredAddress=moduleConfig.mqtt.address;
        testMillis+=15001;fault.runOnce();CHECK(fault.transport.active());
        MvtWssGateway::handleWsEvent(&fault,nullptr,WEBSOCKET_EVENT_CONNECTED,nullptr);
        esp_websocket_event_data_t bad={"bad",3,1,nullptr,nullptr,3,1};
        if(mode<2) fault.receiveFrame(bad);
        else {
            esp_websocket_event_data_t full={"{}",2,1,nullptr,nullptr,2,0};
            for(int i=0;i<9;++i) fault.receiveFrame(full);
        }
        CHECK(fault.inputFault);
        if(mode%2) MvtWssGateway::handleWsEvent(&fault,nullptr,WEBSOCKET_EVENT_DISCONNECTED,nullptr);
        fault.runOnce();CHECK(!fault.transport.active());CHECK(!fault.inputFault);
        CHECK(fault.frame.empty());
        auto created=testWsCreated;
        testMillis+=14999;fault.runOnce();CHECK(testWsCreated==created);
        testMillis+=2;fault.runOnce();CHECK(fault.transport.active());
    }
#if MVT_WSS_STRESS_TEST
    // Exercise the actual USB-controlled gateway actions, without touching
    // persistent configuration or allowing disruption during an OTA worker.
    {
        MvtWssGateway stress;
        const auto address=std::string(moduleConfig.mqtt.address);
        for(unsigned command: {3u,4u,5u}) {
            stress.authenticated=true;stress.socketConnected=true;WiFi.state=3;
            mvtStressMailbox=command;stress.stressTick();
            CHECK(stress.stressWifiHeld&&!WiFi.autoReconnect&&WiFi.state!=3);
            const auto cycle=stress.stressCycle;
            mvtStressMailbox=2;stress.stressTick();CHECK(stress.stressCycle==cycle);
            testMillis+=mvtStressDuration(command)-1;stress.stressTick();CHECK(stress.stressWifiHeld);
            testMillis+=1;stress.stressTick();CHECK(!stress.stressWifiHeld&&WiFi.autoReconnect&&mvtStressWifiUntil==0);
        }
        stress.authenticated=true;stress.socketConnected=true;WiFi.state=3;
        mvtStressMailbox=7;stress.stressTick();CHECK(stress.stressBadTargetUntil!=0);
        testMillis+=60000;stress.stressTick();CHECK(stress.stressBadTargetUntil==0);
        stress.authenticated=true;stress.socketConnected=true;
        mvtStressMailbox=5;stress.stressTick();CHECK(stress.stressWifiHeld);
        mvtStressMailbox=6;stress.stressTick();CHECK(!stress.stressWifiHeld&&WiFi.autoReconnect);
        const auto cycle=stress.stressCycle;
        testOtaWorkerRunning=true;mvtStressMailbox=2;stress.stressTick();CHECK(stress.stressCycle==cycle);testOtaWorkerRunning=false;
        testOtaActive=true;mvtStressMailbox=2;stress.stressTick();CHECK(stress.stressCycle==cycle);testOtaActive=false;
        stress.authenticated=false;mvtStressMailbox=2;stress.stressTick();CHECK(stress.stressCycle==cycle);
        stress.authenticated=true;stress.socketConnected=true;
        mvtStressMailbox=8;stress.stressTick();CHECK(stress.inputFault);stress.inputFault=false;
        mvtStressMailbox=9;stress.stressTick();CHECK(stress.snapshotPending);
        testOtaWorkerRunning=true;mvtStressMailbox=11;stress.stressTick();CHECK(!stress.stressRadioPending);testOtaWorkerRunning=false;
        testOtaActive=true;mvtStressMailbox=11;stress.stressTick();CHECK(!stress.stressRadioPending);testOtaActive=false;
        stress.authenticated=false;stress.socketConnected=false;
        mvtStressMailbox=11;stress.stressTick();CHECK(stress.stressRadioPending&&!mvtStressRadioReset);
        testOtaWorkerRunning=true;stress.stressTick();CHECK(stress.stressRadioPending&&!mvtStressRadioReset);testOtaWorkerRunning=false;
        stress.stressTick();CHECK(!stress.stressRadioPending&&mvtStressRadioReset);mvtStressRadioReset=false;
        testOtaWorkerRunning=true;mvtStressMailbox=12;stress.stressTick();CHECK(mvtStressTxLimit==0&&!stress.stressRadioPending);testOtaWorkerRunning=false;
        mvtStressMailbox=12;stress.stressTick();CHECK(mvtStressTxLimit==4&&stress.stressRadioPending);
        stress.stressTick();CHECK(mvtStressRadioReset);mvtStressRadioReset=false;
        mvtStressMailbox=13;stress.stressTick();CHECK(mvtStressTxLimit==0&&stress.stressRadioPending);
        stress.stressTick();CHECK(mvtStressRadioReset);mvtStressRadioReset=false;
        mvtStressMailbox=12;stress.stressTick();mvtStressMailbox=6;stress.stressTick();CHECK(mvtStressTxLimit==0&&stress.stressRadioPending);
        stress.stressTick();CHECK(mvtStressRadioReset);mvtStressRadioReset=false;
        testOtaActive=true;mvtStressMailbox=14;stress.stressTick();CHECK(mvtStressTxLimit==0&&!stress.stressRadioPending);testOtaActive=false;
        mvtStressMailbox=14;stress.stressTick();CHECK(mvtStressTxLimit==8&&stress.stressRadioPending);
        stress.stressTick();mvtStressRadioReset=false;
        mvtStressMailbox=6;stress.stressTick();CHECK(mvtStressTxLimit==0&&stress.stressRadioPending);
        stress.stressTick();mvtStressRadioReset=false;
        // Recovery controls work while disconnected, but never during OTA.
        stress.authenticated=false;stress.socketConnected=false;
        testOtaActive=true;mvtStressMailbox=16;stress.stressTick();CHECK(!stress.stressRejoinPending);testOtaActive=false;
        testOtaWorkerRunning=true;mvtStressMailbox=16;stress.stressTick();CHECK(!stress.stressRejoinPending);testOtaWorkerRunning=false;
        mvtStressMailbox=16;stress.stressTick();CHECK(stress.stressRejoinPending&&!mvtStressRadioReset);
        stress.stressTick();CHECK(!stress.stressRejoinPending&&!mvtStressRadioReset);
        mvtStressMailbox=15;stress.stressTick();CHECK(!stress.stressRejoinPending&&!mvtStressRadioReset&&!stress.authenticated);
        testHeapIntegrity=false;mvtStressMailbox=1;stress.stressTick();CHECK(stress.stressHalted);
        testHeapIntegrity=true;const auto haltedCycle=stress.stressCycle;
        mvtStressMailbox=2;stress.stressTick();CHECK(stress.stressCycle==haltedCycle);
        mvtStressMailbox=11;stress.stressTick();CHECK(!stress.stressRadioPending&&!mvtStressRadioReset);
        CHECK(std::string(moduleConfig.mqtt.address)==address);WiFi.state=3;
    }
#endif
    // Reproduce connected WiFi + repeated DNS/TCP failures: socket retries
    // alone never request a WiFi rejoin on the old implementation.
    {
        MvtWssGateway recovery;
        recovery.configuredRoom=moduleConfig.mqtt.username;
        recovery.configuredKey=moduleConfig.mqtt.password;
        recovery.configuredAddress=moduleConfig.mqtt.address;
        recovery.retryDelayMs=3600000;
        recovery.lastConnectAttemptMs=testMillis;
        testOtaActive=true;
        const auto before=testWifiRecoveryRequests;
        for(unsigned n=1;n<=3;++n){
            testDiagnostic={};testDiagnostic.sequence=n;testDiagnostic.uptimeMs=testMillis;
            strcpy(testDiagnostic.stage,"connect");testDiagnostic.tlsError=n==1?0x8001:0x8006;
            recovery.runOnce();CHECK(testWifiRecoveryRequests==before);
            if(n<3)testMillis+=60000;
        }
        // Receiver task allocation failed after the established DNS/TCP
        // outage. This must neither erase that evidence nor bypass OTA guards.
        testDiagnostic.sequence=4;testDiagnostic.tlsError=0;
        strcpy(testDiagnostic.stage,"client_start");
        recovery.runOnce();CHECK(testWifiRecoveryRequests==before);
        testOtaActive=false;
        testOtaWorkerRunning=true;
        recovery.runOnce();CHECK(testWifiRecoveryRequests==before);
        testOtaWorkerRunning=false;
        recovery.connectWs();
        recovery.runOnce();CHECK(testWifiRecoveryRequests==before);
        recovery.disconnectWs();
        recovery.runOnce();CHECK(testWifiRecoveryRequests==before+1);
        strcpy(testDiagnostic.stage,"connect");testDiagnostic.tlsError=0x8001;
        for(unsigned n=5;n<21;++n){
            testMillis+=60000;testDiagnostic.sequence=n;testDiagnostic.uptimeMs=testMillis;
            recovery.runOnce();CHECK(testWifiRecoveryRequests==before+(n<14?1:2));
        }
        CHECK(std::string(recovery.configuredKey)==moduleConfig.mqtt.password);
        testDiagnostic={};
    }
    // Replay the gateway-visible result of TLS setup allocation failure:
    // DISCONNECTED before CONNECTED/AUTH. This is fault injection, not an
    // emulation of mbedTLS or the ESP32 internal heap. Keep the same instance
    // through nine captured failures and a longer one-hour failure window.
    for (int failures : {9, 240}) {
        const auto roomBefore=std::string(moduleConfig.mqtt.username);
        const auto keyBefore=std::string(moduleConfig.mqtt.password);
        const auto createdBefore=testWsCreated, destroyedBefore=testWsDestroyed;
        {
            MvtWssGateway retry;
            retry.configuredRoom=roomBefore;
            retry.configuredKey=keyBefore;
            retry.configuredAddress=moduleConfig.mqtt.address;
            retry.outgoing.push_back("{\"type\":\"NODE_REMOVE\"}");
            const auto sentBefore=testSent.size();
            for (int attempt=0;attempt<failures;++attempt) {
                testMillis+=attempt==0?15001:1;retry.runOnce();
                CHECK(retry.transport.client&&retry.connecting&&!retry.authSent);
                // The TLS worker fails before a WebSocket connection exists.
                testMillis+=200;
                MvtWssGateway::handleWsEvent(&retry,nullptr,WEBSOCKET_EVENT_DISCONNECTED,nullptr);
                retry.runOnce();
                CHECK(!retry.transport.client&&!retry.connecting&&!retry.authenticated);
                CHECK(testWsCreated-createdBefore==attempt+1);
                CHECK(testWsDestroyed-destroyedBefore==attempt+1);
                CHECK(WiFi.status()==WL_CONNECTED);
                CHECK(std::string(retry.displayStatus())=="RETRY");
                CHECK(retry.outgoing.size()==1&&testSent.size()==sentBefore);
                for(int idle=0;idle<15;++idle){testMillis+=1000;retry.runOnce();}
                CHECK(testWsCreated-createdBefore==attempt+1); // no rapid retry loop
            }
            // Allocation succeeds later: authenticate on the same gateway
            // instance and deliver the buffered event without reset/reconfigure.
            testMillis+=1;retry.runOnce();CHECK(retry.transport.client!=nullptr);
            MvtWssGateway::handleWsEvent(&retry,nullptr,WEBSOCKET_EVENT_CONNECTED,nullptr);
            retry.runOnce();CHECK(retry.authSent&&!retry.authenticated);
            CHECK(std::string(sget(parse(testSent.back()).get(),"type"))=="AUTH_GATEWAY");
            retry.handleIncomingDocument(cJSON_Parse("{\"type\":\"AUTH_GATEWAY_SUCCESS\"}"));
            retry.handleIncomingDocument(cJSON_Parse("{\"type\":\"GATEWAY_HEARTBEAT_ACK\",\"timestamp\":1700000000000}"));
            flush(retry);
            CHECK(retry.authenticated&&retry.outgoing.empty());
            CHECK(std::string(retry.displayStatus())=="OK");
            unsigned delivered=0;
            for(size_t i=sentBefore;i<testSent.size();++i)
                if(std::string(sget(parse(testSent[i]).get(),"type"))=="NODE_REMOVE")++delivered;
            CHECK(delivered==1);
            CHECK(roomBefore==moduleConfig.mqtt.username&&keyBefore==moduleConfig.mqtt.password);
            // Synthetic event is local to this fault-injection test, not part
            // of the real protocol transcript checked by the portal tests.
            testSent.erase(testSent.begin()+sentBefore,testSent.end());
        }
        CHECK(testWsCreated-createdBefore==testWsDestroyed-destroyedBefore);
    }
    // Allocation can also fail before the worker starts; both paths must
    // remain retryable and destroy only successfully created clients.
    {
        MvtWssGateway retry;
        retry.configuredRoom=moduleConfig.mqtt.username;
        retry.configuredKey=moduleConfig.mqtt.password;
        retry.configuredAddress=moduleConfig.mqtt.address;
        auto created=testWsCreated,destroyed=testWsDestroyed;
        testWsInitFailure=true;testMillis+=15001;retry.runOnce();
        CHECK(!retry.transport.client&&testWsCreated==created&&testWsDestroyed==destroyed);
        testWsInitFailure=false;testWsStartFailure=true;
        testMillis+=15001;retry.runOnce();
        CHECK(!retry.transport.client&&testWsCreated==created+1&&testWsDestroyed==destroyed+1);
        testWsStartFailure=false;testMillis+=15001;retry.runOnce();
        CHECK(retry.transport.client&&retry.connecting);
    }
    // Temporary admission failures recover on the same instance; permanent
    // credential/policy failures never enter a retry storm.
    for (const char *code : {"ROOM_LIMIT_REACHED", "ROOM_LOAD_UNAVAILABLE", "RATE_LIMITED", "UNKNOWN_TEMPORARY"}) {
        MvtWssGateway retry;
        retry.configuredRoom=moduleConfig.mqtt.username;retry.configuredKey=moduleConfig.mqtt.password;
        retry.configuredAddress=moduleConfig.mqtt.address;
        testMillis+=20000;retry.runOnce();CHECK(retry.transport.active());
        MvtWssGateway::handleWsEvent(&retry,nullptr,WEBSOCKET_EVENT_CONNECTED,nullptr);
        retry.runOnce();CHECK(retry.authSent);
        std::string message=std::string("{\"type\":\"ERROR\",\"code\":\"")+code+"\"}";
        retry.handleIncomingDocument(cJSON_Parse(message.c_str()));CHECK(!retry.authBlocked&&!retry.authenticated);
        auto created=testWsCreated;testMillis+=retry.retryDelayMs;retry.runOnce();CHECK(testWsCreated==created);
        testMillis+=1;retry.runOnce();CHECK(testWsCreated==created+1);
        MvtWssGateway::handleWsEvent(&retry,nullptr,WEBSOCKET_EVENT_CONNECTED,nullptr);retry.runOnce();
        retry.handleIncomingDocument(cJSON_Parse("{\"type\":\"AUTH_GATEWAY_SUCCESS\"}"));CHECK(retry.authenticated);
        CHECK(retry.retryDelayMs==15000);
    }
    for (const char *code : {"INVALID_RELAY_KEY", "ROOM_NOT_FOUND", "GATEWAY_REPLACED", "ADMIN_RESTRICTED"}) {
        MvtWssGateway blocked;blocked.configuredRoom=moduleConfig.mqtt.username;blocked.configuredKey=moduleConfig.mqtt.password;
        blocked.configuredAddress=moduleConfig.mqtt.address;
        std::string message=std::string("{\"type\":\"ERROR\",\"code\":\"")+code+"\"}";
        blocked.handleIncomingDocument(cJSON_Parse(message.c_str()));auto created=testWsCreated;
        testMillis+=3600000;blocked.runOnce();CHECK(blocked.authBlocked&&testWsCreated==created);
    }
    {
        MvtWssGateway secure; healthyTick(secure); secure.socketConnected = true; healthyTick(secure);
        secure.authenticated = true;
        command(secure, "{\"type\":\"GATEWAY_HEARTBEAT_ACK\",\"timestamp\":1791892800000}");
        const auto before = radio.sent.size();
        command(secure, "{\"type\":\"CMD_TX_LORA_CHAT\",\"id\":9101,\"recipientId\":1431655765,\"text\":\"must not downgrade\"}");
        for (size_t i=before;i<radio.sent.size();++i) CHECK(radio.sent[i].decoded.portnum != meshtastic_PortNum_PRIVATE_APP);
        auto failure = lastEvent(secure, "CHAT_STATUS_UPDATE");
        CHECK(std::string(sget(failure.get(), "errorCode")) == "PKI_KEY_UNAVAILABLE");
        secure.pkiConflicts.insert(0xaabbccdd);
        command(secure, "{\"type\":\"CMD_TX_LORA_CHAT\",\"id\":9102,\"recipientId\":2864434397,\"text\":\"changed key\"}");
        failure = lastEvent(secure, "CHAT_STATUS_UPDATE");
        CHECK(std::string(sget(failure.get(), "errorCode")) == "PKI_KEY_CHANGED");
        meshtastic_SharedContact contact = meshtastic_SharedContact_init_default;
        contact.node_num=0xaabbccdd; contact.has_user=true;
        contact.user.public_key.size=32; memset(contact.user.public_key.bytes,8,32);
        auto *stored=db.getMeshNode(contact.node_num);
        secure.acceptVerifiedContact(contact); CHECK(secure.pkiConflicts.count(contact.node_num));
        contact.manually_verified=true;
        secure.acceptVerifiedContact(contact); CHECK(secure.pkiConflicts.count(contact.node_num));
        stored->bitfield |= NODEINFO_BITFIELD_IS_KEY_MANUALLY_VERIFIED_MASK;
        contact.user.public_key.bytes[0]=9;
        secure.acceptVerifiedContact(contact); CHECK(secure.pkiConflicts.count(contact.node_num));
        contact.user.public_key.bytes[0]=8; contact.should_ignore=true;
        secure.acceptVerifiedContact(contact); CHECK(secure.pkiConflicts.count(contact.node_num));
        contact.should_ignore=false;
        secure.acceptVerifiedContact(contact); CHECK(!secure.pkiConflicts.count(contact.node_num));
        command(secure,"{\"type\":\"CMD_TX_LORA_CHAT\",\"id\":9103,\"recipientId\":2864434397,\"text\":\"verified contact\"}");
        CHECK(radio.sent.back().id==9103 && radio.sent.back().pki_encrypted);

        {
            const auto before=channelFile;
            channelFile.channels_count=2;
            auto &primary=channelFile.channels[0];
            primary.index=0; primary.has_settings=true; primary.role=meshtastic_Channel_Role_PRIMARY;
            primary.settings.psk.size=1; primary.settings.psk.bytes[0]=1;
            const auto other=channelFile.channels[1];
            const std::string start="{\"type\":\"CMD_PRIMARY_KEY\",\"requestId\":\"00112233-4455-6677-8899-aabbccddeeff\",\"nodeId\":287454020,";
            auto runKey=[&](const std::string &fields) {
                command(secure,(start+fields+"}").c_str());
                return lastEvent(secure,"PRIMARY_KEY_RESULT");
            };
            const std::string read="\"action\":\"read\"";
            const std::string write="\"action\":\"write\",\"slot\":0,\"expected\":\"AQ==\",\"replacement\":\"AgICAgICAgICAgICAgICAg==\"";
            CHECK(std::string(sget(runKey(read).get(),"saved"))=="AQ==");
            CHECK(std::string(sget(runKey(write).get(),"status"))=="OK");
            CHECK(primary.settings.psk.size==16);
            CHECK(std::string(sget(runKey(write).get(),"status"))=="CHANGED");
            CHECK(std::string(sget(runKey("\"action\":\"write\",\"slot\":0,\"expected\":\"AgICAgICAgICAgICAgICAg==\",\"replacement\":\"AQ==\"").get(),"status"))=="OK");
            CHECK(std::string(sget(runKey(read).get(),"saved"))=="AQ==");
            CHECK(!memcmp(&channelFile.channels[1],&other,sizeof(other)));
            config.security.is_managed=true;
            auto locked=runKey(read); CHECK(std::string(sget(locked.get(),"status"))=="LOCKED");
            CHECK(!cJSON_GetObjectItem(locked.get(),"saved")); config.security.is_managed=false;
            channelFile=before;
        }
        command(secure,"{\"type\":\"CMD_RADIO_KEY\",\"requestId\":\"read\",\"action\":\"read\",\"gatewayId\":287454020,\"nodeId\":2864434397}");
        auto keyReply=lastEvent(secure,"RADIO_KEY_RESULT");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(keyReply.get(),"ok")));
        const std::string oldKey=sget(keyReply.get(),"publicKey");
        uint8_t replacement[32];memset(replacement,9,32);
        uint8_t encoded[45];size_t encodedSize=0;
        CHECK(mbedtls_base64_encode(encoded,sizeof(encoded),&encodedSize,replacement,32)==0);
        const std::string newKey(reinterpret_cast<char *>(encoded),encodedSize);
        const std::string request="{\"type\":\"CMD_RADIO_KEY\",\"requestId\":\"verify\",\"action\":\"verify\",\"gatewayId\":287454020,\"nodeId\":2864434397,\"expectedKey\":\""+oldKey+"\",\"publicKey\":\""+newKey+"\",\"verified\":";
        secure.pkiConflicts.insert(contact.node_num);
        command(secure,(request+"false}").c_str());
        CHECK(!cJSON_IsTrue(cJSON_GetObjectItem(lastEvent(secure,"RADIO_KEY_RESULT").get(),"ok")));
        CHECK(stored->user.public_key.bytes[0]==8 && secure.pkiConflicts.count(contact.node_num));
        db.saveSucceeds=false;
        command(secure,(request+"true}").c_str());
        CHECK(!cJSON_IsTrue(cJSON_GetObjectItem(lastEvent(secure,"RADIO_KEY_RESULT").get(),"ok")));
        CHECK(secure.pkiConflicts.count(contact.node_num));db.saveSucceeds=true;
        command(secure,(request+"true}").c_str());
        keyReply=lastEvent(secure,"RADIO_KEY_RESULT");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(keyReply.get(),"ok")));
        CHECK(std::string(sget(keyReply.get(),"publicKey"))==newKey && !secure.pkiConflicts.count(contact.node_num));
        command(secure,(request+"true}").c_str()); // stale previous-key compare must fail
        CHECK(!cJSON_IsTrue(cJSON_GetObjectItem(lastEvent(secure,"RADIO_KEY_RESULT").get(),"ok")));
        memcpy(stored->user.public_key.bytes,contact.user.public_key.bytes,32);

    }
    for (const char *title : {"My Location", "Target Point", "Fast Location", "SOS Emergency", "Waypoint"}) {
        MvtWssGateway secure; healthyTick(secure); secure.socketConnected = true; healthyTick(secure); secure.authenticated = true;
        std::string wp = std::string(",\"waypoint\":{\"title\":\"")+title+"\",\"latitude\":49.94,\"longitude\":82.57}}";
        auto before = radio.sent.size();
        command(secure,(std::string("{\"type\":\"CMD_TX_LORA_WAYPOINT\",\"id\":9201,\"recipientId\":1431655765")+wp).c_str());
        for(size_t i=before;i<radio.sent.size();++i)CHECK(radio.sent[i].decoded.portnum!=meshtastic_PortNum_PRIVATE_APP);
        CHECK(std::string(sget(lastEvent(secure,"CHAT_STATUS_UPDATE").get(),"errorCode"))=="PKI_KEY_UNAVAILABLE");
        command(secure,(std::string("{\"type\":\"CMD_TX_LORA_WAYPOINT\",\"id\":9202,\"recipientId\":2864434397")+wp).c_str());
        CHECK(radio.sent.back().decoded.portnum==meshtastic_PortNum_PRIVATE_APP && radio.sent.back().pki_encrypted);
        CHECK(std::string(sget(lastEvent(secure,"CHAT_STATUS_UPDATE").get(),"encryption"))=="PKI_REQUIRED");
        secure.pkiConflicts.insert(0xaabbccdd);before=radio.sent.size();
        command(secure,(std::string("{\"type\":\"CMD_TX_LORA_WAYPOINT\",\"id\":9203,\"recipientId\":2864434397")+wp).c_str());
        CHECK(radio.sent.size()==before);
        command(secure,(std::string("{\"type\":\"CMD_TX_LORA_WAYPOINT\",\"id\":9204,\"recipientId\":4294967295")+wp).c_str());
        CHECK(radio.sent.back().to==NODENUM_BROADCAST && !radio.sent.back().pki_encrypted);
    }
    // Chat-origin bit survives WSS -> radio -> WSS for broadcast and private chat.
    {
        MvtWssGateway mecc; healthyTick(mecc); mecc.socketConnected=true; healthyTick(mecc);
        mecc.authenticated=true;
        command(mecc,"{\"type\":\"GATEWAY_HEARTBEAT_ACK\",\"timestamp\":1791892800000}");
        unsigned id=9400;
        for (bool origin : {false,true}) for (uint32_t recipient : {NODENUM_BROADCAST,uint32_t(0xaabbccdd)}) {
            mecc.pending.clear();
            const std::string cmd=std::string("{\"type\":\"CMD_TX_LORA_CHAT\",\"id\":")+std::to_string(++id)+
                ",\"recipientId\":"+std::to_string(recipient)+",\"senderCallsign\":\"HQ\",\"text\":\"Hello\",\"viaMecc\":"+(origin?"true":"false")+"}";
            const auto before=radio.sent.size();command(mecc,cmd.c_str());
            CHECK(radio.sent.size()==before+1);
            const auto &tx=radio.sent.back();
            CHECK(mvt::decode(tx.decoded.payload.bytes,tx.decoded.payload.size,payload));
            CHECK(payload.flags==(origin?0x42:0x02));
            CHECK(payload.name=="HQ" && payload.comment=="Hello");
            CHECK(tx.pki_encrypted==(recipient!=NODENUM_BROADCAST));
            auto rx=incoming(0xaabbccdd,++id,meshtastic_PortNum_PRIVATE_APP);
            rx.to=recipient==NODENUM_BROADCAST?NODENUM_BROADCAST:db.getNodeNum();
            rx.pki_encrypted=recipient!=NODENUM_BROADCAST;
            rx.decoded.payload=tx.decoded.payload;
            mecc.handleReceived(rx);
            auto event=lastEvent(mecc,"CHAT_MESSAGE");auto *message=cJSON_GetObjectItem(event.get(),"message");
            CHECK(cJSON_IsTrue(cJSON_GetObjectItem(message,"viaMecc"))==origin);
            CHECK(std::string(sget(message,"text"))=="Hello");
        }
        // A reserved bit on a beacon/point alone must not label it as portal chat.
        auto rx=incoming(0xaabbccdd,++id,meshtastic_PortNum_PRIVATE_APP);
        payload.flags=0x41;payload.lat=49;payload.lon=82;
        rx.decoded.payload.size=mvt::encode(payload,rx.decoded.payload.bytes,sizeof(rx.decoded.payload.bytes));
        mecc.handleReceived(rx);auto event=lastEvent(mecc,"CHAT_MESSAGE");
        CHECK(!cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(event.get(),"message"),"viaMecc")));
    }
    // Golden MV bytes produced by the portal's actual encoder.
    if (argc > 1) {
        std::ifstream vectors(argv[1]); std::string line;
        while (std::getline(vectors, line)) {
            auto v = parse(line); const char *wire = sget(v.get(), "hex"); std::vector<uint8_t> bytes;
            for (size_t i = 0; i < strlen(wire); i += 2) { std::string b(wire + i, 2); bytes.push_back(uint8_t(strtoul(b.c_str(), nullptr, 16))); }
            CHECK(mvt::decode(bytes.data(), bytes.size(), payload));
            CHECK(payload.name == sget(v.get(), "name") && payload.comment == sget(v.get(), "comment"));
            uint8_t encoded[233]; auto size = mvt::encode(payload, encoded, sizeof(encoded));
            CHECK(size == bytes.size() && std::equal(bytes.begin(), bytes.end(), encoded));
        }
    }
    if (argc > 2) { std::ofstream transcript(argv[2]); for (auto &e : testSent) {auto document=parse(e);CHECK(document);char *text=cJSON_PrintUnformatted(document.get());CHECK(text);transcript << text << '\n';cJSON_free(text);} }
    printf("WSS production handlers: %d checks passed\n", checks);
}
