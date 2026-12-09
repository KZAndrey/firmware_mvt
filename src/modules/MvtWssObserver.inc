// Included from MvtWssGateway.cpp. Read STL containers only on their owner
// (the mesh loop), never in TLS/WiFi callbacks. No per-sample heap allocations.
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "platform/esp32/MvtTlsMemory.h"

static unsigned mvtStringBytes(const std::deque<std::string> &items) {
    unsigned bytes = 0;
    for (const auto &item : items) bytes += item.size();
    return bytes;
}
void MvtWssGateway::observeMemory(const char *phase) {
    const unsigned now = unsigned(esp_timer_get_time()/1000);
    multi_heap_info_t ram{}, dma{};
    heap_caps_get_info(&ram, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    heap_caps_get_info(&dma, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    // These capability sets overlap. Never add the RAM and DMA figures.
    ESP_LOGE("MVT_NET", "MVT_MEM_PHASE uptime_ms=%u session=%u phase=%s free=%u largest=%u minimum=%u used=%u free_blocks=%u used_blocks=%u dma_free=%u dma_largest=%u dma_blocks=%u",
        now, unsigned(observerSession), phase, unsigned(ram.total_free_bytes), unsigned(ram.largest_free_block),
        unsigned(ram.minimum_free_bytes), unsigned(ram.total_allocated_bytes), unsigned(ram.free_blocks),
        unsigned(ram.allocated_blocks), unsigned(dma.total_free_bytes), unsigned(dma.largest_free_block), unsigned(dma.free_blocks));
    ESP_LOGE("MVT_NET", "MVT_WSS_QUEUES uptime_ms=%u rx=%u rx_bytes=%u rx_peak=%u rx_peak_b=%u tx=%u tx_bytes=%u tx_peak=%u tx_peak_b=%u offline=%u offline_b=%u offline_peak=%u offline_peak_b=%u pending=%u fault_drops=%u",
        now, incoming ? unsigned(uxQueueMessagesWaiting(incoming)) : 0u, unsigned(incomingBytes.load()),
        rxPeak.count.load(), rxPeak.bytes.load(), transport.queuedMessages(), transport.queuedBytes(),
        transport.txPeak.count.load(), transport.txPeak.bytes.load(), unsigned(outgoing.size()), mvtStringBytes(outgoing),
        offlinePeak.count.load(), offlinePeak.bytes.load(), unsigned(pending.size()), mvtTxFaults.drops());
    unsigned waypointBytes = 0;
    for (const auto &w : waypoints) waypointBytes += w.first.size() + w.second.size();
    ESP_LOGE("MVT_NET", "MVT_WSS_STORES uptime_ms=%u nodes=%u db_capacity_b=%u cache=%u cache_est_b=%u wp=%u wp_data_b=%u snap=%u snap_b=%u snap_peak=%u snap_peak_b=%u snap_ids_cap_b=%u tls_slots=%u tls_fallbacks=%u",
        now, nodeDB ? unsigned(nodeDB->getNumMeshNodes()) : 0u,
        nodeDB && nodeDB->meshNodes ? unsigned(nodeDB->meshNodes->capacity()*sizeof(meshtastic_NodeInfoLite)) : 0u,
        unsigned(nodes.size()), unsigned(nodeCacheBytes()), unsigned(waypoints.size()), waypointBytes,
        unsigned(snapshot.size()+snapshotNodes.size()), unsigned(mvtStringBytes(snapshot)+snapshotNodes.size()*sizeof(uint32_t)),
        snapshotPeak.count.load(), snapshotPeak.bytes.load(), unsigned(snapshotNodes.capacity()*sizeof(uint32_t)),
        mvt_tls_reserved_in_use(), mvt_tls_record_fallbacks());
}
void MvtWssGateway::observeTick(int wifi) {
    const uint32_t now = uint32_t(esp_timer_get_time()/1000);
    mvtTxFaults.status(now, unsigned(wifi));
    // Bound the reporting cost during a driver error storm. Event time is the
    // return time in the TX wrapper, whereas heap and WSS status are sampled here.
    MvtTxFault fault;
    if (uint32_t(now - lastFaultReport) >= 250 && mvtTxFaults.pop(fault)) {
        lastFaultReport = now;
        ESP_LOGE("MVT_NET", "MVT_NET_FAULT uptime_ms=%u seq=%u result=%d wifi_last=%u wifi_age_ms=%u report_ms=%u wifi_now=%d auth_now=%u free_now=%u dma_now=%u dropped=%u",
            unsigned(fault.at), unsigned(fault.sequence), fault.result, unsigned(fault.wifiSample & 255u),
            unsigned(MvtTxFaults::age(fault)), unsigned(now), wifi, unsigned(authenticated),
            unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
            unsigned(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)), mvtTxFaults.drops());
    }
    if (const char *phase = sampleClock.due(now)) observeMemory(phase);
}
