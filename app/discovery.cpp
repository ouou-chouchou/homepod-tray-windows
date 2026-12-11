// SPDX-License-Identifier: Apache-2.0
#include "discovery.h"
#include "common.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <algorithm>
#include <chrono>
#include <map>
#include <set>
#include <span>
#include <stdexcept>

namespace hp {
namespace {

std::vector<std::string> dnsLabels(std::span<const unsigned char> bytes, size_t& cursor) {
    std::vector<std::string> labels;
    size_t position = cursor;
    bool jumped = false;
    for (int hop = 0; hop < 128; ++hop) {
        if (position >= bytes.size()) throw std::runtime_error("dns bounds");
        const unsigned length = bytes[position++];
        if (length == 0) {
            if (!jumped) cursor = position;
            return labels;
        }
        if ((length & 0xC0) == 0xC0) {
            if (position >= bytes.size()) throw std::runtime_error("dns pointer");
            const size_t target = (size_t(length & 0x3F) << 8) | bytes[position++];
            if (!jumped) cursor = position;
            jumped = true;
            position = target;
            continue;
        }
        if (length > 63 || position + length > bytes.size()) throw std::runtime_error("dns label");
        labels.emplace_back(reinterpret_cast<const char*>(bytes.data() + position), length);
        position += length;
    }
    throw std::runtime_error("dns loop");
}

std::string labelKey(const std::vector<std::string>& labels) {
    std::string key;
    for (const auto& l : labels) {
        key += lower(l);
        key += '\0';
    }
    return key;
}

unsigned read16(std::span<const unsigned char> bytes, size_t position) {
    if (position + 2 > bytes.size()) throw std::runtime_error("dns int");
    return (unsigned(bytes[position]) << 8) | bytes[position + 1];
}

bool isService(const std::vector<std::string>& labels) {
    return labels.size() == 3 && iequals(labels[1], "_tcp") && iequals(labels[2], "local") &&
           (iequals(labels[0], "_raop") || iequals(labels[0], "_airplay"));
}

bool isInstance(const std::vector<std::string>& labels) {
    if (labels.size() < 4) return false;
    const size_t n = labels.size();
    return iequals(labels[n - 2], "_tcp") && iequals(labels[n - 1], "local") &&
           (iequals(labels[n - 3], "_raop") || iequals(labels[n - 3], "_airplay"));
}

bool isAirplayInstance(const std::vector<std::string>& labels) {
    return labels.size() >= 4 && iequals(labels[labels.size() - 3], "_airplay");
}

struct Service {
    std::vector<std::string> instanceLabels;
    std::vector<std::string> hostLabels;
    std::string sourceIp, model;
    uint16_t port = 0;
};

struct State {
    std::map<std::string, Service> services;   // keyed by case-folded labelKey(instanceLabels)
    std::map<std::string, std::string> hosts;  // labelKey(hostLabels) -> IPv4

