#pragma once
#include "mesh/generated/meshtastic/channel.pb.h"
#include <cstring>
#include <strings.h>

// Changes a staged channel table; the caller commits it before applying it to the radio.
template<typename Table, typename Matches, typename Revision>
const char *mvtPrepareGpio(Table &table, unsigned primary, const uint8_t *key, size_t size,
                           const char *expected, char (&revision)[65], int &slot, Matches matches, Revision currentRevision) {
    if (size != 16 && size != 32) return "INVALID_KEY";
    int existing = -1, empty = -1;
    for (unsigned i = 0; i < table.channels_count; ++i) {
        const auto &ch = table.channels[i];
        if (ch.role == meshtastic_Channel_Role_DISABLED) {
            const auto &s = ch.settings;
            if (empty < 0 && i != primary && !s.name[0] && !s.psk.size && !s.id && !s.channel_num &&
                !s.uplink_enabled && !s.downlink_enabled && !s.has_module_settings) empty = int(i);
        } else if (!strcasecmp(ch.settings.name, "gpio")) {
            if (existing >= 0 || strcmp(ch.settings.name, "gpio")) return "AMBIGUOUS";
            existing = int(i);
        }
    }
    slot = existing >= 0 ? existing : empty;
    if (existing >= 0) {
        if (matches(slot)) return "READY";
        if (unsigned(slot) == primary || table.channels[slot].role != meshtastic_Channel_Role_SECONDARY) return "PRIMARY";
        if (!currentRevision(slot, revision)) return "FAILED";
        if (!*expected || strcmp(expected, revision)) return "CONFLICT";
    } else {
        if (*expected) return "CHANGED";
        if (empty < 0) return "FULL";
        table.channels[slot] = meshtastic_Channel{};
        auto &ch = table.channels[slot];
        ch.index = slot;
        ch.has_settings = true;
        ch.role = meshtastic_Channel_Role_SECONDARY;
        strcpy(ch.settings.name, "gpio");
    }
    auto &psk = table.channels[slot].settings.psk;
    memset(psk.bytes, 0, sizeof(psk.bytes));
    memcpy(psk.bytes, key, size);
    psk.size = size;
    return existing >= 0 ? "UPDATED" : "CREATED";
}
