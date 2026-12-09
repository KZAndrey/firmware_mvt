#if HAS_MVT_WSS_GATEWAY
#include "MvtWssTransport.h"
#include "modules/MvtWssStressMemory.h"
#include <cstdlib>
#include <cstring>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "MvtWssDiagnostics.h"
#endif

static void allocationFailure(const char *stage) {
#ifdef ESP_PLATFORM
    mvt_wss_startup_failure(stage, uint32_t(esp_timer_get_time()/1000),
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
        heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    ESP_LOGE("MVT_WSS", "startup failure stage=%s free=%u largest=%u minimum=%u", stage,
             unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             unsigned(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
#else
    (void)stage;
#endif
}

bool MvtWssTransport::ensureWorker() {
    if (worker) return true;
    if (!urgent) urgent = xQueueCreate(2, sizeof(Entry *));
    if (!pending) pending = xQueueCreate(MAX_MESSAGES, sizeof(Entry *));
    if (!failed) failed = xQueueCreate(MAX_MESSAGES, sizeof(Entry *));
    if (!finished) finished = xEventGroupCreate();
    if (!admission) admission = xSemaphoreCreateMutex();
    if (!urgent || !pending || !failed || !finished || !admission) {
        allocationFailure("worker_resources"); return false;
    }
    // This queue worker does not run the TLS handshake/parser. Leave the SDK
    // receiver's 6144-byte stack unchanged; avoid reserving that size twice.
    const bool started = xTaskCreate(task, "mvt_wss_io", 4096, this, 1, &worker) == pdPASS;
    if (!started) allocationFailure("worker_task");
    return started;
}

bool MvtWssTransport::start(const std::string &address, const char *ca, uint32_t revision) {
    if (active() || !ensureWorker()) return false;
    url = address; certificate = ca; epoch = revision;
    stopping = false;
    state = Starting; // release publishes immutable configuration to worker
    return true;
}

void MvtWssTransport::stop() { stopping = true; online = false; }

bool MvtWssTransport::send(const std::string &text, bool priority, bool replay) {
    return send(text.data(),text.size(),priority,replay);
}

bool MvtWssTransport::send(const char *text, size_t length, bool priority, bool replay) {
    return sendBuffer(text,length,nullptr,priority,replay);
}
bool MvtWssTransport::sendOwned(char *text,size_t length,void (*dispose)(void *),bool priority,bool replay) {
    return dispose && sendBuffer(text,length,dispose,priority,replay);
}
bool MvtWssTransport::sendBuffer(const char *text,size_t length,void (*dispose)(void *),bool priority,bool replay) {
    if (!connected() || state != Running || !text || !length || length > 4096) return false;
    const unsigned queuedCount = messages.fetch_add(1) + 1;
    if (queuedCount > (priority?MAX_MESSAGES:MAX_MESSAGES-1)) { --messages; return false; }
    const size_t queuedSize = bytes.fetch_add(length) + length;
    if (queuedSize > MAX_BYTES) {
        bytes.fetch_sub(length); --messages; return false;
    }
    auto *entry = static_cast<Entry *>(malloc(sizeof(Entry) + (dispose?0:length+1)));
    if (!entry) { bytes.fetch_sub(length); --messages; return false; }
    entry->size = length; entry->epoch = epoch; entry->replay = replay;
    entry->dispose=dispose;
    entry->text=dispose?const_cast<char *>(text):reinterpret_cast<char *>(entry+1);
    if(!dispose){memcpy(entry->text, text, length);entry->text[length]=0;}
    mvtStressMemoryMark(9,length);
    if (xSemaphoreTake(admission, 0) != pdTRUE) { entry->dispose=nullptr;release(entry); return false; }
    const bool accepted = connected() && state == Running &&
        xQueueSend(priority ? urgent : pending, &entry, 0) == pdTRUE;
    xSemaphoreGive(admission);
    if (!accepted) { entry->dispose=nullptr;release(entry); }
#if MVT_WSS_NETWORK_OBSERVER
    else txPeak.observe(queuedCount, queuedSize);
#endif
    return accepted;
}

void MvtWssTransport::release(Entry *entry) {
    bytes.fetch_sub(entry->size); --messages;
    if(entry->dispose)entry->dispose(entry->text);
    free(entry);
}

void MvtWssTransport::undelivered(Entry *entry) {
    // All queues plus the in-flight entry share MAX_MESSAGES slots, so every
    // replayable entry fits in failed. No allocation or blocking on this path.
    if (!entry->replay || xQueueSend(failed, &entry, 0) != pdTRUE) release(entry);
}

bool MvtWssTransport::takeFailed(std::string &text, uint32_t &revision) {
    Entry *entry = nullptr;
    if (!failed || xQueueReceive(failed, &entry, 0) != pdTRUE) return false;
    text.assign(entry->text, entry->size); revision = entry->epoch; release(entry);
    return true;
}

void MvtWssTransport::drain() {
    Entry *entry;
    while (xQueueReceive(urgent, &entry, 0) == pdTRUE) undelivered(entry);
    while (xQueueReceive(pending, &entry, 0) == pdTRUE) undelivered(entry);
}

void MvtWssTransport::event(void *arg, esp_event_base_t base, int32_t id, void *data) {
    auto *self = static_cast<MvtWssTransport *>(arg);
    if (self->stopping.load()) return;
    if (id == WEBSOCKET_EVENT_CONNECTED) self->online = true;
    if (id == WEBSOCKET_EVENT_DISCONNECTED || id == WEBSOCKET_EVENT_CLOSED) self->online = false;
    self->callback(self->context, base, id, data);
}

void MvtWssTransport::task(void *arg) { static_cast<MvtWssTransport *>(arg)->run(); }

void MvtWssTransport::run() {
    Entry *inFlight = nullptr;
    while (!exiting.load()) {
        if (state == Starting && !stopping.load()) {
            mvtStressMemoryMark(12);
            esp_websocket_client_config_t cfg = {};
            cfg.uri = url.c_str(); cfg.cert_pem = certificate; cfg.subprotocol="mvt-wss-v1";
            cfg.task_stack = 6144; cfg.buffer_size = 2048;
            cfg.ping_interval_sec = 20; cfg.pingpong_timeout_sec = 75;
            cfg.disable_auto_reconnect = true;
            client = esp_websocket_client_init(&cfg);
            if (client) esp_websocket_register_events(client, WEBSOCKET_EVENT_ANY, event, this);
            state = Running;
            if (!client || esp_websocket_client_start(client) != ESP_OK) {
                allocationFailure(client ? "client_start" : "client_init");
                callback(context, nullptr, WEBSOCKET_EVENT_DISCONNECTED, nullptr);
                stopping = true;
            }
        }
        if (stopping.load() && state != Idle) {
            online = false;
            if (client) {
                esp_websocket_client_stop(client);
                esp_websocket_client_destroy(client); client = nullptr;
            }
            online = false; // receiver has joined; no old callback can revive it
            if (inFlight) { undelivered(inFlight); inFlight = nullptr; }
            xSemaphoreTake(admission, portMAX_DELAY);
            drain();
            state = Idle; // receiver has joined; caller may now release its frame
            xSemaphoreGive(admission);
        }
        if (connected() && state == Running) {
            if (!inFlight && xQueueReceive(urgent, &inFlight, 0) != pdTRUE)
                xQueueReceive(pending, &inFlight, 0);
            if (inFlight) {
                mvtStressMemoryMark(13,inFlight->size);
                const int sent = esp_websocket_client_send_bin(client, inFlight->text, inFlight->size, pdMS_TO_TICKS(5000));
                mvtStressMemoryMark(14,inFlight->size);
                if (sent == int(inFlight->size)) { release(inFlight); inFlight = nullptr; }
                else if (!(sent < 0 && esp_websocket_client_is_connected(client))) {
                    // Do not append another frame after a short/failed write.
                    callback(context, nullptr, WEBSOCKET_EVENT_DISCONNECTED, nullptr);
                    stopping = true; online = false;
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    online = false;
    if (client) { esp_websocket_client_stop(client); esp_websocket_client_destroy(client); client = nullptr; }
    if (inFlight) release(inFlight);
    drain(); state = Idle;
    xEventGroupSetBits(finished, EXITED);
    vTaskDelete(nullptr);
}

void MvtWssTransport::shutdown() {
    if (worker) { stopping = true; exiting = true; xEventGroupWaitBits(finished, EXITED, pdFALSE, pdTRUE, portMAX_DELAY); worker = nullptr; }
}

MvtWssTransport::~MvtWssTransport() {
    shutdown();
    Entry *entry;
    if (failed) { while (xQueueReceive(failed, &entry, 0) == pdTRUE) release(entry); vQueueDelete(failed); }
    if (urgent) vQueueDelete(urgent);
    if (pending) vQueueDelete(pending);
    if (finished) vEventGroupDelete(finished);
    if (admission) vSemaphoreDelete(admission);
}
#endif