    void parse(std::span<const unsigned char> bytes, const std::string& sourceIp) {
        if (bytes.size() < 12) return;
        size_t cursor = 12;
        const unsigned questions = read16(bytes, 4);
        const unsigned records = read16(bytes, 6) + read16(bytes, 8) + read16(bytes, 10);
        for (unsigned i = 0; i < questions; ++i) {
            dnsLabels(bytes, cursor);
            cursor += 4;
        }
        for (unsigned i = 0; i < records; ++i) {
            const auto owner = dnsLabels(bytes, cursor);
            const unsigned type = read16(bytes, cursor);
            const unsigned length = read16(bytes, cursor + 8);
            cursor += 10;
            if (cursor + length > bytes.size()) return;
            if (type == 12 && isService(owner)) {                   // PTR
                size_t p = cursor;
                const auto instance = dnsLabels(bytes, p);
                if (isInstance(instance)) {
                    auto& s = services[labelKey(instance)];
                    if (s.instanceLabels.empty()) s.instanceLabels = instance;
                    if (s.sourceIp.empty()) s.sourceIp = sourceIp;
                }
            } else if (type == 33 && length >= 7 && isInstance(owner)) {   // SRV
                size_t p = cursor + 6;
                auto& s = services[labelKey(owner)];
                if (s.instanceLabels.empty()) s.instanceLabels = owner;
                s.port = uint16_t(read16(bytes, cursor + 4));
                s.hostLabels = dnsLabels(bytes, p);
                if (s.sourceIp.empty()) s.sourceIp = sourceIp;
            } else if (type == 16 && isInstance(owner)) {           // TXT
                auto& s = services[labelKey(owner)];
                if (s.instanceLabels.empty()) s.instanceLabels = owner;
                if (s.sourceIp.empty()) s.sourceIp = sourceIp;
                size_t p = cursor;
                while (p < cursor + length) {
                    const size_t n = bytes[p++];
                    if (p + n > cursor + length) break;
                    const std::string kv(reinterpret_cast<const char*>(bytes.data() + p), n);
                    p += n;
                    if (kv.rfind("model=", 0) == 0 || kv.rfind("am=", 0) == 0) s.model = kv.substr(kv.find('=') + 1);
                }
            } else if (type == 1 && length == 4) {                  // A
                char ip[INET_ADDRSTRLEN];
                inet_ntop(AF_INET, bytes.data() + cursor, ip, sizeof(ip));
                hosts[labelKey(owner)] = ip;
            }
            cursor += length;
        }
    }
};

std::string queryLabels(const std::vector<std::string>& labels, unsigned type, bool unicastResponse) {
    std::string packet(12, '\0');
    packet[5] = 1;   // one question
    for (const auto& label : labels) {
        if (label.empty() || label.size() > 63) return {};
        packet += char(label.size());
        packet += label;
    }
    packet += '\0';
    packet += char(type >> 8);
    packet += char(type & 0xFF);
    packet += char(unicastResponse ? 0x80 : 0x00);
    packet += char(1);
    return packet;
}

std::vector<in_addr> localInterfaces() {
    std::vector<in_addr> out;
    ULONG size = 32768;
    std::vector<BYTE> buffer(size);
    auto* adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG result = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size);
    if (result == ERROR_BUFFER_OVERFLOW) {
        buffer.resize(size);
        adapters = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data());
        result = GetAdaptersAddresses(AF_INET, flags, nullptr, adapters, &size);
    }
    if (result != NO_ERROR) return out;
    for (auto* a = adapters; a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next)
            if (u->Address.lpSockaddr->sa_family == AF_INET)
                out.push_back(reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr);
    }
    return out;
}

struct Socket {
    SOCKET s = INVALID_SOCKET;
    ~Socket() { if (s != INVALID_SOCKET) closesocket(s); }
};

}  // namespace

std::string Receiver::label() const {
    std::string kind;
    if (model.rfind("AudioAccessory5", 0) == 0) kind = "HomePod mini";
    else if (model.rfind("AudioAccessory", 0) == 0) kind = "HomePod";
    else if (model.rfind("AppleTV", 0) == 0) kind = "Apple TV";
    std::string text = name;
    if (!kind.empty() && lower(name).find(lower(kind)) == std::string::npos) text += " · " + kind;
    return text + "  (" + ip + ")";
}

