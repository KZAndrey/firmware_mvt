#pragma once
#include <string>

// Normalize only the old first-party default. Do not rewrite custom hosts or paths.
inline std::string mvtRelayEndpoint(std::string url)
{
    if (url.empty()) return "wss://relay.movetain.app:443/ws";
    if (url.find("://") == std::string::npos) url = "wss://" + url;
    if (url.find('/', url.find("://") + 3) == std::string::npos) url += "/ws";
    if (url == "wss://movetain.app/ws" || url == "wss://movetain.app:443/ws")
        return "wss://relay.movetain.app:443/ws";
    return url;
}