std::vector<Receiver> discoverReceivers(const std::atomic<bool>* cancel) {
    const auto cancelled = [&] { return cancel && cancel->load(); };
    if (cancelled()) return {};
    Socket uni, multi;
    uni.s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (uni.s == INVALID_SOCKET) throw std::runtime_error("无法创建 mDNS 套接字");
    const DWORD ttl = 255;   // RFC 6762 recommends TTL 255 for mDNS
    setsockopt(uni.s, IPPROTO_IP, IP_MULTICAST_TTL, reinterpret_cast<const char*>(&ttl), sizeof(ttl));
    sockaddr_in any{};
    any.sin_family = AF_INET;
    if (bind(uni.s, reinterpret_cast<sockaddr*>(&any), sizeof(any)) != 0) throw std::runtime_error("无法绑定 mDNS 套接字");

    const auto interfaces = localInterfaces();
    in_addr group{};
    inet_pton(AF_INET, "224.0.0.251", &group);

    // Also listen on 5353 for receivers that answer by multicast only.
    multi.s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (multi.s != INVALID_SOCKET) {
        BOOL yes = TRUE;
        setsockopt(multi.s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));
        sockaddr_in mdns{};
        mdns.sin_family = AF_INET;
        mdns.sin_port = htons(5353);
        if (bind(multi.s, reinterpret_cast<sockaddr*>(&mdns), sizeof(mdns)) == 0) {
            for (const auto& itf : interfaces) {
                ip_mreq m{};
                m.imr_multiaddr = group;
                m.imr_interface = itf;
                setsockopt(multi.s, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&m), sizeof(m));
            }
        } else {
            closesocket(multi.s);
            multi.s = INVALID_SOCKET;
        }
    }

    auto send = [&](const std::string& packet) {
        if (packet.empty()) return;
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(5353);
        to.sin_addr = group;
        if (interfaces.empty()) {
            sendto(uni.s, packet.data(), int(packet.size()), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
            return;
        }
        for (const auto& itf : interfaces) {
            setsockopt(uni.s, IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&itf), sizeof(itf));
            sendto(uni.s, packet.data(), int(packet.size()), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
        }
    };

    State state;
    auto collect = [&](int ms) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        while (!cancelled() && std::chrono::steady_clock::now() < deadline) {
            fd_set readable;
            FD_ZERO(&readable);
            FD_SET(uni.s, &readable);
            if (multi.s != INVALID_SOCKET) FD_SET(multi.s, &readable);
            timeval timeout{0, 50000};   // 50 ms responsiveness to cancel
            if (select(0, &readable, nullptr, nullptr, &timeout) <= 0) continue;
            for (SOCKET s : {uni.s, multi.s}) {
                if (s == INVALID_SOCKET || !FD_ISSET(s, &readable)) continue;
                unsigned char buffer[9000];
                sockaddr_in from{};
                int fromSize = sizeof(from);
                const int n = recvfrom(s, reinterpret_cast<char*>(buffer), sizeof(buffer), 0,
                                       reinterpret_cast<sockaddr*>(&from), &fromSize);
                if (n < 12) continue;
                if ((buffer[2] & 0x80) == 0) continue;   // a query, not a response
                char ip[INET_ADDRSTRLEN];
                inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
                try {
                    state.parse(std::span<const unsigned char>(buffer, size_t(n)), ip);
                } catch (const std::exception&) {
                    // malformed packet from the network: ignore
                }
            }
        }
    };

    const std::vector<std::string> airplaySvc = {"_airplay", "_tcp", "local"};
    const std::vector<std::string> raopSvc = {"_raop", "_tcp", "local"};
    for (int round = 0; round < 3 && !cancelled(); ++round) {
        send(queryLabels(airplaySvc, 12, round == 0));
        send(queryLabels(raopSvc, 12, round == 0));
        collect(round == 0 ? 700 : round == 1 ? 900 : 1300);
    }
    if (cancelled()) return {};
    // Resolve whatever is still missing (using exact DNS labels so dots inside names survive).
    bool asked = false;
    for (const auto& [key, s] : state.services) {
        if (s.instanceLabels.empty()) continue;
        if (s.port == 0 || s.hostLabels.empty()) { send(queryLabels(s.instanceLabels, 33, true)); asked = true; }
        if (s.model.empty() && isAirplayInstance(s.instanceLabels)) {
            send(queryLabels(s.instanceLabels, 16, true));
            asked = true;
        }
    }
    if (asked && !cancelled()) collect(700);
    asked = false;
    for (const auto& [key, s] : state.services) {
        if (!s.hostLabels.empty() && !state.hosts.count(labelKey(s.hostLabels))) {
            send(queryLabels(s.hostLabels, 1, true));
            asked = true;
        }
    }
    if (asked && !cancelled()) collect(600);
    if (cancelled()) return {};

    // One receiver per IP; prefer the _airplay record (carries the model).
    std::map<std::string, Receiver> byIp;
    for (const auto& [key, s] : state.services) {
        if (s.instanceLabels.size() < 4) continue;
        const auto host = s.hostLabels.empty() ? state.hosts.end() : state.hosts.find(labelKey(s.hostLabels));
        const std::string ip = host != state.hosts.end() ? host->second : s.sourceIp;
        if (ip.empty()) continue;
        std::string name = s.instanceLabels[0];
        for (size_t i = 1; i + 3 < s.instanceLabels.size(); ++i) name += "." + s.instanceLabels[i];
        const bool airplay = isAirplayInstance(s.instanceLabels);
        if (!airplay) {
            if (const auto at = name.find('@'); at != std::string::npos) name.erase(0, at + 1);   // RAOP: MAC@Name
        }
        auto& r = byIp[ip];
        if (r.ip.empty() || airplay) {
            r.name = name;
            r.ip = ip;
            if (s.port) r.port = s.port;
        }
        if (r.model.empty()) r.model = s.model;
    }
    std::vector<Receiver> out;
    for (auto& [ip, r] : byIp) out.push_back(r);
    std::sort(out.begin(), out.end(), [](const Receiver& a, const Receiver& b) { return a.name < b.name; });
    return out;
}

}  // namespace hp
